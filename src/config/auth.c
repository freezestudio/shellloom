#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "auth.h"
#include "config.h"
#include "http.h"
#include "sha256.h"
#include "util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

char *auth_store_path(void) {
    char *home = sl_home();
    char *p = path_join(home, "auth.json");
    free(home);
    return p;
}

static Json *auth_load(void) {
    char *path = auth_store_path();
    Json *j = config_read_json(path);
    free(path);
    if (!j || j->type != J_OBJ) {
        j_free(j);
        j = j_obj();
    }
    if (!j_get(j, "accounts") || j_get(j, "accounts")->type != J_OBJ) j_obj_set(j, "accounts", j_obj());
    if (!j_get(j, "api_keys") || j_get(j, "api_keys")->type != J_OBJ) j_obj_set(j, "api_keys", j_obj());
    return j;
}

static int auth_save(Json *j) {
    char *path = auth_store_path();
    char *text = j_stringify(j, 1, NULL);
    StrBuf sb;
    sb_init(&sb);
    sb_add(&sb, text);
    sb_addch(&sb, '\n');
    free(text);
    int rc = write_file_atomic(path, sb.data, sb.len, 0600);
    (void)chmod(path, 0600);
    sb_free(&sb);
    free(path);
    return rc;
}

char *auth_api_key(const char *env_name) {
    if (!env_name || !*env_name) return NULL;
    const char *v = getenv(env_name);
    char *raw = NULL;
    if (v && *v) {
        raw = xstrdup(v);
    } else {
        Json *j = auth_load();
        const char *saved = j_get_str(j_get(j, "api_keys"), env_name);
        if (saved && *saved) raw = xstrdup(saved);
        j_free(j);
    }
    if (!raw) return NULL;
    char *trimmed = trim_dup(raw);
    free(raw);
    if (!*trimmed) {
        free(trimmed);
        return NULL;
    }
    for (const unsigned char *p = (const unsigned char *)trimmed; *p; p++) {
        if (*p < 0x20 || *p > 0x7e) {
            free(trimmed);
            return NULL;
        }
    }
    return trimmed;
}

int auth_set_api_key(const char *env_name, const char *key) {
    Json *j = auth_load();
    Json *keys = j_get(j, "api_keys");
    j_obj_set_str(keys, env_name, key);
    int rc = auth_save(j);
    j_free(j);
    return rc;
}

int auth_remove_api_key(const char *env_name, int *removed) {
    Json *j = auth_load();
    Json *keys = j_get(j, "api_keys");
    int had = j_get(keys, env_name) != NULL;
    if (had) j_obj_del(keys, env_name);
    int rc = 0;
    if (had) rc = auth_save(j);
    if (removed) *removed = had;
    j_free(j);
    return rc;
}

Json *auth_saved_key_names(void) {
    Json *j = auth_load();
    Json *keys = j_get(j, "api_keys");
    Json *out = j_arr();
    for (size_t i = 0; i < j_len(keys); i++) {
        const char *name = keys->u.obj.mem[i].key;
        Json *v = keys->u.obj.mem[i].val;
        if (v && v->type == J_STR && v->u.str[0]) j_arr_push(out, j_str(name));
    }
    j_free(j);
    return out;
}

char *read_secret_line(const char *prompt) {
    FILE *tty = fopen("/dev/tty", "r+");
    FILE *in = tty ? tty : stdin;
    FILE *outf = tty ? tty : stderr;
    fputs(prompt, outf);
    fflush(outf);
    struct termios oldt, newt;
    int changed = 0;
    if (tcgetattr(fileno(in), &oldt) == 0) {
        newt = oldt;
        newt.c_lflag &= (tcflag_t)~ECHO;
        if (tcsetattr(fileno(in), TCSANOW, &newt) == 0) changed = 1;
    }
    StrBuf sb;
    sb_init(&sb);
    int c;
    while ((c = fgetc(in)) != EOF) {
        if (c == '\n' || c == '\r') break;
        if ((c == 127 || c == 8) && sb.len > 0) {
            sb.len--;
            sb.data[sb.len] = '\0';
            continue;
        }
        sb_addch(&sb, (char)c);
    }
    if (changed) tcsetattr(fileno(in), TCSANOW, &oldt);
    fputs("\n", outf);
    fflush(outf);
    if (tty) fclose(tty);
    if (sb.len == 0) {
        sb_free(&sb);
        return NULL;
    }
    return sb_detach(&sb);
}

/* ------------------------------------------------------------------ OAuth 辅助 */

static const char *chatgpt_auth_base(void) {
    const char *b = getenv("SHELLLOOM_AUTH_BASE");
    static char buf[512];
    if (!b || !*b) b = "https://auth.openai.com";
    snprintf(buf, sizeof(buf), "%s", b);
    size_t n = strlen(buf);
    while (n > 0 && buf[n - 1] == '/') buf[--n] = '\0';
    return buf;
}

static char *b64url_encode(const unsigned char *data, size_t len) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    StrBuf sb;
    sb_init(&sb);
    size_t i = 0;
    while (i < len) {
        unsigned int v = (unsigned int)data[i] << 16;
        int rem = (int)(len - i);
        if (i + 1 < len) v |= (unsigned int)data[i + 1] << 8;
        if (i + 2 < len) v |= data[i + 2];
        sb_addch(&sb, tbl[(v >> 18) & 63]);
        sb_addch(&sb, tbl[(v >> 12) & 63]);
        if (rem > 1) sb_addch(&sb, tbl[(v >> 6) & 63]);
        if (rem > 2) sb_addch(&sb, tbl[v & 63]);
        i += 3;
    }
    return sb_detach(&sb);
}

static unsigned char *b64url_decode(const char *s, size_t *out_len) {
    if (!s) return NULL;
    size_t n = strlen(s);
    unsigned char *out = xmalloc(n / 4 * 3 + 4);
    size_t o = 0;
    int val = 0, bits = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '-' || c == '+') v = 62;
        else if (c == '_' || c == '/') v = 63;
        else { free(out); return NULL; }
        val = (val << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (unsigned char)((val >> bits) & 0xFF);
        }
    }
    *out_len = o;
    return out;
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

static char *url_decode_dup(const char *s, size_t n) {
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
        if (len > nl && strncmp(p, name, nl) == 0 && p[nl] == '=') {
            return url_decode_dup(p + nl + 1, len - nl - 1);
        }
        if (!amp) break;
        p = amp + 1;
    }
    return NULL;
}

static Json *oauth_post_form(const char *url, const char *const *keys, const char *const *vals, int n,
                             int *status_out, char **body_out, char **err_out) {
    if (err_out) *err_out = NULL;
    if (status_out) *status_out = 0;
    if (body_out) *body_out = NULL;
    StrBuf body;
    sb_init(&body);
    for (int i = 0; i < n; i++) {
        if (i) sb_addch(&body, '&');
        char *ek = url_encode(keys[i]);
        char *ev = url_encode(vals[i] ? vals[i] : "");
        sb_addf(&body, "%s=%s", ek, ev);
        free(ek); free(ev);
    }
    const char *headers[] = {"Content-Type: application/x-www-form-urlencoded", "Accept: application/json", NULL};
    HttpResult hr;
    int rc = http_post(url, headers, body.data ? body.data : "", body.len, "shellloom/" SL_VERSION, 60, NULL, NULL, &hr);
    sb_free(&body);
    if (status_out) *status_out = hr.status;
    if (body_out) *body_out = hr.body ? xstrdup(hr.body) : xstrdup("");
    if (rc != 0) {
        if (err_out) *err_out = xasprintf("could not reach %s (%s)", url, hr.error[0] ? hr.error : "transport error");
        http_result_free(&hr);
        return NULL;
    }
    if (hr.status < 200 || hr.status >= 300) {
        if (err_out) *err_out = xasprintf("HTTP %d", hr.status);
        http_result_free(&hr);
        return NULL;
    }
    Json *parsed = hr.body ? j_parse(hr.body, hr.body_len, NULL) : NULL;
    http_result_free(&hr);
    if (!parsed || parsed->type != J_OBJ) {
        j_free(parsed);
        if (err_out) *err_out = xstrdup("the token endpoint returned an invalid response");
        return NULL;
    }
    return parsed;
}

static char *oauth_error_code(const char *body) {
    if (!body) return NULL;
    Json *j = j_parse(body, strlen(body), NULL);
    if (!j || j->type != J_OBJ) { j_free(j); return NULL; }
    Json *e = j_get(j, "error");
    const char *s = NULL;
    if (e && e->type == J_OBJ) s = j_get_str(e, "code");
    if (!s && e && e->type == J_OBJ) s = j_get_str(e, "type");
    if (!s && e && e->type == J_STR) s = e->u.str;
    if (!s) s = j_get_str(j, "code");
    char *out = s ? xstrdup(s) : NULL;
    j_free(j);
    return out;
}

static int oauth_terminal_error(const char *code) {
    if (!code) return 0;
    static const char *codes[] = {"invalid_grant", "invalid_refresh_token", "token_expired",
                                  "refresh_token_expired", "refresh_token_invalidated", "refresh_token_reused", NULL};
    for (int i = 0; codes[i]; i++) if (strcmp(code, codes[i]) == 0) return 1;
    return 0;
}

static void oauth_clear_tokens(Json *acct) {
    if (!acct || acct->type != J_OBJ) return;
    j_obj_del(acct, "access_token");
    j_obj_del(acct, "refresh_token");
    j_obj_del(acct, "id_token");
    j_obj_del(acct, "expires_at");
}

static void oauth_apply_tokens(Json *acct, const Json *token, int plan_scopes) {
    const char *access = j_get_str(token, "access_token");
    const char *refresh = j_get_str(token, "refresh_token");
    double expires_in = j_get_num(token, "expires_in", 0);
    if (expires_in <= 0) {
        const char *es = j_get_str(token, "expires_in");
        if (es) expires_in = atof(es);
    }
    if (access) j_obj_set_str(acct, "access_token", access);
    if (refresh) j_obj_set_str(acct, "refresh_token", refresh);
    const char *tt = j_get_str(token, "token_type");
    j_obj_set_str(acct, "token_type", (tt && *tt) ? tt : "Bearer");
    if (expires_in > 0) j_obj_set_num(acct, "expires_at", now_ts() + expires_in);
    const char *idtok = j_get_str(token, "id_token");
    if (idtok) j_obj_set_str(acct, "id_token", idtok);
    j_obj_set_bool(acct, "plan_usage", plan_scopes);
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm);
    j_obj_set_str(acct, "saved_at", ts);
}

static Json *chatgpt_active_account(Json *store, const char **active_out) {
    Json *accounts = j_get(store, "accounts");
    if (!accounts || accounts->type != J_OBJ) return NULL;
    const char *active = j_get_str(store, "active");
    if (active_out) *active_out = active;
    if (!active || !*active) return NULL;
    Json *acct = j_get(accounts, active);
    return acct && acct->type == J_OBJ ? acct : NULL;
}

int auth_has_chatgpt(void) {
    Json *store = auth_load();
    Json *acct = chatgpt_active_account(store, NULL);
    const char *rt = acct ? j_get_str(acct, "refresh_token") : NULL;
    int ok = rt && *rt;
    j_free(store);
    return ok;
}

char *auth_chatgpt_email(void) {
    Json *store = auth_load();
    Json *acct = chatgpt_active_account(store, NULL);
    const char *email = acct ? j_get_str(acct, "email") : NULL;
    char *out = email && *email ? xstrdup(email) : NULL;
    j_free(store);
    return out;
}

static char *jwt_payload_claims(const char *id_token) {
    if (!id_token) return NULL;
    const char *p1 = strchr(id_token, '.');
    if (!p1) return NULL;
    const char *p2 = strchr(p1 + 1, '.');
    if (!p2) return NULL;
    char *part = xstrndup(p1 + 1, (size_t)(p2 - p1 - 1));
    size_t len = 0;
    unsigned char *raw = b64url_decode(part, &len);
    free(part);
    if (!raw) return NULL;
    char *text = xmalloc(len + 1);
    memcpy(text, raw, len);
    text[len] = '\0';
    free(raw);
    return text;
}

char *auth_chatgpt_access_token(int force_refresh, char **err_out) {
    if (err_out) *err_out = NULL;
    Json *store = auth_load();
    Json *acct = chatgpt_active_account(store, NULL);
    const char *rt = acct ? j_get_str(acct, "refresh_token") : NULL;
    if (!acct || !rt || !*rt) {
        if (err_out) *err_out = xstrdup("Not signed in with ChatGPT. Run `shellloom login chatgpt`.");
        j_free(store);
        return NULL;
    }
    const char *at = j_get_str(acct, "access_token");
    double exp = j_get_num(acct, "expires_at", 0);
    if (!force_refresh && at && *at && exp - 300 > now_ts()) {
        char *out = xstrdup(at);
        j_free(store);
        return out;
    }
    const char *cid = j_get_str(acct, "client_id");
    const char *keys[] = {"grant_type", "client_id", "refresh_token", "resource"};
    const char *vals[] = {"refresh_token", cid ? cid : "", rt, "https://api.openai.com/v1"};
    const char *env_base = getenv("SHELLLOOM_AUTH_BASE");
    const char *base = (env_base && *env_base) ? env_base : j_get_str(acct, "issuer");
    if (!base || !*base) base = chatgpt_auth_base();
    size_t blen = strlen(base);
    char *base_trim = xstrndup(base, blen);
    while (blen > 0 && base_trim[blen - 1] == '/') base_trim[--blen] = '\0';
    char *url = xasprintf("%s/api/accounts/oauth/token", base_trim);
    free(base_trim);
    int status = 0;
    char *body = NULL;
    char *perr = NULL;
    Json *token = oauth_post_form(url, keys, vals, 4, &status, &body, &perr);
    free(url);
    if (!token) {
        char *code = oauth_error_code(body);
        if (oauth_terminal_error(code)) {
            oauth_clear_tokens(acct);
            auth_save(store);
            if (err_out) *err_out = xasprintf("The ChatGPT sign-in is no longer valid (%s); run `shellloom login chatgpt`.",
                                              code ? code : "expired");
        } else {
            if (err_out) *err_out = xasprintf("ChatGPT token refresh failed (%s%s%s)", perr ? perr : "error",
                                              code ? ", " : "", code ? code : "");
        }
        free(code); free(body); free(perr);
        j_free(store);
        return NULL;
    }
    if (!j_get_str(token, "access_token") || !j_get_str(token, "refresh_token")) {
        if (err_out) *err_out = xstrdup("ChatGPT token refresh response was incomplete.");
        j_free(token); free(body); j_free(store);
        return NULL;
    }
    oauth_apply_tokens(acct, token, 1);
    auth_save(store);
    char *out = xstrdup(j_get_str(acct, "access_token"));
    j_free(token);
    free(body);
    j_free(store);
    return out;
}

static void oauth_send_callback(int fd, int code, const char *text) {
    char body[1024];
    snprintf(body, sizeof(body),
             "<!doctype html><meta charset=utf-8><title>ShellLoom</title>"
             "<body style='font-family:system-ui;padding:3em'><p>%s</p></body>", text);
    char head[256];
    snprintf(head, sizeof(head),
             "HTTP/1.1 %d %s\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
             code, code == 200 ? "OK" : "Bad Request", strlen(body));
    size_t hlen = strlen(head), blen = strlen(body), off = 0;
    while (off < hlen) { ssize_t n = send(fd, head + off, hlen - off, 0); if (n <= 0) break; off += (size_t)n; }
    off = 0;
    while (off < blen) { ssize_t n = send(fd, body + off, blen - off, 0); if (n <= 0) break; off += (size_t)n; }
}

int auth_chatgpt_login(int port, int open_browser, int new_account, char **err_out) {
    if (err_out) *err_out = NULL;
    Json *store = auth_load();
    char *host_id = NULL;
    const char *ex_host = j_get_str(store, "host_id");
    if (ex_host && *ex_host) host_id = xstrdup(ex_host);
    else {
        char rnd[33];
        random_hex(rnd, 16);
        host_id = xstrdup(rnd);
        j_obj_set_str(store, "host_id", host_id);
    }
    const char *active = NULL;
    Json *existing = chatgpt_active_account(store, &active);
    int reauth = !new_account && existing && j_get_str(existing, "client_id") &&
                 *j_get_str(existing, "client_id");
    const char *client_id = reauth ? j_get_str(existing, "client_id") : "dynamic_agent_client";

    unsigned char rnd[32];
    random_bytes(rnd, sizeof(rnd));
    char *verifier = b64url_encode(rnd, sizeof(rnd));
    unsigned char state_b[24], nonce_b[24];
    random_bytes(state_b, sizeof(state_b));
    random_bytes(nonce_b, sizeof(nonce_b));
    char *state = b64url_encode(state_b, sizeof(state_b));
    char *nonce = b64url_encode(nonce_b, sizeof(nonce_b));
    unsigned char digest[32];
    sha256_raw(verifier, strlen(verifier), digest);
    char *challenge = b64url_encode(digest, sizeof(digest));

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        if (err_out) *err_out = xstrdup("Could not create the OAuth callback listener.");
        goto fail_early;
    }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    int bound_ok = bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0;
    if (!bound_ok && port != 0) {
        addr.sin_port = 0;
        bound_ok = bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0;
    }
    if (!bound_ok) {
        close(srv);
        if (err_out) *err_out = xstrdup("Could not bind the OAuth callback listener.");
        goto fail_early;
    }
    if (listen(srv, 4) != 0) {
        close(srv);
        if (err_out) *err_out = xstrdup("Could not listen for the OAuth callback.");
        goto fail_early;
    }
    socklen_t alen = sizeof(addr);
    getsockname(srv, (struct sockaddr *)&addr, &alen);
    int bound_port = ntohs(addr.sin_port);
    char *redirect_uri = xasprintf("http://127.0.0.1:%d/auth/callback", bound_port);
    char *e_redirect = url_encode(redirect_uri);
    char *e_scope = url_encode("openid profile email offline_access resource.invoke chatgpt.tokens.use.direct");
    char *e_resource = url_encode("https://api.openai.com/v1");
    char *e_client = url_encode(client_id);
    char *e_state = url_encode(state);
    char *e_nonce = url_encode(nonce);
    char *e_challenge = url_encode(challenge);
    char *e_host = url_encode(host_id);
    StrBuf url;
    sb_init(&url);
    sb_addf(&url, "%s/api/accounts/authorize?client_id=%s&response_type=code&redirect_uri=%s&scope=%s"
                  "&resource=%s&state=%s&nonce=%s&code_challenge=%s&code_challenge_method=S256"
                  "&ext_agent_host_id=%s",
            chatgpt_auth_base(), e_client, e_redirect, e_scope, e_resource, e_state, e_nonce,
            e_challenge, e_host);
    if (reauth && j_get_str(existing, "email")) {
        char *e_email = url_encode(j_get_str(existing, "email"));
        sb_addf(&url, "&login_hint=%s", e_email);
        free(e_email);
    } else {
        sb_add(&url, "&agent_name_hint=ShellLoom");
    }
    printf("Continue with ChatGPT in your browser. If it does not open, visit:\n%s\n", url.data);
    fflush(stdout);
    if (open_browser) {
        pid_t bpid = fork();
        if (bpid == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); if (dn > 2) close(dn); }
            execlp("open", "open", url.data, (char *)NULL);
            execlp("xdg-open", "xdg-open", url.data, (char *)NULL);
            _exit(127);
        }
    }
    char *code = NULL, *issued = NULL, *cb_error = NULL;
    double deadline = mono_now() + 600.0;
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
        if (strcmp(path, "/auth/callback") != 0) {
            free(path);
            oauth_send_callback(conn, 404, "Not found.");
            close(conn);
            continue;
        }
        free(path);
        const char *qs = q ? q + 1 : "";
        char *st = query_param(qs, "state");
        if (!st || strcmp(st, state) != 0) {
            free(st);
            oauth_send_callback(conn, 400, "This sign-in link does not match the pending ShellLoom sign-in.");
            close(conn);
            continue;
        }
        free(st);
        char *er = query_param(qs, "error");
        if (er && *er) {
            cb_error = er;
            oauth_send_callback(conn, 400, "ChatGPT was not connected. You can close this window.");
        } else {
            code = query_param(qs, "code");
            issued = query_param(qs, "client_id");
            if (!code || !*code) {
                free(er);
                cb_error = xstrdup("missing_code");
                oauth_send_callback(conn, 400, "The callback did not contain an authorization code.");
            } else {
                free(er);
                oauth_send_callback(conn, 200, "You can close this window. Return to ShellLoom to check your sign-in status.");
            }
        }
        done = 1;
        close(conn);
    }
    close(srv);
    if (!done) {
        if (err_out) *err_out = xstrdup("Timed out waiting for the browser sign-in.");
        goto fail_after_srv;
    }
    if (cb_error) {
        if (err_out) *err_out = xasprintf("ChatGPT sign-in was not completed (%s).", cb_error);
        goto fail_after_srv;
    }
    if (reauth) {
        if (issued && *issued && strcmp(issued, client_id) != 0) {
            if (err_out) *err_out = xstrdup("The callback returned a different client ID than this registration; not saved.");
            goto fail_after_srv;
        }
        free(issued);
        issued = xstrdup(client_id);
    } else if (!issued || !*issued || strcmp(issued, "dynamic_agent_client") == 0) {
        if (err_out) *err_out = xstrdup("Registration incomplete: the callback did not contain an issued client ID.");
        goto fail_after_srv;
    }
    const char *keys[] = {"grant_type", "client_id", "code", "code_verifier", "redirect_uri", "resource"};
    const char *vals[] = {"authorization_code", issued, code, verifier, redirect_uri, "https://api.openai.com/v1"};
    char *token_url = xasprintf("%s/api/accounts/oauth/token", chatgpt_auth_base());
    int status = 0;
    char *body = NULL;
    char *perr = NULL;
    Json *token = oauth_post_form(token_url, keys, vals, 6, &status, &body, &perr);
    free(token_url);
    if (!token) {
        char *ec = oauth_error_code(body);
        if (err_out) *err_out = xasprintf("Code exchange failed (HTTP %d, %s); run `shellloom login chatgpt` again.",
                                          status, ec ? ec : (perr ? perr : "error"));
        free(ec); free(body); free(perr);
        goto fail_after_srv;
    }
    const char *id_token = j_get_str(token, "id_token");
    if (!id_token || !*id_token) {
        if (err_out) *err_out = xstrdup("Token response did not contain an ID token.");
        j_free(token); free(body);
        goto fail_after_srv;
    }
    char *payload = jwt_payload_claims(id_token);
    Json *claims = payload ? j_parse(payload, strlen(payload), NULL) : NULL;
    free(payload);
    if (!claims || claims->type != J_OBJ) {
        if (err_out) *err_out = xstrdup("Malformed ChatGPT ID token.");
        j_free(claims); j_free(token); free(body);
        goto fail_after_srv;
    }
    const char *iss = j_get_str(claims, "iss");
    const char *sub = j_get_str(claims, "sub");
    int aud_ok = 0;
    Json *aud = j_get(claims, "aud");
    if (aud && aud->type == J_STR && strcmp(aud->u.str, issued) == 0) aud_ok = 1;
    if (aud && aud->type == J_ARR) {
        for (size_t i = 0; i < aud->u.arr.len; i++) {
            Json *v = j_arr_get(aud, i);
            if (v && v->type == J_STR && strcmp(v->u.str, issued) == 0) aud_ok = 1;
        }
    }
    double exp = j_get_num(claims, "exp", 0);
    const char *cn = j_get_str(claims, "nonce");
    if (!iss || strcmp(iss, chatgpt_auth_base()) != 0) {
        if (err_out) *err_out = xstrdup("ID token issuer does not match.");
        goto fail_claims;
    }
    if (!aud_ok) {
        if (err_out) *err_out = xstrdup("ID token audience does not match the issued client ID.");
        goto fail_claims;
    }
    if (exp < now_ts() - 60) {
        if (err_out) *err_out = xstrdup("ID token has expired.");
        goto fail_claims;
    }
    if (!cn || strcmp(cn, nonce) != 0) {
        if (err_out) *err_out = xstrdup("ID token nonce does not match this sign-in.");
        goto fail_claims;
    }
    if (!sub || !*sub) {
        if (err_out) *err_out = xstrdup("ID token has no subject.");
        goto fail_claims;
    }
    if (reauth && existing && j_get_str(existing, "subject") &&
        strcmp(j_get_str(existing, "subject"), sub) != 0) {
        if (err_out) *err_out = xstrdup("Signed in as a different account; use `shellloom login chatgpt --new-account`.");
        goto fail_claims;
    }
    Json *accounts = j_get(store, "accounts");
    Json *acct = j_get(accounts, sub);
    if (!acct || acct->type != J_OBJ) {
        acct = j_obj();
        j_obj_set(accounts, sub, acct);
    }
    j_obj_set_str(acct, "subject", sub);
    const char *email = j_get_str(claims, "email");
    if (email) j_obj_set_str(acct, "email", email);
    j_obj_set_str(acct, "issuer", iss);
    j_obj_set_str(acct, "client_id", issued);
    j_obj_set_str(acct, "ext_agent_host_id", host_id);
    j_obj_set_str(store, "host_id", host_id);
    oauth_apply_tokens(acct, token, 1);
    j_obj_set_str(store, "active", sub);
    if (auth_save(store) != 0) {
        if (err_out) *err_out = xstrdup("Could not write auth.json.");
        goto fail_claims;
    }
    j_free(claims);
    j_free(token);
    free(body);
    free(code); free(issued); free(cb_error);
    sb_free(&url);
    free(e_redirect); free(e_scope); free(e_resource); free(e_client); free(e_state); free(e_nonce);
    free(e_challenge); free(e_host); free(redirect_uri);
    free(verifier); free(state); free(nonce); free(challenge); free(host_id);
    j_free(store);
    return 0;

fail_claims:
    j_free(claims);
    j_free(token);
    free(body);
fail_after_srv:
    free(code); free(issued); free(cb_error);
    sb_free(&url);
    free(e_redirect); free(e_scope); free(e_resource); free(e_client); free(e_state); free(e_nonce);
    free(e_challenge); free(e_host); free(redirect_uri);
    free(verifier); free(state); free(nonce); free(challenge);
fail_early:
    free(host_id);
    j_free(store);
    return -1;
}

int auth_chatgpt_logout(char **err_out) {
    if (err_out) *err_out = NULL;
    Json *store = auth_load();
    Json *acct = chatgpt_active_account(store, NULL);
    if (!acct) {
        j_free(store);
        return 0;
    }
    const char *rt = j_get_str(acct, "refresh_token");
    if (!rt || !*rt) {
        j_free(store);
        return 0;
    }
    oauth_clear_tokens(acct);
    int rc = auth_save(store);
    j_free(store);
    if (rc != 0 && err_out) *err_out = xstrdup("Could not write auth.json.");
    return rc;
}

/* ------------------------------------------------------------------ Google Application Default Credentials */

char *auth_google_adc_path(void) {
    const char *named = getenv("GOOGLE_APPLICATION_CREDENTIALS");
    if (named && *named) {
        if (named[0] == '~' && named[1] == '/') {
            char *h = home_dir();
            char *p = xasprintf("%s%s", h, named + 1);
            free(h);
            return p;
        }
        return xstrdup(named);
    }
    const char *cloudsdk = getenv("CLOUDSDK_CONFIG");
    if (cloudsdk && *cloudsdk) return path_join(cloudsdk, "application_default_credentials.json");
    char *h = home_dir();
    char *p = xasprintf("%s/.config/gcloud/application_default_credentials.json", h);
    free(h);
    return p;
}

char *auth_google_problem(void) {
    char *path = auth_google_adc_path();
    if (!file_exists(path)) {
        char *msg = xasprintf("No Google Cloud application default credentials at %s. "
                              "Run `gcloud auth application-default login` (or set GOOGLE_APPLICATION_CREDENTIALS).", path);
        free(path);
        return msg;
    }
    Json *j = config_read_json(path);
    free(path);
    const char *type = j ? j_get_str(j, "type") : NULL;
    if (!j || j->type != J_OBJ || !type) {
        j_free(j);
        return xstrdup("The Google Cloud credentials file could not be read.");
    }
    if (strcmp(type, "authorized_user") != 0) {
        char *msg = xasprintf("Google credentials type \"%s\" is not supported in this build; "
                              "use `gcloud auth application-default login` (authorized_user)", type);
        j_free(j);
        return msg;
    }
    j_free(j);
    return NULL;
}

int auth_google_available(void) {
    char *p = auth_google_problem();
    int ok = p == NULL;
    free(p);
    return ok;
}

static char *g_google_token = NULL;
static double g_google_expiry = 0;

char *auth_google_token(int force_refresh, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!force_refresh && g_google_token && g_google_expiry - 300 > now_ts()) {
        return xstrdup(g_google_token);
    }
    char *path = auth_google_adc_path();
    Json *adc = config_read_json(path);
    if (!adc || adc->type != J_OBJ) {
        if (err_out) *err_out = xasprintf("Could not read Google credentials at %s.", path);
        j_free(adc); free(path);
        return NULL;
    }
    const char *type = j_get_str(adc, "type");
    if (!type || strcmp(type, "authorized_user") != 0) {
        if (err_out) *err_out = xstrdup("Only authorized_user Google credentials are supported; run `gcloud auth application-default login`.");
        j_free(adc); free(path);
        return NULL;
    }
    const char *cid = j_get_str(adc, "client_id");
    const char *csec = j_get_str(adc, "client_secret");
    const char *rt = j_get_str(adc, "refresh_token");
    if (!cid || !csec || !rt) {
        if (err_out) *err_out = xstrdup("Google credentials are missing client_id, client_secret or refresh_token.");
        j_free(adc); free(path);
        return NULL;
    }
    const char *tok_url = getenv("SHELLLOOM_GOOGLE_TOKEN_URL");
    if (!tok_url || !*tok_url) tok_url = "https://oauth2.googleapis.com/token";
    const char *keys[] = {"grant_type", "client_id", "client_secret", "refresh_token"};
    const char *vals[] = {"refresh_token", cid, csec, rt};
    int status = 0;
    char *body = NULL;
    char *perr = NULL;
    Json *token = oauth_post_form(tok_url, keys, vals, 4, &status, &body, &perr);
    (void)status;
    j_free(adc);
    free(path);
    if (!token) {
        char *ec = oauth_error_code(body);
        if (err_out) *err_out = xasprintf("Google sign-in token refresh failed (%s%s%s); run `gcloud auth application-default login`.",
                                          perr ? perr : "error", ec ? ", " : "", ec ? ec : "");
        free(ec); free(body); free(perr);
        return NULL;
    }
    const char *at = j_get_str(token, "access_token");
    double exp = j_get_num(token, "expires_in", 3600);
    if (!at || !*at) {
        if (err_out) *err_out = xstrdup("Google token response did not contain an access token.");
        j_free(token); free(body);
        return NULL;
    }
    free(g_google_token);
    g_google_token = xstrdup(at);
    g_google_expiry = now_ts() + exp;
    char *out = xstrdup(at);
    j_free(token);
    free(body);
    return out;
}
