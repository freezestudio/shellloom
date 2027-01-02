#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "mcp_oauth.h"
#include "config.h"
#include "http.h"
#include "sha256.h"
#include "util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

char *mcp_oauth_store_path(void) {
    char *home = sl_home();
    char *p = path_join(home, "mcp-oauth.json");
    free(home);
    return p;
}

static Json *oauth_store_load(void) {
    char *path = mcp_oauth_store_path();
    Json *j = config_read_json(path);
    free(path);
    if (!j || j->type != J_OBJ) {
        j_free(j);
        j = j_obj();
    }
    Json *servers = j_get(j, "servers");
    if (!servers || servers->type != J_OBJ) j_obj_set(j, "servers", j_obj());
    return j;
}

static int oauth_store_save(Json *j) {
    char *path = mcp_oauth_store_path();
    char *text = j_stringify(j, 1, NULL);
    StrBuf sb;
    sb_init(&sb);
    sb_add(&sb, text ? text : "{}");
    sb_addch(&sb, '\n');
    free(text);
    int rc = write_file_atomic(path, sb.data, sb.len, 0600);
    (void)chmod(path, 0600);
    sb_free(&sb);
    free(path);
    return rc;
}

int mcp_oauth_autologin_enabled(void) {
    const char *v = getenv("SHELLLOOM_MCP_AUTOLOGIN");
    return !(v && strcmp(v, "0") == 0);
}

static char *b64url_encode(const unsigned char *data, size_t len) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    StrBuf sb;
    sb_init(&sb);
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = (unsigned)data[i] << 16;
        size_t rem = len - i;
        if (rem > 1) v |= (unsigned)data[i + 1] << 8;
        if (rem > 2) v |= data[i + 2];
        sb_addch(&sb, tbl[(v >> 18) & 63]);
        sb_addch(&sb, tbl[(v >> 12) & 63]);
        if (rem > 1) sb_addch(&sb, tbl[(v >> 6) & 63]);
        if (rem > 2) sb_addch(&sb, tbl[v & 63]);
    }
    return sb_detach(&sb);
}

static char *url_encode(const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    StrBuf sb;
    sb_init(&sb);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') sb_addch(&sb, (char)*p);
        else {
            sb_addch(&sb, '%');
            sb_addch(&sb, hex[*p >> 4]);
            sb_addch(&sb, hex[*p & 15]);
        }
    }
    return sb_detach(&sb);
}

static char *url_decode_n(const char *s, size_t n) {
    StrBuf sb;
    sb_init(&sb);
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '+') sb_addch(&sb, ' ');
        else if (c == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            char h[3] = {s[i + 1], s[i + 2], 0};
            sb_addch(&sb, (char)strtol(h, NULL, 16));
            i += 2;
        } else sb_addch(&sb, c);
    }
    return sb_detach(&sb);
}

static char *query_param(const char *query, const char *name) {
    if (!query) return NULL;
    size_t nl = strlen(name);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        if (len > nl && strncmp(p, name, nl) == 0 && p[nl] == '=') return url_decode_n(p + nl + 1, len - nl - 1);
        if (!amp) break;
        p = amp + 1;
    }
    return NULL;
}

static char *origin_of_url(const char *url) {
    const char *sep = strstr(url ? url : "", "://");
    if (!sep) return xstrdup("");
    const char *host = sep + 3;
    const char *slash = strchr(host, '/');
    size_t n = slash ? (size_t)(slash - url) : strlen(url);
    char *out = xstrndup(url, n);
    return out;
}

static const char *header_lookup(const char *headers, const char *name) {
    if (!headers || !name) return NULL;
    size_t nl = strlen(name);
    const char *p = headers;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > nl && strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            return v;
        }
        if (!e) break;
        p = e + 1;
    }
    return NULL;
}

/* 从 WWW-Authenticate 里提取 resource_metadata="..." 或 resource_metadata=... */
static char *parse_resource_metadata(const char *hdr) {
    if (!hdr) return NULL;
    const char *p = strcasestr(hdr, "resource_metadata=");
    if (!p) return NULL;
    p += strlen("resource_metadata=");
    if (*p == '"') {
        p++;
        const char *e = strchr(p, '"');
        if (!e) return NULL;
        return xstrndup(p, (size_t)(e - p));
    }
    const char *e = p;
    while (*e && *e != ',' && *e != ' ' && *e != '\r' && *e != '\n') e++;
    if (e == p) return NULL;
    return xstrndup(p, (size_t)(e - p));
}

static Json *oauth_json_request(const char *method, const char *url, const char *const *headers,
                                const char *body, int *status_out, char **err_out) {
    if (err_out) *err_out = NULL;
    if (status_out) *status_out = 0;
    HttpResult hr;
    int rc;
    if (strcmp(method, "GET") == 0) rc = http_get(url, headers, "shellloom/" SL_VERSION, 60, &hr);
    else rc = http_post(url, headers, body ? body : "", body ? strlen(body) : 0, "shellloom/" SL_VERSION, 60, NULL, NULL, &hr);
    if (status_out) *status_out = hr.status;
    if (rc != 0) {
        if (err_out) *err_out = xasprintf("could not reach %s (%s)", url, hr.error[0] ? hr.error : "transport error");
        http_result_free(&hr);
        return NULL;
    }
    Json *j = hr.body ? j_parse(hr.body, hr.body_len, NULL) : NULL;
    if (!j && err_out) *err_out = xasprintf("HTTP %d: invalid JSON response", hr.status);
    http_result_free(&hr);
    return j;
}

static char *form_encode_pairs(const char *const *keys, const char *const *vals, int n) {
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < n; i++) {
        if (i) sb_addch(&sb, '&');
        char *ek = url_encode(keys[i]);
        char *ev = url_encode(vals[i] ? vals[i] : "");
        sb_addf(&sb, "%s=%s", ek, ev);
        free(ek); free(ev);
    }
    return sb_detach(&sb);
}

static void oauth_http_reply(int fd, int status, const char *body) {
    char html[1024];
    int hn = snprintf(html, sizeof(html), "<html><body><p>%s</p></body></html>\n", body);
    if (hn < 0) return;
    size_t html_len = (size_t)hn < sizeof(html) ? (size_t)hn : sizeof(html) - 1;
    char resp[1400];
    const char *reason = status == 200 ? "OK" : (status == 400 ? "Bad Request" : "Not Found");
    int n = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 %d %s\r\nContent-Type: text/html; charset=utf-8\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%.*s",
                     status, reason, html_len, (int)html_len, html);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(resp) ? (size_t)n : sizeof(resp) - 1;
        size_t off = 0;
        while (off < len) {
            ssize_t w = write(fd, resp + off, len - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
    }
}

static char *expand_env_str(const char *s) {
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

/* 保存令牌响应 */
static void store_tokens(Json *servers, const char *name, const Json *entry,
                         const char *access, const char *refresh, const Json *token_resp) {
    Json *e = j_obj();
    const char *fields[] = {"server_url", "client_id", "client_secret", "token_endpoint",
                            "authorization_endpoint", "registration_endpoint", "issuer", "resource", "scope", NULL};
    for (int i = 0; fields[i]; i++) {
        const char *v = j_get_str(entry, fields[i]);
        if (v && *v) j_obj_set_str(e, fields[i], v);
    }
    if (access) j_obj_set_str(e, "access_token", access);
    else if (j_get_str(entry, "access_token")) j_obj_set_str(e, "access_token", j_get_str(entry, "access_token"));
    if (refresh) j_obj_set_str(e, "refresh_token", refresh);
    else if (j_get_str(entry, "refresh_token")) j_obj_set_str(e, "refresh_token", j_get_str(entry, "refresh_token"));
    const char *tt = token_resp ? j_get_str(token_resp, "token_type") : NULL;
    if (!tt) tt = j_get_str(entry, "token_type");
    if (tt && *tt) j_obj_set_str(e, "token_type", tt);
    const char *sc = token_resp ? j_get_str(token_resp, "scope") : NULL;
    if (!sc) sc = j_get_str(entry, "scope");
    if (sc && *sc) j_obj_set_str(e, "scope", sc);
    double expires_at = token_resp ? j_get_num(token_resp, "expires_at", 0) : j_get_num(entry, "expires_at", 0);
    if (token_resp && expires_at <= 0) {
        double expires_in = j_get_num(token_resp, "expires_in", 0);
        if (expires_in > 0) expires_at = (double)time(NULL) + expires_in - 30.0;
    }
    if (expires_at > 0) j_obj_set_num(e, "expires_at", expires_at);
    else if (j_get(entry, "expires_at")) j_obj_set(e, "expires_at", j_dup(j_get(entry, "expires_at")));
    j_obj_set(servers, name, e);
}

static int mcp_oauth_do_login(const char *name, const char *url, const Json *spec,
                              int no_browser, double timeout_s, Json **entry_out, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!url || !*url) {
        if (err_out) *err_out = xstrdup("MCP OAuth needs an HTTP server URL");
        return -1;
    }
    const Json *oauth = spec && spec->type == J_OBJ ? j_get(spec, "oauth") : NULL;
    if (oauth && oauth->type != J_OBJ) oauth = NULL;
    int srv = -1;
    char *origin = NULL, *issuer = NULL, *resource = NULL, *as_origin = NULL;
    Json *as_meta = NULL;
    char *auth_endpoint = NULL, *token_endpoint = NULL, *reg_endpoint = NULL, *scope_copy = NULL;
    char *redirect_uri = NULL, *client_id = NULL, *client_secret = NULL;
    char *verifier = NULL, *state = NULL, *challenge = NULL, *code = NULL;
    StrBuf aurl;
    int aurl_init = 0;

    /* 1) 尝试无认证请求，找 401 的 WWW-Authenticate resource_metadata */
    char *metadata_url = NULL;
    {
        Json *probe = j_obj();
        j_obj_set_str(probe, "jsonrpc", "2.0");
        j_obj_set_num(probe, "id", 1);
        j_obj_set_str(probe, "method", "initialize");
        Json *params = j_obj();
        j_obj_set_str(params, "protocolVersion", "2025-06-18");
        j_obj_set(params, "capabilities", j_obj());
        Json *ci = j_obj();
        j_obj_set_str(ci, "name", "shellloom");
        j_obj_set_str(ci, "version", SL_VERSION);
        j_obj_set(params, "clientInfo", ci);
        j_obj_set(probe, "params", params);
        char *body = j_stringify_compact(probe);
        j_free(probe);
        const char *headers[] = {"Content-Type: application/json", "Accept: application/json, text/event-stream", NULL};
        HttpResult hr;
        http_post(url, headers, body, strlen(body), "shellloom/" SL_VERSION, 30, NULL, NULL, &hr);
        free(body);
        if (hr.status == 401) {
            const char *wa = header_lookup(hr.headers, "WWW-Authenticate");
            if (wa) {
                char *wa_copy = xstrndup(wa, strcspn(wa, "\n"));
                metadata_url = parse_resource_metadata(wa_copy);
                free(wa_copy);
            }
        }
        http_result_free(&hr);
    }
    origin = origin_of_url(url);
    if (!metadata_url) metadata_url = xasprintf("%s/.well-known/oauth-protected-resource", origin);
    Json *resource_meta = NULL;
    {
        const char *headers[] = {"Accept: application/json", NULL};
        resource_meta = oauth_json_request("GET", metadata_url, headers, NULL, NULL, NULL);
        if (!resource_meta) {
            /* 尝试路径感知形式：origin + /.well-known/oauth-protected-resource + path */
            const char *scheme_end = strstr(url, "://");
            const char *path = scheme_end ? strchr(scheme_end + 3, '/') : NULL;
            if (path) {
                char *alt = xasprintf("%s/.well-known/oauth-protected-resource%s", origin, path);
                free(metadata_url);
                metadata_url = alt;
                resource_meta = oauth_json_request("GET", metadata_url, headers, NULL, NULL, NULL);
            }
        }
    }
    if (resource_meta && resource_meta->type == J_OBJ) {
        const char *r = j_get_str(resource_meta, "resource");
        if (r && *r) resource = xstrdup(r);
        Json *as = j_get(resource_meta, "authorization_servers");
        if (as && as->type == J_ARR && j_len(as) > 0) {
            Json *first = j_arr_get(as, 0);
            if (first && first->type == J_STR && first->u.str && *first->u.str) issuer = xstrdup(first->u.str);
        }
    }
    j_free(resource_meta);
    free(metadata_url);
    if (!issuer) issuer = xstrdup(origin);
    if (!resource) resource = xstrdup(url);

    /* 2) 拉取授权服务器元数据 */
    as_meta = NULL;
    as_origin = origin_of_url(issuer);
    {
        const char *headers[] = {"Accept: application/json", NULL};
        char *cands[4];
        int nc = 0;
        char *iss_trim = xstrdup(issuer);
        size_t il = strlen(iss_trim);
        while (il > 0 && iss_trim[il - 1] == '/') iss_trim[--il] = '\0';
        if (*iss_trim) cands[nc++] = xasprintf("%s/.well-known/oauth-authorization-server", iss_trim);
        if (*iss_trim) cands[nc++] = xasprintf("%s/.well-known/openid-configuration", iss_trim);
        if (*as_origin) cands[nc++] = xasprintf("%s/.well-known/oauth-authorization-server", as_origin);
        if (*as_origin) cands[nc++] = xasprintf("%s/.well-known/openid-configuration", as_origin);
        free(iss_trim);
        for (int i = 0; i < nc && !as_meta; i++) {
            Json *j = oauth_json_request("GET", cands[i], headers, NULL, NULL, NULL);
            if (j && j->type == J_OBJ && j_get_str(j, "authorization_endpoint") && j_get_str(j, "token_endpoint"))
                as_meta = j;
            else j_free(j);
        }
        for (int i = 0; i < nc; i++) free(cands[i]);
    }
    if (!as_meta) {
        if (err_out) *err_out = xasprintf("Could not fetch OAuth metadata from %s", issuer);
        free(origin); free(issuer); free(resource); free(as_origin);
        return -1;
    }
    auth_endpoint = xstrdup(j_get_str(as_meta, "authorization_endpoint") ? j_get_str(as_meta, "authorization_endpoint") : "");
    token_endpoint = xstrdup(j_get_str(as_meta, "token_endpoint") ? j_get_str(as_meta, "token_endpoint") : "");
    reg_endpoint = j_get_str(as_meta, "registration_endpoint") ?
                       xstrdup(j_get_str(as_meta, "registration_endpoint")) : NULL;
    const char *scope = oauth ? j_get_str(oauth, "scope") : NULL;
    scope_copy = scope && *scope ? xstrdup(scope) : NULL;
    if (!scope_copy) {
        Json *ss = j_get(as_meta, "scopes_supported");
        if (ss && ss->type == J_ARR && j_len(ss) > 0) {
            StrBuf sb;
            sb_init(&sb);
            for (size_t i = 0; i < j_len(ss); i++) {
                Json *it = j_arr_get(ss, i);
                if (it && it->type == J_STR && it->u.str) {
                    if (sb.len) sb_addch(&sb, ' ');
                    sb_add(&sb, it->u.str);
                }
            }
            scope_copy = sb_detach(&sb);
        }
    }

    /* 3) 先绑定 loopback 回调端口，用于注册 redirect_uri */
    srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        if (err_out) *err_out = xstrdup("Could not create OAuth callback listener.");
        goto fail_after_meta;
    }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        if (err_out) *err_out = xstrdup("Could not bind the OAuth callback listener.");
        goto fail_after_meta;
    }
    socklen_t alen = sizeof(addr);
    getsockname(srv, (struct sockaddr *)&addr, &alen);
    redirect_uri = xasprintf("http://127.0.0.1:%d/callback", ntohs(addr.sin_port));

    client_id = oauth && j_get_str(oauth, "client_id") ? expand_env_str(j_get_str(oauth, "client_id")) : NULL;
    client_secret = oauth && j_get_str(oauth, "client_secret") ? expand_env_str(j_get_str(oauth, "client_secret")) : NULL;
    if (!client_id || !*client_id) {
        if (!reg_endpoint) {
            if (err_out) *err_out = xstrdup("OAuth server has no registration_endpoint; set oauth.client_id in the server config.");
            goto fail_after_meta;
        }
        Json *reg = j_obj();
        j_obj_set_str(reg, "client_name", "ShellLoom");
        Json *uris = j_arr();
        j_arr_push(uris, j_str(redirect_uri));
        j_obj_set(reg, "redirect_uris", uris);
        Json *gt = j_arr();
        j_arr_push(gt, j_str("authorization_code"));
        j_arr_push(gt, j_str("refresh_token"));
        j_obj_set(reg, "grant_types", gt);
        Json *rt = j_arr();
        j_arr_push(rt, j_str("code"));
        j_obj_set(reg, "response_types", rt);
        j_obj_set_str(reg, "token_endpoint_auth_method", "none");
        char *body = j_stringify_compact(reg);
        j_free(reg);
        const char *headers[] = {"Content-Type: application/json", "Accept: application/json", NULL};
        int st = 0;
        char *e = NULL;
        Json *resp = oauth_json_request("POST", reg_endpoint, headers, body, &st, &e);
        free(body);
        if (!resp) {
            if (err_out) *err_out = xasprintf("OAuth client registration failed (HTTP %d: %s)", st, e ? e : "error");
            free(e);
            goto fail_after_meta;
        }
        const char *cid = j_get_str(resp, "client_id");
        const char *csec = j_get_str(resp, "client_secret");
        if (cid && *cid) { free(client_id); client_id = xstrdup(cid); }
        if (csec && *csec) { free(client_secret); client_secret = xstrdup(csec); }
        j_free(resp);
        if (!client_id || !*client_id) {
            if (err_out) *err_out = xstrdup("OAuth client registration did not return a client_id.");
            goto fail_after_meta;
        }
    }

    /* 4) PKCE + state，构造授权 URL */
    unsigned char rnd[32], st_b[24];
    random_bytes(rnd, sizeof(rnd));
    random_bytes(st_b, sizeof(st_b));
    verifier = b64url_encode(rnd, sizeof(rnd));
    state = b64url_encode(st_b, sizeof(st_b));
    unsigned char digest[32];
    sha256_raw(verifier, strlen(verifier), digest);
    challenge = b64url_encode(digest, sizeof(digest));
    char *e_redirect = url_encode(redirect_uri);
    char *e_client = url_encode(client_id);
    char *e_state = url_encode(state);
    char *e_challenge = url_encode(challenge);
    char *e_scope = scope_copy && *scope_copy ? url_encode(scope_copy) : NULL;
    char *e_resource = resource && *resource ? url_encode(resource) : NULL;
    sb_init(&aurl);
    aurl_init = 1;
    sb_addf(&aurl, "%s%cresponse_type=code&client_id=%s&redirect_uri=%s&state=%s"
                   "&code_challenge=%s&code_challenge_method=S256",
            auth_endpoint, strchr(auth_endpoint, '?') ? '&' : '?', e_client, e_redirect, e_state,
            e_challenge);
    if (e_scope) sb_addf(&aurl, "&scope=%s", e_scope);
    if (e_resource) sb_addf(&aurl, "&resource=%s", e_resource);
    fprintf(stderr, "Open this URL to sign in to MCP server %s:\n%s\n", name, aurl.data);
    fflush(stderr);
    if (!no_browser) {
        pid_t bpid = fork();
        if (bpid == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); if (dn > 2) close(dn); }
            execlp("open", "open", aurl.data, (char *)NULL);
            execlp("xdg-open", "xdg-open", aurl.data, (char *)NULL);
            _exit(127);
        }
    }
    free(e_redirect); free(e_client); free(e_state); free(e_challenge); free(e_scope); free(e_resource);

    /* 5) 等待 loopback 回调 */
    char *cb_err = NULL;
    double deadline = mono_now() + (timeout_s > 0 ? timeout_s : 300.0);
    int done = 0;
    while (!done && mono_now() < deadline) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv, &rfds);
        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        int sel = select(srv + 1, &rfds, NULL, NULL, &tv);
        if (sel <= 0) continue;
        int conn = accept(srv, NULL, NULL);
        if (conn < 0) continue;
        char req[8192];
        ssize_t rn = recv(conn, req, sizeof(req) - 1, 0);
        if (rn <= 0) { close(conn); continue; }
        req[rn] = '\0';
        char method[16] = "", target[2048] = "";
        sscanf(req, "%15s %2047s", method, target);
        const char *q = strchr(target, '?');
        char *path = q ? xstrndup(target, (size_t)(q - target)) : xstrdup(target);
        if (strcmp(path, "/callback") != 0) {
            free(path);
            oauth_http_reply(conn, 404, "Not found.");
            close(conn);
            continue;
        }
        free(path);
        const char *qs = q ? q + 1 : "";
        char *st = query_param(qs, "state");
        if (!st || strcmp(st, state) != 0) {
            free(st);
            oauth_http_reply(conn, 400, "State mismatch; this sign-in link is not valid for the pending sign-in.");
            close(conn);
            continue;
        }
        free(st);
        char *er = query_param(qs, "error");
        if (er && *er) {
            cb_err = er;
            oauth_http_reply(conn, 400, "Authorization was not completed.");
        } else {
            code = query_param(qs, "code");
            if (!code || !*code) cb_err = xstrdup("missing_code");
            oauth_http_reply(conn, 200, "Signed in. You can close this window.");
        }
        done = 1;
        close(conn);
    }
    close(srv);
    srv = -1;
    if (!done) {
        if (err_out) *err_out = xstrdup("Timed out waiting for the OAuth callback.");
        goto fail_after_meta;
    }
    if (cb_err) {
        if (err_out) *err_out = xasprintf("OAuth sign-in failed (%s).", cb_err);
        free(cb_err);
        goto fail_after_meta;
    }

    /* 6) 交换 token */
    const char *keys[8];
    const char *vals[8];
    int nk = 0;
    keys[nk] = "grant_type"; vals[nk++] = "authorization_code";
    const char *client_secret_s = client_secret && *client_secret ? client_secret : NULL;
    const char *redirect_post = redirect_uri;
    keys[nk] = "code"; vals[nk++] = code;
    /* 若 OAuth 规范要求 Basic，这里使用 post 方式兼容大多数服务器 */
    keys[nk] = "client_id"; vals[nk++] = client_id;
    if (client_secret_s) { keys[nk] = "client_secret"; vals[nk++] = client_secret_s; }
    keys[nk] = "redirect_uri"; vals[nk++] = redirect_post;
    keys[nk] = "code_verifier"; vals[nk++] = verifier;
    char *body = form_encode_pairs(keys, vals, nk);
    const char *headers[] = {"Content-Type: application/x-www-form-urlencoded", "Accept: application/json", NULL};
    int status = 0;
    char *e2 = NULL;
    Json *token = oauth_json_request("POST", token_endpoint, headers, body, &status, &e2);
    free(body);
    if (!token) {
        if (err_out) *err_out = xasprintf("OAuth token exchange failed (HTTP %d: %s)", status, e2 ? e2 : "error");
        free(e2);
        goto fail_after_meta;
    }
    const char *access = j_get_str(token, "access_token");
    if (!access || !*access) {
        if (err_out) *err_out = xstrdup("OAuth token response did not contain an access_token.");
        j_free(token);
        goto fail_after_meta;
    }
    const char *refresh = j_get_str(token, "refresh_token");
    Json *entry = j_obj();
    j_obj_set_str(entry, "server_url", url);
    j_obj_set_str(entry, "client_id", client_id);
    if (client_secret && *client_secret) j_obj_set_str(entry, "client_secret", client_secret);
    j_obj_set_str(entry, "token_endpoint", token_endpoint);
    j_obj_set_str(entry, "authorization_endpoint", auth_endpoint);
    if (reg_endpoint) j_obj_set_str(entry, "registration_endpoint", reg_endpoint);
    j_obj_set_str(entry, "issuer", issuer);
    j_obj_set_str(entry, "resource", resource);
    if (scope_copy) j_obj_set_str(entry, "scope", scope_copy);
    Json *store = oauth_store_load();
    Json *servers = j_get(store, "servers");
    store_tokens(servers, name, entry, access, refresh, token);
    oauth_store_save(store);
    if (entry_out) {
        Json *se = j_get(servers, name);
        *entry_out = se ? j_dup(se) : NULL;
    }
    j_free(entry);
    j_free(store);
    j_free(token);
    free(code); free(verifier); free(state); free(challenge);
    free(client_id); free(client_secret); free(redirect_uri);
    free(auth_endpoint); free(token_endpoint); free(reg_endpoint);
    free(scope_copy); free(issuer); free(resource); free(origin); free(as_origin);
    j_free(as_meta);
    sb_free(&aurl);
    return 0;

fail_after_meta:
    if (srv >= 0) close(srv);
    free(code); free(verifier); free(state); free(challenge);
    free(client_id); free(client_secret); free(redirect_uri);
    free(auth_endpoint); free(token_endpoint); free(reg_endpoint);
    free(scope_copy); free(issuer); free(resource); free(origin); free(as_origin);
    j_free(as_meta);
    if (aurl_init) sb_free(&aurl);
    return -1;
}

int mcp_oauth_login(const char *server_name, const char *url, const Json *spec,
                    int no_browser, double timeout_s, char **err_out) {
    return mcp_oauth_do_login(server_name, url, spec, no_browser, timeout_s, NULL, err_out);
}

int mcp_oauth_logout(const char *server_name) {
    Json *store = oauth_store_load();
    Json *servers = j_get(store, "servers");
    int had = j_get(servers, server_name) != NULL;
    if (had) j_obj_del(servers, server_name);
    if (had) oauth_store_save(store);
    j_free(store);
    return had;
}

static char *oauth_refresh(const char *server_name, const char *url, Json **entry_out, char **err_out) {
    Json *store = oauth_store_load();
    Json *servers = j_get(store, "servers");
    Json *entry = j_get(servers, server_name);
    if (!entry || entry->type != J_OBJ) {
        j_free(store);
        if (err_out) *err_out = xstrdup("No saved OAuth token for this MCP server; run `shellloom mcp login NAME`.");
        return NULL;
    }
    const char *stored_url = j_get_str(entry, "server_url");
    if (url && stored_url && *stored_url && strcmp(url, stored_url) != 0) {
        j_free(store);
        if (err_out) *err_out = xstrdup("Saved OAuth token belongs to a different server URL; run `shellloom mcp login NAME` again.");
        return NULL;
    }
    const char *refresh = j_get_str(entry, "refresh_token");
    const char *token_endpoint = j_get_str(entry, "token_endpoint");
    const char *client_id = j_get_str(entry, "client_id");
    const char *client_secret = j_get_str(entry, "client_secret");
    if (!refresh || !*refresh || !token_endpoint || !*token_endpoint || !client_id) {
        j_free(store);
        if (err_out) *err_out = xstrdup("OAuth token is missing or expired and cannot be refreshed; run `shellloom mcp login NAME`.");
        return NULL;
    }
    const char *keys[6];
    const char *vals[6];
    int nk = 0;
    keys[nk] = "grant_type"; vals[nk++] = "refresh_token";
    keys[nk] = "refresh_token"; vals[nk++] = refresh;
    keys[nk] = "client_id"; vals[nk++] = client_id;
    if (client_secret && *client_secret) { keys[nk] = "client_secret"; vals[nk++] = client_secret; }
    char *body = form_encode_pairs(keys, vals, nk);
    const char *headers[] = {"Content-Type: application/x-www-form-urlencoded", "Accept: application/json", NULL};
    int status = 0;
    char *e = NULL;
    Json *token = oauth_json_request("POST", token_endpoint, headers, body, &status, &e);
    free(body);
    if (!token) {
        if (err_out) *err_out = xasprintf("OAuth token refresh failed (HTTP %d: %s)", status, e ? e : "error");
        free(e); j_free(store);
        return NULL;
    }
    const char *access = j_get_str(token, "access_token");
    if (!access || !*access) {
        j_free(token); j_free(store);
        if (err_out) *err_out = xstrdup("OAuth refresh response did not contain access_token.");
        return NULL;
    }
    store_tokens(servers, server_name, entry, access, j_get_str(token, "refresh_token"), token);
    oauth_store_save(store);
    Json *se = j_get(servers, server_name);
    char *out = xstrdup(j_get_str(se, "access_token"));
    if (entry_out) *entry_out = j_dup(se);
    j_free(token);
    j_free(store);
    return out;
}

char *mcp_oauth_token(const char *server_name, const char *url, int force_refresh, char **err_out) {
    if (err_out) *err_out = NULL;
    Json *store = oauth_store_load();
    Json *servers = j_get(store, "servers");
    Json *entry = j_get(servers, server_name);
    if (!entry || entry->type != J_OBJ) {
        j_free(store);
        if (err_out) *err_out = xstrdup("No saved OAuth token for this MCP server.");
        return NULL;
    }
    const char *stored_url = j_get_str(entry, "server_url");
    if (url && stored_url && *stored_url && strcmp(url, stored_url) != 0) {
        j_free(store);
        if (err_out) *err_out = xstrdup("Saved OAuth token belongs to a different server URL.");
        return NULL;
    }
    const char *tok = j_get_str(entry, "access_token");
    double exp = j_get_num(entry, "expires_at", 0);
    int expired = exp > 0 && (double)time(NULL) >= exp;
    if (!force_refresh && tok && *tok && !expired) {
        char *out = xstrdup(tok);
        j_free(store);
        return out;
    }
    j_free(store);
    if (force_refresh || expired) return oauth_refresh(server_name, url, NULL, err_out);
    if (err_out) *err_out = xstrdup("Saved OAuth token has no access_token.");
    return NULL;
}
