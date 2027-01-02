/* shellloom — MCP 客户端：stdio 与 Streamable HTTP 两种传输。 */
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "mcp.h"
#include "http.h"
#include "mcp_oauth.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define MCP_PROTOCOL "2025-06-18"
#define MCP_DEFAULT_TIMEOUT 120.0

struct McpClient {
    char *name;
    Json *spec;
    double timeout_s;
    int next_id;
    int http;
    /* stdio */
    pid_t pid;
    int in_fd;
    int out_fd;
    char *buf;
    size_t buf_len, buf_cap;
    /* HTTP */
    char *url;
    char *session_id;
    char *protocol_version;
    char *auth_token;
};

static void set_err(char **err_out, char *msg) {
    if (err_out) *err_out = msg;
    else free(msg);
}

static char *mcp_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = NULL;
    if (vasprintf(&msg, fmt, ap) < 0) msg = NULL;
    va_end(ap);
    return msg ? msg : xstrdup("MCP error");
}

static char *expand_env(const char *s) {
    if (!s) return xstrdup("");
    StrBuf sb;
    sb_init(&sb);
    const char *p = s;
    while (*p) {
        const char *open = strstr(p, "${");
        if (!open) { sb_add(&sb, p); break; }
        sb_addn(&sb, p, (size_t)(open - p));
        const char *close = strchr(open + 2, '}');
        if (!close) { sb_add(&sb, open); break; }
        char *name = xstrndup(open + 2, (size_t)(close - open - 2));
        const char *v = getenv(name);
        if (v) sb_add(&sb, v);
        free(name);
        p = close + 1;
    }
    return sb_detach(&sb);
}

static int spec_is_valid(const Json *spec) {
    if (!spec || spec->type != J_OBJ) return 0;
    const char *u = j_get_str(spec, "url");
    const char *c = j_get_str(spec, "command");
    return (u && *u) || (c && *c);
}

const Json *mcp_server_spec(const Json *settings, const char *name) {
    if (!settings || settings->type != J_OBJ || !name || !*name) return NULL;
    Json *servers = j_get(settings, "mcp_servers");
    if (!servers || servers->type != J_OBJ) return NULL;
    Json *s = j_get(servers, name);
    return spec_is_valid(s) ? s : NULL;
}

static int name_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

char **mcp_server_names(const Json *settings, int *count) {
    if (count) *count = 0;
    if (!settings || settings->type != J_OBJ) return NULL;
    Json *servers = j_get(settings, "mcp_servers");
    if (!servers || servers->type != J_OBJ) return NULL;
    char **names = NULL;
    int n = 0;
    for (size_t i = 0; i < servers->u.obj.len; i++) {
        const char *k = servers->u.obj.mem[i].key;
        if (!k || !*k || !spec_is_valid(servers->u.obj.mem[i].val)) continue;
        names = xrealloc(names, (size_t)(n + 1) * sizeof(char *));
        names[n++] = xstrdup(k);
    }
    if (n > 1) qsort(names, (size_t)n, sizeof(char *), name_cmp);
    if (count) *count = n;
    return names;
}

void mcp_server_names_free(char **names, int count) {
    if (!names) return;
    for (int i = 0; i < count; i++) free(names[i]);
    free(names);
}

char *mcp_describe_spec(const Json *spec) {
    if (!spec || spec->type != J_OBJ) return xstrdup("(invalid)");
    const char *u = j_get_str(spec, "url");
    if (u && *u) return xstrdup(u);
    const char *c = j_get_str(spec, "command");
    if (!c || !*c) return xstrdup("(invalid)");
    StrBuf sb;
    sb_init(&sb);
    sb_add(&sb, c);
    Json *args = j_get(spec, "args");
    if (args && args->type == J_ARR) {
        for (size_t i = 0; i < args->u.arr.len; i++) {
            Json *a = j_arr_get(args, i);
            if (a && a->type == J_STR && a->u.str) sb_addf(&sb, " %s", a->u.str);
        }
    }
    return sb_detach(&sb);
}

static void buf_append(McpClient *c, const char *data, size_t n) {
    if (c->buf_len + n + 1 > c->buf_cap) {
        size_t cap = c->buf_cap ? c->buf_cap : 4096;
        while (cap < c->buf_len + n + 1) cap *= 2;
        c->buf = xrealloc(c->buf, cap);
        c->buf_cap = cap;
    }
    memcpy(c->buf + c->buf_len, data, n);
    c->buf_len += n;
    c->buf[c->buf_len] = '\0';
}

static int stdio_write_line(McpClient *c, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(c->in_fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

/* 从子进程 stdout 读取一行（不含换行）；超时/EOF 返回 NULL。 */
static char *stdio_read_line(McpClient *c, double deadline) {
    while (1) {
        char *nl = memchr(c->buf, '\n', c->buf_len);
        if (nl) {
            size_t n = (size_t)(nl - c->buf);
            char *line = xstrndup(c->buf, n);
            size_t rest = c->buf_len - (n + 1);
            memmove(c->buf, nl + 1, rest);
            c->buf_len = rest;
            c->buf[c->buf_len] = '\0';
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\r')) line[--l] = '\0';
            return line;
        }
        double left = deadline - mono_now();
        if (left <= 0) return NULL;
        struct pollfd pfd = {.fd = c->out_fd, .events = POLLIN};
        int pr = poll(&pfd, 1, (int)(left * 1000.0) + 1);
        if (pr <= 0) {
            if (pr < 0 && errno == EINTR) continue;
            return NULL;
        }
        char tmp[4096];
        ssize_t n = read(c->out_fd, tmp, sizeof(tmp));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return NULL;
        }
        buf_append(c, tmp, (size_t)n);
    }
}

static int send_stdio_message(McpClient *c, const Json *msg) {
    char *text = j_stringify_compact(msg);
    if (!text) return -1;
    size_t len = strlen(text);
    StrBuf sb;
    sb_init(&sb);
    sb_addn(&sb, text, len);
    sb_addch(&sb, '\n');
    free(text);
    int rc = stdio_write_line(c, sb.data, sb.len);
    sb_free(&sb);
    return rc;
}

static Json *handle_json_rpc(McpClient *c, const Json *msg, int wanted_id, int *matched, char **err_out) {
    if (!msg || msg->type != J_OBJ) return NULL;
    const char *method = j_get_str(msg, "method");
    if (method) {
        Json *idv = j_get(msg, "id");
        if (idv && (idv->type == J_NUM || idv->type == J_STR)) {
            Json *reply = j_obj();
            j_obj_set_str(reply, "jsonrpc", "2.0");
            j_obj_set(reply, "id", j_dup(idv));
            if (strcmp(method, "ping") == 0) {
                j_obj_set(reply, "result", j_obj());
            } else {
                Json *e = j_obj();
                j_obj_set_num(e, "code", -32601);
                j_obj_set_str(e, "message", "not supported by this client");
                j_obj_set(reply, "error", e);
            }
            if (c && !c->http) {
                if (send_stdio_message(c, reply) != 0) {
                    j_free(reply);
                    return NULL;
                }
            }
            j_free(reply);
        }
        return NULL;
    }
    Json *idv = j_get(msg, "id");
    int id_ok = 0;
    if (idv && idv->type == J_NUM && (int)idv->u.num == wanted_id) id_ok = 1;
    if (!id_ok) return NULL;
    *matched = 1;
    Json *err = j_get(msg, "error");
    if (err) {
        const char *m = NULL;
        if (err->type == J_OBJ) m = j_get_str(err, "message");
        else if (err->type == J_STR) m = err->u.str;
        set_err(err_out, mcp_err("%s", m ? m : "MCP server returned an error"));
        return NULL;
    }
    Json *res = j_get(msg, "result");
    return res ? j_dup(res) : j_obj();
}

static Json *parse_response_body(const char *body, size_t len, int wanted_id, char **err_out) {
    if (!body || len == 0) {
        set_err(err_out, xstrdup("MCP server returned an empty response"));
        return NULL;
    }
    /* 先尝试整个 body 作为 JSON（对象或数组）。 */
    Json *root = j_parse(body, len, NULL);
    if (root) {
        int matched = 0;
        if (root->type == J_ARR) {
            for (size_t i = 0; i < root->u.arr.len; i++) {
                Json *msg = j_arr_get(root, i);
                char *tmp_err = NULL;
                Json *res = handle_json_rpc(NULL, msg, wanted_id, &matched, &tmp_err);
                if (res) { j_free(root); return res; }
                if (matched) {
                    set_err(err_out, tmp_err);
                    j_free(root);
                    return NULL;
                }
                free(tmp_err);
            }
        } else if (root->type == J_OBJ) {
            Json *res = handle_json_rpc(NULL, root, wanted_id, &matched, err_out);
            if (root->type == J_OBJ && j_get_str(root, "method")) matched = -1;
            j_free(root);
            if (res || matched) return res;
        }
        j_free(root);
    }
    /* SSE：按空行分隔的 data: 事件。 */
    const char *p = body;
    const char *end = body + len;
    StrBuf event;
    sb_init(&event);
    int found = 0;
    Json *result = NULL;
    while (p <= end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (ll > 0 && p[ll - 1] == '\r') ll--;
        if (ll == 0) {
            if (event.len > 0) {
                Json *msg = j_parse(event.data, event.len, NULL);
                if (msg) {
                    int matched = 0;
                    char *tmp_err = NULL;
                    Json *res = handle_json_rpc(NULL, msg, wanted_id, &matched, &tmp_err);
                    if (res && !result) { result = res; found = 1; }
                    if (matched && !res) {
                        set_err(err_out, tmp_err);
                        tmp_err = NULL;
                        found = 1;
                    }
                    free(tmp_err);
                    j_free(msg);
                }
                sb_reset(&event);
            }
        } else if (ll > 5 && strncmp(p, "data:", 5) == 0) {
            const char *d = p + 5;
            size_t dl = ll - 5;
            while (dl > 0 && (*d == ' ' || *d == '\t')) { d++; dl--; }
            if (event.len) sb_addch(&event, '\n');
            sb_addn(&event, d, dl);
        }
        if (found) break;
        if (!nl) break;
        p = nl + 1;
    }
    sb_free(&event);
    if (result) return result;
    if (!err_out || !*err_out) set_err(err_out, xstrdup("MCP response did not contain the requested reply"));
    return NULL;
}

static const char *header_value(const char *headers, const char *name, char *out, size_t out_sz) {
    if (!headers) return NULL;
    size_t nl = strlen(name);
    const char *p = headers;
    while (*p) {
        const char *line_end = strchr(p, '\n');
        size_t len = line_end ? (size_t)(line_end - p) : strlen(p);
        if (len > nl && strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1;
            size_t vl = len - nl - 1;
            while (vl > 0 && (*v == ' ' || *v == '\t')) { v++; vl--; }
            while (vl > 0 && (v[vl - 1] == '\r' || v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
            if (vl >= out_sz) vl = out_sz - 1;
            memcpy(out, v, vl);
            out[vl] = '\0';
            return out;
        }
        if (!line_end) break;
        p = line_end + 1;
    }
    return NULL;
}

static int headers_have_authorization(const Json *hs) {
    if (!hs || hs->type != J_OBJ) return 0;
    for (size_t i = 0; i < hs->u.obj.len; i++) {
        if (strcasecmp(hs->u.obj.mem[i].key, "Authorization") == 0) return 1;
    }
    return 0;
}

static Json *http_request(McpClient *c, const Json *msg, int wanted_id, int is_notification, char **err_out) {
    char *payload = j_stringify_compact(msg);
    if (!payload) {
        set_err(err_out, xstrdup("could not serialize MCP message"));
        return NULL;
    }
    Json *result = NULL;
    int did_auth_retry = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        char **headers = xcalloc(12, sizeof(char *));
        int nh = 0, cap = 12;
        headers[nh++] = xstrdup("Content-Type: application/json");
        headers[nh++] = xstrdup("Accept: application/json, text/event-stream");
        if (c->session_id) headers[nh++] = xasprintf("Mcp-Session-Id: %s", c->session_id);
        if (c->protocol_version) headers[nh++] = xasprintf("MCP-Protocol-Version: %s", c->protocol_version);
        Json *hs = j_get(c->spec, "headers");
        int has_auth = headers_have_authorization(hs);
        if (hs && hs->type == J_OBJ) {
            for (size_t i = 0; i < hs->u.obj.len; i++) {
                const char *k = hs->u.obj.mem[i].key;
                Json *v = hs->u.obj.mem[i].val;
                if (!k || !v || v->type != J_STR || !v->u.str) continue;
                char *ev = expand_env(v->u.str);
                if (nh + 2 > cap) {
                    cap *= 2;
                    headers = xrealloc(headers, (size_t)cap * sizeof(char *));
                }
                headers[nh++] = xasprintf("%s: %s", k, ev);
                free(ev);
            }
        }
        if (!has_auth && c->auth_token && *c->auth_token) {
            if (nh + 2 > cap) {
                cap *= 2;
                headers = xrealloc(headers, (size_t)cap * sizeof(char *));
            }
            headers[nh++] = xasprintf("Authorization: Bearer %s", c->auth_token);
        }
        headers[nh] = NULL;
        HttpResult hr;
        long timeout = (long)(c->timeout_s > 0 ? c->timeout_s : MCP_DEFAULT_TIMEOUT);
        int rc = http_post(c->url, (const char *const *)headers, payload, strlen(payload),
                           "shellloom/" SL_VERSION, timeout, NULL, NULL, &hr);
        for (int i = 0; i < nh; i++) free(headers[i]);
        free(headers);
        if (rc != 0) {
            char *e = mcp_err("could not reach %s (%s)", c->url, hr.error[0] ? hr.error : "transport error");
            http_result_free(&hr);
            free(payload);
            set_err(err_out, e);
            return NULL;
        }
        char sid[256];
        if (header_value(hr.headers, "Mcp-Session-Id", sid, sizeof(sid)) && *sid) {
            free(c->session_id);
            c->session_id = xstrdup(sid);
        }
        if (hr.status == 401 && !did_auth_retry && !has_auth) {
            http_result_free(&hr);
            did_auth_retry = 1;
            char *nerr = NULL;
            char *ntok = NULL;
            if (c->auth_token && *c->auth_token) {
                ntok = mcp_oauth_token(c->name, c->url, 1, &nerr);
                free(nerr);
                nerr = NULL;
            }
            if (!ntok && mcp_oauth_autologin_enabled()) {
                char *lerr = NULL;
                if (mcp_oauth_login(c->name, c->url, c->spec, 0, 300.0, &lerr) == 0) {
                    ntok = mcp_oauth_token(c->name, c->url, 0, &nerr);
                }
                free(lerr);
                free(nerr);
                nerr = NULL;
            }
            if (ntok) {
                free(c->auth_token);
                c->auth_token = ntok;
                continue;
            }
            free(nerr);
            free(payload);
            set_err(err_out, xstrdup("MCP server requires authentication; run `shellloom mcp login NAME`."));
            return NULL;
        }
        if (hr.status == 401) {
            http_result_free(&hr);
            free(payload);
            set_err(err_out, xstrdup("MCP server rejected the OAuth token; run `shellloom mcp login NAME` to sign in again."));
            return NULL;
        }
        if (hr.status < 200 || hr.status >= 300) {
            char *detail = hr.body ? trim_dup(hr.body) : xstrdup("");
            if (strlen(detail) > 300) detail[300] = '\0';
            char *e = mcp_err("MCP server answered HTTP %d%s%s", hr.status, *detail ? ": " : "", detail);
            free(detail);
            http_result_free(&hr);
            free(payload);
            set_err(err_out, e);
            return NULL;
        }
        if (is_notification) {
            http_result_free(&hr);
            result = j_obj();
            break;
        }
        result = parse_response_body(hr.body ? hr.body : "", hr.body_len, wanted_id, err_out);
        http_result_free(&hr);
        break;
    }
    free(payload);
    return result;
}

static Json *mcp_request(McpClient *c, const char *method, const Json *params, char **err_out) {
    int id = ++c->next_id;
    Json *msg = j_obj();
    j_obj_set_str(msg, "jsonrpc", "2.0");
    j_obj_set_num(msg, "id", (double)id);
    j_obj_set_str(msg, "method", method);
    if (params) j_obj_set(msg, "params", j_dup(params));
    Json *result = NULL;
    if (c->http) {
        result = http_request(c, msg, id, 0, err_out);
        j_free(msg);
        return result;
    }
    if (send_stdio_message(c, msg) != 0) {
        j_free(msg);
        set_err(err_out, xstrdup("could not write to the MCP server (it may have exited)"));
        return NULL;
    }
    j_free(msg);
    double deadline = mono_now() + (c->timeout_s > 0 ? c->timeout_s : MCP_DEFAULT_TIMEOUT);
    while (1) {
        char *line = stdio_read_line(c, deadline);
        if (!line) {
            set_err(err_out, xstrdup("the MCP server closed its output or timed out"));
            return NULL;
        }
        if (!*line) {
            free(line);
            continue;
        }
        Json *parsed = j_parse(line, strlen(line), NULL);
        free(line);
        if (!parsed) continue;
        int matched = 0;
        Json *res = handle_json_rpc(c, parsed, id, &matched, err_out);
        j_free(parsed);
        if (res) return res;
        if (matched) return NULL;
    }
}

static void mcp_notify(McpClient *c, const char *method) {
    Json *msg = j_obj();
    j_obj_set_str(msg, "jsonrpc", "2.0");
    j_obj_set_str(msg, "method", method);
    if (c->http) {
        char *err = NULL;
        Json *r = http_request(c, msg, 0, 1, &err);
        j_free(r);
        free(err);
    } else {
        send_stdio_message(c, msg);
    }
    j_free(msg);
}

McpClient *mcp_client_open(const char *name, const Json *spec, double timeout_s, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!spec_is_valid(spec)) {
        set_err(err_out, xstrdup("MCP server needs a command or a url"));
        return NULL;
    }
    McpClient *c = xcalloc(1, sizeof(*c));
    c->name = xstrdup(name ? name : "");
    c->spec = j_dup(spec);
    c->timeout_s = timeout_s > 0 ? timeout_s : MCP_DEFAULT_TIMEOUT;
    c->in_fd = c->out_fd = -1;
    c->pid = -1;
    const char *url = j_get_str(spec, "url");
    if (url && *url) {
        c->http = 1;
        c->url = xstrdup(url);
        char *terr = NULL;
        c->auth_token = mcp_oauth_token(name, c->url, 0, &terr);
        free(terr);
    } else {
        const char *cmd = j_get_str(spec, "command");
        if (!cmd || !*cmd) {
            mcp_client_close(c);
            set_err(err_out, xstrdup("MCP server command is empty"));
            return NULL;
        }
        int in_pipe[2], out_pipe[2];
        if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
            if (errno) {}
            mcp_client_close(c);
            set_err(err_out, xstrdup("could not create pipes for the MCP server"));
            return NULL;
        }
        pid_t pid = fork();
        if (pid < 0) {
            close(in_pipe[0]); close(in_pipe[1]); close(out_pipe[0]); close(out_pipe[1]);
            mcp_client_close(c);
            set_err(err_out, xstrdup("could not start the MCP server"));
            return NULL;
        }
        if (pid == 0) {
            dup2(in_pipe[0], STDIN_FILENO);
            dup2(out_pipe[1], STDOUT_FILENO);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
            close(in_pipe[0]); close(in_pipe[1]); close(out_pipe[0]); close(out_pipe[1]);
            const char *cwd = j_get_str(spec, "cwd");
            if (cwd && *cwd) { (void)chdir(cwd); }
            Json *env = j_get(spec, "env");
            if (env && env->type == J_OBJ) {
                for (size_t i = 0; i < env->u.obj.len; i++) {
                    const char *k = env->u.obj.mem[i].key;
                    Json *v = env->u.obj.mem[i].val;
                    if (!k || !*k || !v || v->type != J_STR) continue;
                    char *ev = expand_env(v->u.str ? v->u.str : "");
                    setenv(k, ev, 1);
                    free(ev);
                }
            }
            Json *args = j_get(spec, "args");
            size_t nargs = args && args->type == J_ARR ? args->u.arr.len : 0;
            char **argv = xcalloc(nargs + 3, sizeof(char *));
            argv[0] = (char *)cmd;
            int k = 1;
            for (size_t i = 0; i < nargs; i++) {
                Json *a = j_arr_get(args, i);
                argv[k++] = (a && a->type == J_STR && a->u.str) ? a->u.str : (char *)"";
            }
            argv[k] = NULL;
            execvp(cmd, argv);
            _exit(127);
        }
        close(in_pipe[0]);
        close(out_pipe[1]);
        c->pid = pid;
        c->in_fd = in_pipe[1];
        c->out_fd = out_pipe[0];
    }
    Json *params = j_obj();
    j_obj_set_str(params, "protocolVersion", MCP_PROTOCOL);
    j_obj_set(params, "capabilities", j_obj());
    Json *ci = j_obj();
    j_obj_set_str(ci, "name", "shellloom");
    j_obj_set_str(ci, "version", SL_VERSION);
    j_obj_set(params, "clientInfo", ci);
    char *err = NULL;
    Json *hello = mcp_request(c, "initialize", params, &err);
    j_free(params);
    if (!hello) {
        mcp_client_close(c);
        set_err(err_out, err ? err : xstrdup("MCP initialize failed"));
        return NULL;
    }
    if (c->http) {
        const char *pv = j_get_str(hello, "protocolVersion");
        c->protocol_version = xstrdup(pv && *pv ? pv : MCP_PROTOCOL);
    }
    j_free(hello);
    mcp_notify(c, "notifications/initialized");
    return c;
}

void mcp_client_close(McpClient *c) {
    if (!c) return;
    if (c->in_fd >= 0) close(c->in_fd);
    if (c->pid > 0) {
        int status = 0;
        int done = 0;
        for (int i = 0; i < 20; i++) {
            pid_t r = waitpid(c->pid, &status, WNOHANG);
            if (r == c->pid) { done = 1; break; }
            usleep(10000);
        }
        if (!done) {
            kill(c->pid, SIGTERM);
            usleep(50000);
            if (waitpid(c->pid, &status, WNOHANG) != c->pid) {
                kill(c->pid, SIGKILL);
                waitpid(c->pid, &status, 0);
            }
        }
    }
    if (c->out_fd >= 0) close(c->out_fd);
    free(c->buf);
    free(c->name);
    j_free(c->spec);
    free(c->url);
    free(c->session_id);
    free(c->protocol_version);
    free(c->auth_token);
    free(c);
}

Json *mcp_client_tools(McpClient *c, char **err_out) {
    if (err_out) *err_out = NULL;
    Json *found = j_arr();
    char *cursor = NULL;
    for (int page_i = 0; page_i < 50; page_i++) {
        Json *params = NULL;
        if (cursor) {
            params = j_obj();
            j_obj_set_str(params, "cursor", cursor);
        }
        Json *page = mcp_request(c, "tools/list", params, err_out);
        j_free(params);
        if (!page) {
            j_free(found);
            free(cursor);
            return NULL;
        }
        Json *tools = j_get(page, "tools");
        if (tools && tools->type == J_ARR) {
            for (size_t i = 0; i < tools->u.arr.len; i++) {
                Json *t = j_arr_get(tools, i);
                if (t && t->type == J_OBJ && j_get_str(t, "name")) j_arr_push(found, j_dup(t));
            }
        }
        const char *next = j_get_str(page, "nextCursor");
        if (!next || !*next) {
            j_free(page);
            free(cursor);
            return found;
        }
        if (cursor && strcmp(cursor, next) == 0) {
            j_free(page);
            free(cursor);
            j_free(found);
            set_err(err_out, xstrdup("MCP server returned a repeated tools/list cursor"));
            return NULL;
        }
        free(cursor);
        cursor = xstrdup(next);
        j_free(page);
    }
    free(cursor);
    j_free(found);
    set_err(err_out, xstrdup("MCP tool list exceeded 50 pages"));
    return NULL;
}

Json *mcp_client_call(McpClient *c, const char *tool, const Json *arguments, char **err_out) {
    if (err_out) *err_out = NULL;
    Json *params = j_obj();
    j_obj_set_str(params, "name", tool ? tool : "");
    j_obj_set(params, "arguments", arguments && arguments->type == J_OBJ ? j_dup(arguments) : j_obj());
    Json *res = mcp_request(c, "tools/call", params, err_out);
    j_free(params);
    return res;
}

static Json *mcp_client_list_paged(McpClient *c, const char *method, const char *key, int max_pages, char **err_out) {
    if (err_out) *err_out = NULL;
    Json *found = j_arr();
    char *cursor = NULL;
    for (int page_i = 0; page_i < max_pages; page_i++) {
        Json *params = NULL;
        if (cursor) {
            params = j_obj();
            j_obj_set_str(params, "cursor", cursor);
        }
        Json *page = mcp_request(c, method, params, err_out);
        j_free(params);
        if (!page) {
            j_free(found);
            free(cursor);
            return NULL;
        }
        Json *items = j_get(page, key);
        if (items && items->type == J_ARR) {
            for (size_t i = 0; i < j_len(items); i++) {
                Json *it = j_arr_get(items, i);
                if (it && it->type == J_OBJ) j_arr_push(found, j_dup(it));
            }
        }
        const char *next = j_get_str(page, "nextCursor");
        if (!next || !*next) {
            j_free(page);
            free(cursor);
            return found;
        }
        if (cursor && strcmp(cursor, next) == 0) {
            j_free(page);
            free(cursor);
            j_free(found);
            set_err(err_out, xstrdup("MCP server returned a repeated cursor"));
            return NULL;
        }
        free(cursor);
        cursor = xstrdup(next);
        j_free(page);
    }
    free(cursor);
    j_free(found);
    set_err(err_out, xstrdup("MCP list exceeded page limit"));
    return NULL;
}

Json *mcp_client_resources(McpClient *c, char **err_out) {
    return mcp_client_list_paged(c, "resources/list", "resources", 50, err_out);
}

Json *mcp_client_resource_templates(McpClient *c, char **err_out) {
    return mcp_client_list_paged(c, "resources/templates/list", "resourceTemplates", 50, err_out);
}

Json *mcp_client_read_resource(McpClient *c, const char *uri, char **err_out) {
    if (err_out) *err_out = NULL;
    Json *params = j_obj();
    j_obj_set_str(params, "uri", uri ? uri : "");
    Json *res = mcp_request(c, "resources/read", params, err_out);
    j_free(params);
    return res;
}

Json *mcp_client_prompts(McpClient *c, char **err_out) {
    return mcp_client_list_paged(c, "prompts/list", "prompts", 50, err_out);
}

Json *mcp_client_get_prompt(McpClient *c, const char *name, const Json *arguments, char **err_out) {
    if (err_out) *err_out = NULL;
    Json *params = j_obj();
    j_obj_set_str(params, "name", name ? name : "");
    if (arguments && arguments->type == J_OBJ) j_obj_set(params, "arguments", j_dup(arguments));
    Json *res = mcp_request(c, "prompts/get", params, err_out);
    j_free(params);
    return res;
}

char *mcp_result_text(const Json *result) {
    StrBuf out;
    sb_init(&out);
    Json *content = result && result->type == J_OBJ ? j_get(result, "content") : NULL;
    if (content && content->type == J_ARR) {
        for (size_t i = 0; i < content->u.arr.len; i++) {
            Json *part = j_arr_get(content, i);
            if (!part || part->type != J_OBJ) continue;
            const char *kind = j_get_str(part, "type");
            if (kind && strcmp(kind, "text") == 0) {
                const char *t = j_get_str(part, "text");
                if (t) { if (out.len) sb_addch(&out, '\n'); sb_add(&out, t); }
            } else if (kind && strcmp(kind, "resource") == 0) {
                Json *res = j_get(part, "resource");
                const char *rt = res && res->type == J_OBJ ? j_get_str(res, "text") : NULL;
                const char *uri = res && res->type == J_OBJ ? j_get_str(res, "uri") : NULL;
                if (out.len) sb_addch(&out, '\n');
                if (rt) sb_add(&out, rt);
                else if (uri) sb_addf(&out, "[resource %s]", uri);
            } else if (kind && strcmp(kind, "resource_link") == 0) {
                const char *uri = j_get_str(part, "uri");
                if (out.len) sb_addch(&out, '\n');
                sb_addf(&out, "[resource %s]", uri ? uri : "");
            } else if (kind && (strcmp(kind, "image") == 0 || strcmp(kind, "audio") == 0)) {
                const char *mt = j_get_str(part, "mimeType");
                if (out.len) sb_addch(&out, '\n');
                sb_addf(&out, "[%s (%s)]", kind, mt ? mt : "unknown");
            } else {
                char *s = j_stringify_compact(part);
                if (s) { if (out.len) sb_addch(&out, '\n'); sb_add(&out, s); free(s); }
            }
        }
    }
    if (out.len == 0 && result && result->type == J_OBJ) {
        Json *sc = j_get(result, "structuredContent");
        if (sc) {
            char *s = j_stringify(sc, 1, NULL);
            if (s) { sb_add(&out, s); free(s); }
        }
    }
    return sb_detach(&out);
}
