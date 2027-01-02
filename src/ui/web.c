/* shellloom — 仅本机访问的浏览器界面：HTTP/1.1 + SSE，复用同一套 Agent/Session。 */
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "web.h"
#include "agent.h"
#include "config.h"
#include "auth.h"
#include "session.h"
#include "util.h"
#include "web_assets.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    char *id;
    char *dir;
    Agent *a;
} LoadedSession;

typedef struct {
    LoadedSession *loaded;
    int nloaded;
    char *cwd;
    int next_tool;
} WebServer;

static WebServer g_web;

static LoadedSession *web_find_loaded(const char *id) {
    if (!id) return NULL;
    for (int i = 0; i < g_web.nloaded; i++)
        if (strcmp(g_web.loaded[i].id, id) == 0) return &g_web.loaded[i];
    return NULL;
}

static void web_unload(const char *id) {
    for (int i = 0; i < g_web.nloaded; i++) {
        if (strcmp(g_web.loaded[i].id, id) == 0) {
            agent_free(g_web.loaded[i].a);
            free(g_web.loaded[i].id);
            free(g_web.loaded[i].dir);
            g_web.loaded[i] = g_web.loaded[g_web.nloaded - 1];
            g_web.nloaded--;
            return;
        }
    }
}

static int id_safe(const char *id) {
    if (!id || !*id || strlen(id) > 128) return 0;
    for (const char *p = id; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) return 0;
    }
    return strcmp(id, ".") != 0 && strcmp(id, "..") != 0;
}

static int write_all(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static void http_reply(int fd, int status, const char *ctype, const char *body, size_t len) {
    const char *reason = status == 200 ? "OK" : status == 201 ? "Created" : status == 204 ? "No Content" :
                         status == 400 ? "Bad Request" : status == 404 ? "Not Found" :
                         status == 405 ? "Method Not Allowed" : status == 409 ? "Conflict" :
                         status == 413 ? "Payload Too Large" : status == 500 ? "Internal Server Error" : "Error";
    char head[512];
    int hl = snprintf(head, sizeof(head),
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                      "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                      status, reason, ctype, len);
    write_all(fd, head, (size_t)hl);
    if (len > 0) write_all(fd, body, len);
}

static void json_reply(int fd, int status, Json *obj) {
    char *text = j_stringify_compact(obj);
    http_reply(fd, status, "application/json; charset=utf-8", text ? text : "{}", strlen(text ? text : "{}"));
    free(text);
}

static void error_reply(int fd, int status, const char *message) {
    Json *o = j_obj();
    j_obj_set_str(o, "error", message ? message : "error");
    json_reply(fd, status, o);
    j_free(o);
}

static void url_decode_path(const char *s, char *out, size_t n) {
    size_t o = 0;
    for (size_t i = 0; s && s[i] && o + 1 < n; i++) {
        char c = s[i];
        if (c == '%' && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            char h[3] = {s[i + 1], s[i + 2], 0};
            out[o++] = (char)strtol(h, NULL, 16);
            i += 2;
        } else out[o++] = c;
    }
    out[o] = '\0';
}

static int read_request(int fd, char **method_out, char **path_out, char **body_out, size_t *body_len_out) {
    StrBuf buf;
    sb_init(&buf);
    char tmp[4096];
    const char *hdr_end = NULL;
    size_t header_scan = 0;
    while (!hdr_end) {
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) { sb_free(&buf); return 0; }
        sb_addn(&buf, tmp, (size_t)n);
        if (buf.len > 128 * 1024) { sb_free(&buf); return 0; }
        /* 在新增部分附近查找 \r\n\r\n */
        size_t start = header_scan > 3 ? header_scan - 3 : 0;
        char *hit = NULL;
        if (buf.len >= start + 4) {
            char *p = buf.data + start;
            hit = strstr(p, "\r\n\r\n");
        }
        if (hit) { hdr_end = hit + 4; break; }
        header_scan = buf.len;
    }
    size_t hlen = (size_t)(hdr_end - buf.data);
    char *header = xstrndup(buf.data, hlen);
    char *line_end = strchr(header, '\r');
    if (!line_end) { free(header); sb_free(&buf); return 0; }
    *line_end = '\0';
    char method[16] = "", target[2048] = "";
    if (sscanf(header, "%15s %2047s", method, target) != 2) { free(header); sb_free(&buf); return 0; }
    size_t content_len = 0;
    int chunked = 0;
    const char *p = line_end + 2;
    while (*p) {
        const char *end = strstr(p, "\r\n");
        if (!end) break;
        size_t ll = (size_t)(end - p);
        if (ll >= 14 && strncasecmp(p, "Content-Length", 14) == 0) {
            const char *c = p + 14;
            while (c < end && (*c == ':' || *c == ' ' || *c == '\t')) c++;
            content_len = (size_t)strtoul(c, NULL, 10);
        } else if (ll >= 18 && strncasecmp(p, "Transfer-Encoding", 17) == 0) {
            if (strcasestr(p, "chunked")) chunked = 1;
        }
        p = end + 2;
    }
    free(header);
    if (content_len > 16 * 1024 * 1024 || chunked) { sb_free(&buf); return 0; }
    char *body = NULL;
    size_t blen = 0;
    size_t have = buf.len - hlen;
    if (have >= content_len) {
        blen = content_len;
        body = xmalloc(blen + 1);
        memcpy(body, buf.data + hlen, blen);
    } else {
        body = xmalloc(content_len + 1);
        memcpy(body, buf.data + hlen, have);
        blen = have;
        while (blen < content_len) {
            ssize_t n = recv(fd, body + blen, content_len - blen, 0);
            if (n <= 0) { free(body); sb_free(&buf); return 0; }
            blen += (size_t)n;
        }
    }
    body[blen] = '\0';
    sb_free(&buf);
    *method_out = xstrdup(method);
    *path_out = xstrdup(target);
    *body_out = body;
    *body_len_out = blen;
    return 1;
}

/* ------------------------------------------------------------------ 会话与 Agent */

static char *web_session_dir(const char *id) {
    if (!id_safe(id)) return NULL;
    char *root = sessions_dir();
    char *dir = path_join(root, id);
    free(root);
    char *cfg = path_join(dir, "config.json");
    int ok = is_dir(dir) && file_exists(cfg);
    free(cfg);
    if (!ok) { free(dir); return NULL; }
    return dir;
}

static Agent *web_agent(const char *id, char **dir_out) {
    LoadedSession *ls = web_find_loaded(id);
    if (ls) {
        if (dir_out) *dir_out = xstrdup(ls->dir);
        return ls->a;
    }
    char *dir = web_session_dir(id);
    if (!dir) return NULL;
    Agent *a = agent_new(dir, 1);
    agent_start(a);
    a->log_stderr = 0;
    a->quiet_stderr = 1;
    g_web.loaded = xrealloc(g_web.loaded, (size_t)(g_web.nloaded + 1) * sizeof(LoadedSession));
    g_web.loaded[g_web.nloaded].id = xstrdup(id);
    g_web.loaded[g_web.nloaded].dir = xstrdup(dir);
    g_web.loaded[g_web.nloaded].a = a;
    g_web.nloaded++;
    if (dir_out) *dir_out = dir;
    else free(dir);
    return a;
}

static char *web_session_title(const char *dir) {
    SessionInfo info;
    if (session_read_info(dir, &info) == 0) {
        if (info.title && *info.title) {
            char *t = xstrdup(info.title);
            session_info_free(&info);
            return t;
        }
        session_info_free(&info);
    }
    char *jp = path_join(dir, "log/journal.jsonl");
    size_t len = 0;
    char *journal = read_file(jp, &len);
    free(jp);
    char *title = NULL;
    if (journal) {
        char *save = NULL;
        for (char *line = strtok_r(journal, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            Json *rec = j_parse(line, strlen(line), NULL);
            if (!rec || rec->type != J_OBJ) { j_free(rec); continue; }
            const char *kind = j_get_str(rec, "kind");
            const char *text = j_get_str(rec, "text");
            if (kind && strcmp(kind, "user") == 0 && text && *text) {
                const char *body = session_strip_context_prefix(text);
                char *trim = trim_dup(body);
                if (!*trim) { free(trim); j_free(rec); continue; }
                title = utf8_truncate_dup(trim, 80);
                free(trim);
                j_free(rec);
                break;
            }
            j_free(rec);
        }
        free(journal);
    }
    if (!title) {
        char *tp = path_join(dir, "task.md");
        char *task = read_file(tp, NULL);
        free(tp);
        if (task) {
            char *trim = trim_dup(task);
            title = utf8_truncate_dup(trim, 64);
            free(trim); free(task);
        }
    }
    if (!title) title = xstrdup("(no messages yet)");
    return title;
}

static void append_message_text(Json *arr, const char *role, const char *text) {
    if (!text || !*text) return;
    Json *m = j_obj();
    j_obj_set_str(m, "role", role);
    j_obj_set_str(m, "text", text);
    j_arr_push(arr, m);
}

static char *content_plain_text(const Json *content) {
    StrBuf sb;
    sb_init(&sb);
    if (!content) return sb_detach(&sb);
    if (content->type == J_STR) { sb_add(&sb, content->u.str ? content->u.str : ""); return sb_detach(&sb); }
    if (content->type == J_ARR) {
        for (size_t i = 0; i < j_len(content); i++) {
            Json *p = j_arr_get(content, i);
            if (!p || p->type != J_OBJ) continue;
            const char *pt = j_get_str(p, "type");
            const char *t = j_get_str(p, "text");
            if (t && pt && (strcmp(pt, "input_text") == 0 || strcmp(pt, "output_text") == 0 ||
                            strcmp(pt, "text") == 0)) {
                if (sb.len) sb_addch(&sb, '\n');
                sb_add(&sb, t);
            }
        }
    }
    return sb_detach(&sb);
}

static Json *web_messages_from_transcript(const char *dir) {
    Json *messages = j_arr();
    char *tp = path_join(dir, "transcript.json");
    Json *tr = config_read_json(tp);
    free(tp);
    Json *items = tr ? j_get(tr, "items") : NULL;
    if (!items || items->type != J_ARR) {
        j_free(tr);
        return messages;
    }
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (!it || it->type != J_OBJ) continue;
        const char *type = j_get_str(it, "type");
        if (type && strcmp(type, "message") == 0) {
            const char *role = j_get_str(it, "role");
            char *text = content_plain_text(j_get(it, "content"));
            if (role && strcmp(role, "user") == 0) {
                const char *body = session_strip_context_prefix(text);
                char *trim = trim_dup(body);
                if (*trim) append_message_text(messages, "user", trim);
                free(trim);
            } else if (role && strcmp(role, "assistant") == 0) {
                char *trim = trim_dup(text);
                if (*trim) append_message_text(messages, "assistant", trim);
                free(trim);
            }
            free(text);
        } else if (type && strcmp(type, "function_call") == 0) {
            Json *m = j_obj();
            j_obj_set_str(m, "role", "tool");
            const char *name = j_get_str(it, "name");
            j_obj_set_str(m, "name", name ? name : "tool");
            const char *cid = j_get_str(it, "call_id");
            j_obj_set_str(m, "call_id", cid ? cid : "");
            const char *args_text = j_get_str(it, "arguments");
            Json *args = args_text ? j_parse(args_text, strlen(args_text), NULL) : NULL;
            const char *desc = args && args->type == J_OBJ ? j_get_str(args, "description") : NULL;
            const char *cmd = args && args->type == J_OBJ ? j_get_str(args, "command") : NULL;
            j_obj_set_str(m, "title", (desc && *desc) ? desc : (name ? name : "tool"));
            j_obj_set_str(m, "command", cmd ? cmd : "");
            j_obj_set_str(m, "output", "");
            j_free(args);
            j_arr_push(messages, m);
        } else if (type && strcmp(type, "function_call_output") == 0) {
            const char *cid = j_get_str(it, "call_id");
            const char *out = j_get_str(it, "output");
            Json *target = NULL;
            for (size_t k = j_len(messages); k > 0; k--) {
                Json *m = j_arr_get(messages, k - 1);
                const char *role = j_get_str(m, "role");
                const char *mcid = j_get_str(m, "call_id");
                if (role && strcmp(role, "tool") == 0 && mcid && cid && strcmp(mcid, cid) == 0) {
                    target = m;
                    break;
                }
            }
            if (target && out) {
                char *trunc = utf8_truncate_dup(out, 12000);
                j_obj_set_str(target, "output", trunc);
                free(trunc);
            }
        }
    }
    j_free(tr);
    return messages;
}

static Json *web_session_detail(const char *id) {
    char *dir = web_session_dir(id);
    if (!dir) return NULL;
    SessionInfo info;
    session_read_info(dir, &info);
    char *title = web_session_title(dir);
    char *cp = path_join(dir, "config.json");
    Json *cfg = config_read_json(cp);
    free(cp);
    char *mp = path_join(dir, ".state/meta.json");
    Json *meta = config_read_json(mp);
    free(mp);
    char *sp = path_join(dir, ".state/snapshots.json");
    Json *snaps = config_read_json(sp);
    free(sp);
    Json *o = j_obj();
    j_obj_set_str(o, "id", id);
    j_obj_set_str(o, "title", title);
    j_obj_set_str(o, "cwd", info.cwd ? info.cwd : "");
    j_obj_set_str(o, "project", info.project ? info.project : "");
    j_obj_set_str(o, "mode", info.interactive ? "tty" : "print");
    j_obj_set_str(o, "created", info.created ? info.created : "");
    j_obj_set_str(o, "model", cfg ? j_get_str(cfg, "model") : "");
    j_obj_set_str(o, "provider", cfg ? j_get_str(cfg, "provider") : "");
    j_obj_set_str(o, "effort", cfg ? j_get_str(cfg, "reasoning_effort") : "");
    j_obj_set_str(o, "profile", cfg ? j_get_str(cfg, "profile") : "");
    if (info.worktree_branch && *info.worktree_branch) j_obj_set_str(o, "worktree", info.worktree_branch);
    j_obj_set_str(o, "status", meta ? j_get_str(meta, "status") : "");
    j_obj_set_num(o, "turn", meta ? j_get_num(meta, "turn", 0) : 0);
    j_obj_set_num(o, "cost_usd", meta ? j_get_num(meta, "cost_usd", 0) : 0);
    j_obj_set_bool(o, "can_undo", snaps && snaps->type == J_ARR && j_len(snaps) > 0);
    Json *messages = web_messages_from_transcript(dir);
    j_obj_set(o, "messages", messages);
    j_free(snaps);
    j_free(meta);
    j_free(cfg);
    free(title);
    session_info_free(&info);
    free(dir);
    return o;
}

/* ------------------------------------------------------------------ SSE 流式回合 */

typedef struct {
    int fd;
    int tool_seq;
    char *tool_id;
} WebStream;

static void sse_emit(WebStream *ws, Json *obj) {
    char *line = j_stringify_compact(obj);
    if (!line) return;
    write_all(ws->fd, "data: ", 6);
    write_all(ws->fd, line, strlen(line));
    write_all(ws->fd, "\n\n", 2);
    free(line);
}

static void web_cb_delta(const char *kind, const char *text, void *ud) {
    WebStream *ws = ud;
    if (!text || !*text) return;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "delta");
    j_obj_set_str(o, "kind", kind ? kind : "text");
    j_obj_set_str(o, "text", text);
    sse_emit(ws, o);
    j_free(o);
}

static void web_cb_retry(const char *reason, double wait_s, int attempt, int max_attempts, void *ud) {
    WebStream *ws = ud;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "retry");
    j_obj_set_str(o, "reason", reason ? reason : "");
    j_obj_set_num(o, "wait_s", wait_s);
    j_obj_set_num(o, "attempt", attempt);
    j_obj_set_num(o, "max", max_attempts);
    if (max_attempts <= 0) j_obj_set_bool(o, "unbounded", 1);
    sse_emit(ws, o);
    j_free(o);
}

static void web_cb_tool_start(const char *name, const Json *args, const char *opath, void *ud) {
    (void)opath;
    WebStream *ws = ud;
    free(ws->tool_id);
    ws->tool_id = xasprintf("tool%d", ++ws->tool_seq);
    Json *o = j_obj();
    j_obj_set_str(o, "type", "tool_start");
    j_obj_set_str(o, "id", ws->tool_id);
    j_obj_set_str(o, "name", name ? name : "tool");
    const char *desc = args && args->type == J_OBJ ? j_get_str(args, "description") : NULL;
    const char *cmd = args && args->type == J_OBJ ? j_get_str(args, "command") : NULL;
    j_obj_set_str(o, "title", (desc && *desc) ? desc : (name ? name : "tool"));
    j_obj_set_str(o, "command", cmd ? cmd : "");
    if (args) j_obj_set(o, "args", j_dup(args));
    sse_emit(ws, o);
    j_free(o);
}

static void web_cb_tool_end(const char *name, const Json *args, const char *result, void *ud) {
    (void)args;
    WebStream *ws = ud;
    if (!ws->tool_id) return;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "tool_end");
    j_obj_set_str(o, "id", ws->tool_id);
    j_obj_set_str(o, "name", name ? name : "tool");
    char *trunc = result ? utf8_truncate_dup(result, 20000) : xstrdup("");
    j_obj_set_str(o, "result", trunc);
    free(trunc);
    sse_emit(ws, o);
    j_free(o);
    free(ws->tool_id);
    ws->tool_id = NULL;
}

/* ------------------------------------------------------------------ API 处理 */

static void handle_state(int fd) {
    Json *settings = settings_read();
    Json *o = j_obj();
    j_obj_set_str(o, "version", SL_VERSION);
    j_obj_set_str(o, "cwd", g_web.cwd ? g_web.cwd : "");
    const char *provider = j_get_str(settings, "provider");
    if (!provider) provider = SL_PROVIDER_RESPONSES;
    const char *model = j_get_str(settings, "model");
    if (!model) model = provider_default_model(provider);
    const char *base = j_get_str(settings, "api_base");
    if (!base) base = provider_default_api_base(provider);
    j_obj_set_str(o, "provider", provider);
    j_obj_set_str(o, "model", model ? model : "");
    j_obj_set_str(o, "api_base", base ? base : "");
    j_obj_set_str(o, "effort", j_get_str(settings, "reasoning_effort") ? j_get_str(settings, "reasoning_effort") : "high");
    j_obj_set_str(o, "auth", j_get_str(settings, "auth") ? j_get_str(settings, "auth") : "auto");
    int pn = 0;
    char **names = config_profile_names(&pn);
    Json *profiles = j_arr();
    for (int i = 0; i < pn; i++) j_arr_push(profiles, j_str(names[i]));
    config_profile_names_free(names, pn);
    j_obj_set(o, "profiles", profiles);
    const char *active = j_get_str(settings, "active_profile");
    j_obj_set_str(o, "active_profile", active ? active : "");
    j_obj_set_bool(o, "chatgpt_signed_in", auth_has_chatgpt());
    char *email = auth_chatgpt_email();
    if (email) j_obj_set_str(o, "chatgpt_email", email);
    free(email);
    j_obj_set_bool(o, "google_available", auth_google_available());
    j_obj_set_bool(o, "next_question", j_get_bool(settings, "next_question", 0));
    json_reply(fd, 200, o);
    j_free(o);
    j_free(settings);
}

static void handle_sessions_list(int fd, const char *query) {
    int all = 0;
    if (query && strstr(query, "all=1")) all = 1;
    const char *want = g_web.cwd;
    char resolved[PATH_MAX];
    if (g_web.cwd && realpath(g_web.cwd, resolved)) want = resolved;
    int n = 0;
    char **dirs = session_list_all(&n);
    Json *arr = j_arr();
    for (int i = 0; i < n; i++) {
        SessionInfo info;
        if (session_read_info(dirs[i], &info) != 0) { session_info_free(&info); continue; }
        char target[PATH_MAX], ptarget[PATH_MAX];
        const char *tcwd = info.cwd ? (realpath(info.cwd, target) ? target : info.cwd) : "";
        const char *tproj = info.project ? (realpath(info.project, ptarget) ? ptarget : info.project) : tcwd;
        if (!all && want && strcmp(tcwd, want) != 0 && strcmp(tproj, want) != 0) {
            session_info_free(&info);
            continue;
        }
        const char *id = info.id ? info.id : path_basename(dirs[i]);
        char *title = web_session_title(dirs[i]);
        char *cp = path_join(dirs[i], "config.json");
        Json *cfg = config_read_json(cp);
        free(cp);
        char *mp = path_join(dirs[i], ".state/meta.json");
        Json *meta = config_read_json(mp);
        free(mp);
        Json *o = j_obj();
        j_obj_set_str(o, "id", id);
        j_obj_set_str(o, "title", title);
        j_obj_set_str(o, "mode", info.interactive ? "tty" : "print");
        j_obj_set_str(o, "created", info.created ? info.created : "");
        j_obj_set_str(o, "cwd", info.cwd ? info.cwd : "");
        j_obj_set_str(o, "model", cfg ? j_get_str(cfg, "model") : "");
        j_obj_set_str(o, "provider", cfg ? j_get_str(cfg, "provider") : "");
        j_obj_set_str(o, "status", meta ? j_get_str(meta, "status") : "");
        if (info.worktree_branch && *info.worktree_branch) j_obj_set_str(o, "worktree", info.worktree_branch);
        j_arr_push(arr, o);
        free(title);
        j_free(cfg);
        j_free(meta);
        session_info_free(&info);
    }
    for (int i = 0; i < n; i++) free(dirs[i]);
    free(dirs);
    Json *out = j_obj();
    j_obj_set(out, "sessions", arr);
    json_reply(fd, 200, out);
    j_free(out);
}

static void handle_session_create(int fd, const char *body, size_t blen) {
    Json *b = body && blen ? j_parse(body, blen, NULL) : j_obj();
    if (!b || b->type != J_OBJ) {
        j_free(b);
        error_reply(fd, 400, "Request body must be a JSON object.");
        return;
    }
    Json *settings = settings_read();
    const char *prof = b && b->type == J_OBJ ? j_get_str(b, "profile") : NULL;
    if (!prof || !*prof) prof = j_get_str(settings, "active_profile");
    if (prof && *prof) {
        char *err = NULL;
        if (config_profile_merge_settings(settings, prof, &err) != 0) {
            error_reply(fd, 400, err ? err : "Unknown profile.");
            free(err);
            j_free(settings);
            j_free(b);
            return;
        }
        free(err);
    }
    Json *ov = j_obj();
    if (b && b->type == J_OBJ) {
        const char *keys[] = {"model", "effort", "provider", "api_base", "api_key_env", "auth", NULL};
        for (int i = 0; keys[i]; i++) {
            const char *v = j_get_str(b, keys[i]);
            if (v && *v) j_obj_set_str(ov, keys[i], v);
        }
    }
    Json *cfgjson = config_new_session_json(g_web.cwd, 1, settings, ov);
    j_free(ov);
    j_free(settings);
    const char *base_err = j_get_str(cfgjson, "api_base_error");
    if (base_err) {
        error_reply(fd, 400, base_err);
        j_free(cfgjson);
        j_free(b);
        return;
    }
    int trusted = settings_trust(g_web.cwd) == 1;
    j_obj_set_bool(cfgjson, "project_instructions", trusted);
    /* Web 端的 request_user_input 目前没有异步提问 UI，禁用以免读取服务进程 stdin。 */
    j_obj_set_bool(cfgjson, "request_user_input", 0);
    if (prof && *prof) j_obj_set_str(cfgjson, "profile", prof);
    char *dir = session_create(g_web.cwd, 1, cfgjson);
    j_free(cfgjson);
    j_free(b);
    if (!dir) {
        error_reply(fd, 500, "Could not create a session directory.");
        return;
    }
    const char *id = path_basename(dir);
    Agent *a = agent_new(dir, 1);
    agent_start(a);
    a->log_stderr = 0;
    a->quiet_stderr = 1;
    g_web.loaded = xrealloc(g_web.loaded, (size_t)(g_web.nloaded + 1) * sizeof(LoadedSession));
    g_web.loaded[g_web.nloaded].id = xstrdup(id);
    g_web.loaded[g_web.nloaded].dir = xstrdup(dir);
    g_web.loaded[g_web.nloaded].a = a;
    g_web.nloaded++;
    Json *out = j_obj();
    j_obj_set_str(out, "sessionId", id);
    json_reply(fd, 201, out);
    j_free(out);
    free(dir);
}

static void handle_prompt(int fd, const char *id, const char *body, size_t blen) {
    Json *b = body && blen ? j_parse(body, blen, NULL) : NULL;
    if (!b || b->type != J_OBJ) {
        j_free(b);
        error_reply(fd, 400, "Request body must be a JSON object with text.");
        return;
    }
    const char *text = j_get_str(b, "text");
    char *text_trim = text ? trim_dup(text) : xstrdup("");
    if (!text || !text_trim[0]) {
        free(text_trim);
        j_free(b);
        error_reply(fd, 400, "Message text is required.");
        return;
    }
    free(text_trim);
    Agent *a = web_agent(id, NULL);
    if (!a) {
        j_free(b);
        error_reply(fd, 404, "Session not found.");
        return;
    }
    const char *workdir = a->cfg.workdir && *a->cfg.workdir ? a->cfg.workdir : g_web.cwd;
    int trusted = j_get_bool(a->cfg.raw, "project_instructions", 0);
    char *expanded = session_expand_command(workdir, text, trusted);
    const char *final_text = expanded ? expanded : text;
    char *inline_skills = NULL;
    if (!expanded) {
        inline_skills = session_expand_inline_skills(workdir, final_text, trusted);
        if (inline_skills) final_text = inline_skills;
    }
    char *submit = NULL;
    if (j_len(a->items) == 0) {
        char *ctx = session_context_block(workdir, trusted);
        submit = xasprintf("%s%s", ctx, final_text);
        free(ctx);
    } else {
        submit = xstrdup(final_text);
    }
    free(expanded);
    free(inline_skills);
    char **images = NULL;
    int nimg = 0;
    Json *imgv = j_get(b, "images");
    if (imgv && imgv->type == J_ARR) {
        for (size_t i = 0; i < j_len(imgv) && nimg < 8; i++) {
            Json *v = j_arr_get(imgv, i);
            if (v && v->type == J_STR && v->u.str && *v->u.str) {
                images = xrealloc(images, (size_t)(nimg + 1) * sizeof(char *));
                images[nimg++] = xstrdup(v->u.str);
            }
        }
    }
    j_free(b);
    char *head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n"
                 "Cache-Control: no-cache\r\nConnection: close\r\n\r\n";
    write_all(fd, head, strlen(head));
    WebStream ws = {.fd = fd, .tool_seq = 0, .tool_id = NULL};
    a->cb.delta = web_cb_delta;
    a->cb.tool_start = web_cb_tool_start;
    a->cb.tool_end = web_cb_tool_end;
    a->cb.retry = web_cb_retry;
    a->cb.ud = &ws;
    char *status = NULL, *summary = NULL;
    agent_submit_with_images(a, submit, images, nimg, 1, &status, &summary);
    Json *done = j_obj();
    j_obj_set_str(done, "type", "done");
    j_obj_set_str(done, "status", status ? status : "error");
    j_obj_set_str(done, "summary", summary ? summary : "");
    sse_emit(&ws, done);
    j_free(done);
    free(status);
    free(summary);
    free(ws.tool_id);
    for (int i = 0; i < nimg; i++) free(images[i]);
    free(images);
    free(submit);
}

static void handle_session_get(int fd, const char *id) {
    Json *detail = web_session_detail(id);
    if (!detail) {
        error_reply(fd, 404, "Session not found.");
        return;
    }
    json_reply(fd, 200, detail);
    j_free(detail);
}

static void handle_session_delete(int fd, const char *id) {
    char *dir = web_session_dir(id);
    if (!dir) {
        error_reply(fd, 404, "Session not found.");
        return;
    }
    int rc = session_trash(dir);
    if (rc == 0) web_unload(id);
    free(dir);
    if (rc == -2) {
        error_reply(fd, 409, "Session is in use by another shellloom process.");
        return;
    }
    if (rc != 0) {
        error_reply(fd, 500, "Could not delete the session.");
        return;
    }
    Json *o = j_obj();
    j_obj_set_bool(o, "ok", 1);
    json_reply(fd, 200, o);
    j_free(o);
}

static void handle_undo(int fd, const char *id, const char *body, size_t blen) {
    Agent *a = web_agent(id, NULL);
    if (!a) {
        error_reply(fd, 404, "Session not found.");
        return;
    }
    int force = 0;
    if (body && blen) {
        Json *b = j_parse(body, blen, NULL);
        if (b && b->type == J_OBJ) force = j_get_bool(b, "force", 0);
        j_free(b);
    }
    char *summary = NULL;
    int rc = agent_undo_files(a, force, &summary);
    Json *o = j_obj();
    j_obj_set_bool(o, "ok", rc == 0);
    j_obj_set_num(o, "code", rc);
    j_obj_set_str(o, "summary", summary ? summary : "");
    free(summary);
    json_reply(fd, 200, o);
    j_free(o);
}

static void handle_profile(int fd, const char *id, const char *body, size_t blen) {
    Json *b = body && blen ? j_parse(body, blen, NULL) : NULL;
    if (!b || b->type != J_OBJ) {
        j_free(b);
        error_reply(fd, 400, "Request body must be a JSON object.");
        return;
    }
    const char *name = j_get_str(b, "name");
    const char *save = j_get_str(b, "save");
    const char *target = (save && *save) ? save : name;
    if (!target || !*target) {
        j_free(b);
        error_reply(fd, 400, "Profile name is required.");
        return;
    }
    if (!id || !*id) {
        /* 仅切换全局 active_profile（新会话使用） */
        Json *settings = settings_read();
        char *verr = NULL;
        if (config_profile_merge_settings(settings, name, &verr) != 0) {
            error_reply(fd, 400, verr ? verr : "Unknown profile.");
            free(verr);
            j_free(settings);
            j_free(b);
            return;
        }
        j_free(settings);
        int rc = config_set_active_profile(name);
        j_free(b);
        if (rc != 0) error_reply(fd, 500, "Could not write settings.");
        else {
            Json *o = j_obj();
            j_obj_set_bool(o, "ok", 1);
            json_reply(fd, 200, o);
            j_free(o);
        }
        return;
    }
    Agent *a = web_agent(id, NULL);
    if (!a) {
        j_free(b);
        error_reply(fd, 404, "Session not found.");
        return;
    }
    char *err = NULL;
    int rc = 0;
    if (save && *save) {
        rc = config_save_profile(&a->cfg, save, &err);
        if (rc == 0) {
            j_obj_set_str(a->cfg.raw, "profile", save);
            agent_save_config(a);
            config_set_active_profile(save);
        }
    } else {
        rc = config_apply_profile(&a->cfg, name, &err);
        if (rc == 0) {
            agent_reload_prompt(a);
            j_obj_set_str(a->cfg.raw, "profile", name);
            config_set_active_profile(name);
            char *note = xasprintf("[harness] the person switched to profile \"%s\" (provider %s, model %s).",
                                   name, a->cfg.provider ? a->cfg.provider : "",
                                   a->cfg.model ? a->cfg.model : "");
            agent_add_note(a, note);
            free(note);
            agent_save_config(a);
            agent_save_transcript(a, 1);
            agent_save_meta(a);
        }
    }
    j_free(b);
    if (rc != 0) {
        error_reply(fd, 400, err ? err : "Could not update profile.");
        free(err);
        return;
    }
    free(err);
    Json *detail = web_session_detail(id);
    if (detail) json_reply(fd, 200, detail);
    else error_reply(fd, 404, "Session not found.");
    j_free(detail);
}

static void handle_suggestion(int fd, const char *id) {
    char *dir = web_session_dir(id);
    if (!dir) {
        error_reply(fd, 404, "Session not found.");
        return;
    }
    Agent *a = web_agent(id, NULL);
    if (!a) {
        free(dir);
        error_reply(fd, 404, "Session not found.");
        return;
    }
    char *mp = path_join(dir, ".state/meta.json");
    Json *meta = config_read_json(mp);
    free(mp);
    double turn = meta ? j_get_num(meta, "turn", 0) : 0;
    j_free(meta);
    char *sp = path_join(dir, ".state/suggestion.json");
    Json *saved = config_read_json(sp);
    if (saved && saved->type == J_OBJ && j_get_num(saved, "turn", -1) == turn) {
        const char *text = j_get_str(saved, "text");
        Json *o = j_obj();
        j_obj_set_str(o, "suggestion", text ? text : "");
        j_obj_set_bool(o, "cached", 1);
        json_reply(fd, 200, o);
        j_free(o);
        j_free(saved);
        free(sp);
        free(dir);
        return;
    }
    j_free(saved);
    char *err = NULL;
    char *text = agent_suggest_next_question(a, &err);
    if (!text) {
        Json *o = j_obj();
        j_obj_set_str(o, "suggestion", "");
        j_obj_set_str(o, "error", err ? err : "suggestion failed");
        json_reply(fd, 200, o);
        j_free(o);
        free(err);
        free(sp);
        free(dir);
        return;
    }
    Json *rec = j_obj();
    j_obj_set_num(rec, "turn", turn);
    j_obj_set_str(rec, "text", text);
    config_write_json(sp, rec);
    j_free(rec);
    Json *o = j_obj();
    j_obj_set_str(o, "suggestion", text);
    j_obj_set_bool(o, "cached", 0);
    json_reply(fd, 200, o);
    j_free(o);
    free(text);
    free(sp);
    free(dir);
}

static void handle_model(int fd, const char *id, const char *body, size_t blen) {
    Json *b = body && blen ? j_parse(body, blen, NULL) : NULL;
    if (!b || b->type != J_OBJ) {
        j_free(b);
        error_reply(fd, 400, "Request body must be a JSON object.");
        return;
    }
    Agent *a = web_agent(id, NULL);
    if (!a) {
        j_free(b);
        error_reply(fd, 404, "Session not found.");
        return;
    }
    const char *model = j_get_str(b, "model");
    const char *effort = j_get_str(b, "effort");
    if (model && *model) {
        int same = a->cfg.model && strcmp(a->cfg.model, model) == 0;
        free(a->cfg.model);
        a->cfg.model = xstrdup(model);
        if (!same) config_apply_model_switch(&a->cfg, model);
        agent_save_config(a);
    }
    if (effort && *effort) {
        free(a->cfg.reasoning_effort);
        if (strcmp(effort, "persistent") == 0) a->cfg.reasoning_effort = xstrdup("persistent");
        else {
            char *fitted = config_fit_effort(&a->cfg, a->cfg.model, effort);
            a->cfg.reasoning_effort = fitted ? fitted : xstrdup(effort);
        }
        agent_save_config(a);
    }
    j_free(b);
    Json *detail = web_session_detail(id);
    if (detail) json_reply(fd, 200, detail);
    else error_reply(fd, 404, "Session not found.");
    j_free(detail);
}

static void handle_request(int fd, const char *method, const char *target, const char *body, size_t blen) {
    char raw_path[2048];
    const char *q = strchr(target, '?');
    size_t plen = q ? (size_t)(q - target) : strlen(target);
    if (plen >= sizeof(raw_path)) plen = sizeof(raw_path) - 1;
    memcpy(raw_path, target, plen);
    raw_path[plen] = '\0';
    const char *query = q ? q + 1 : NULL;
    char path[2048];
    url_decode_path(raw_path, path, sizeof(path));
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        if (strcmp(method, "GET") != 0) { error_reply(fd, 405, "Method not allowed."); return; }
        http_reply(fd, 200, "text/html; charset=utf-8", SL_WEB_HTML, sizeof(SL_WEB_HTML) - 1);
        return;
    }
    if (strcmp(path, "/api/state") == 0) {
        if (strcmp(method, "GET") != 0) { error_reply(fd, 405, "Method not allowed."); return; }
        handle_state(fd);
        return;
    }
    if (strcmp(path, "/api/profile") == 0) {
        if (strcmp(method, "POST") != 0) { error_reply(fd, 405, "Method not allowed."); return; }
        handle_profile(fd, NULL, body, blen);
        return;
    }
    if (strcmp(path, "/api/sessions") == 0) {
        if (strcmp(method, "GET") == 0) handle_sessions_list(fd, query);
        else if (strcmp(method, "POST") == 0) handle_session_create(fd, body, blen);
        else error_reply(fd, 405, "Method not allowed.");
        return;
    }
    if (strncmp(path, "/api/sessions/", 14) == 0) {
        const char *rest = path + 14;
        char id[129];
        size_t i = 0;
        while (rest[i] && rest[i] != '/' && i < sizeof(id) - 1) { id[i] = rest[i]; i++; }
        id[i] = '\0';
        const char *suffix = rest + i;
        if (!id_safe(id)) { error_reply(fd, 400, "Invalid session id."); return; }
        if (*suffix == '\0') {
            if (strcmp(method, "GET") == 0) handle_session_get(fd, id);
            else if (strcmp(method, "DELETE") == 0) handle_session_delete(fd, id);
            else error_reply(fd, 405, "Method not allowed.");
            return;
        }
        if (strcmp(suffix, "/prompt") == 0) {
            if (strcmp(method, "POST") != 0) { error_reply(fd, 405, "Method not allowed."); return; }
            handle_prompt(fd, id, body, blen);
            return;
        }
        if (strcmp(suffix, "/undo") == 0) {
            if (strcmp(method, "POST") != 0) { error_reply(fd, 405, "Method not allowed."); return; }
            handle_undo(fd, id, body, blen);
            return;
        }
        if (strcmp(suffix, "/profile") == 0) {
            if (strcmp(method, "POST") != 0) { error_reply(fd, 405, "Method not allowed."); return; }
            handle_profile(fd, id, body, blen);
            return;
        }
        if (strcmp(suffix, "/model") == 0) {
            if (strcmp(method, "POST") != 0) { error_reply(fd, 405, "Method not allowed."); return; }
            handle_model(fd, id, body, blen);
            return;
        }
        if (strcmp(suffix, "/suggestion") == 0) {
            if (strcmp(method, "POST") != 0) { error_reply(fd, 405, "Method not allowed."); return; }
            handle_suggestion(fd, id);
            return;
        }
    }
    error_reply(fd, 404, "Not found.");
}

static void open_browser_url(const char *url) {
    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            if (dn > 2) close(dn);
        }
        execlp("open", "open", url, (char *)NULL);
        execlp("xdg-open", "xdg-open", url, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
}

int web_run(int argc, char **argv) {
    int port = 0;
    int json_mode = 0, no_open = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (starts_with(a, "--port=")) port = atoi(a + 7);
        else if (strcmp(a, "--json") == 0) json_mode = 1;
        else if (strcmp(a, "--no-open") == 0) no_open = 1;
        else {
            fprintf(stderr, "web: unknown option %s\n", a);
            return 2;
        }
    }
    char cwdbuf[PATH_MAX];
    if (!getcwd(cwdbuf, sizeof(cwdbuf))) {
        fprintf(stderr, "shellloom web: cannot determine the current directory\n");
        return 1;
    }
    char resolved[PATH_MAX];
    g_web.cwd = xstrdup(realpath(cwdbuf, resolved) ? resolved : cwdbuf);
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        fprintf(stderr, "shellloom web: could not create socket\n");
        free(g_web.cwd);
        return 1;
    }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)(port < 0 ? 0 : port));
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "Could not listen on 127.0.0.1:%d (%s).\n", port, strerror(errno));
        close(srv);
        free(g_web.cwd);
        return 1;
    }
    if (listen(srv, 32) != 0) {
        fprintf(stderr, "Could not listen on 127.0.0.1:%d (%s).\n", port, strerror(errno));
        close(srv);
        free(g_web.cwd);
        return 1;
    }
    socklen_t alen = sizeof(addr);
    getsockname(srv, (struct sockaddr *)&addr, &alen);
    int bound_port = ntohs(addr.sin_port);
    char *url = xasprintf("http://127.0.0.1:%d/", bound_port);
    if (json_mode) {
        Json *o = j_obj();
        j_obj_set_str(o, "url", url);
        j_obj_set_str(o, "version", SL_VERSION);
        char *text = j_stringify_compact(o);
        printf("%s\n", text ? text : "{}");
        fflush(stdout);
        free(text);
        j_free(o);
    } else {
        printf("ShellLoom %s is at %s\n"
               "It answers this machine only. Ctrl-C stops it.\n", SL_VERSION, url);
        fflush(stdout);
        if (!no_open) open_browser_url(url);
    }
    while (!sl_cancel) {
        int conn = accept(srv, NULL, NULL);
        if (conn < 0) {
            if (errno == EINTR) continue;
            break;
        }
        char *method = NULL, *target = NULL, *body = NULL;
        size_t blen = 0;
        if (read_request(conn, &method, &target, &body, &blen)) {
            handle_request(conn, method, target, body, blen);
        } else {
            error_reply(conn, 400, "Bad request");
        }
        free(method);
        free(target);
        free(body);
        close(conn);
    }
    close(srv);
    for (int i = 0; i < g_web.nloaded; i++) {
        agent_free(g_web.loaded[i].a);
        free(g_web.loaded[i].id);
        free(g_web.loaded[i].dir);
    }
    free(g_web.loaded);
    free(g_web.cwd);
    free(url);
    return 0;
}
