#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "provider.h"
#include "auth.h"
#include "http.h"
#include "sha256.h"
#include "util.h"

#include <ctype.h>
#include <math.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ------------------------------------------------------------------ Call trace（放在会话目录之外） */

static double trace_round_n(double v, double scale) { return round(v * scale) / scale; }

static char *g_trace_cache_dir = NULL;
static long g_trace_cache_n = 0;

char *provider_trace_dir(const char *session_dir) {
    char *parent = path_dirname(session_dir);
    char *parent_name = path_dirname(parent);
    const char *pb = path_basename(parent);
    char *out = NULL;
    if (pb && strcmp(pb, "sessions") == 0) {
        char *trace_root = path_join(parent_name, "trace");
        out = path_join(trace_root, path_basename(session_dir));
        free(trace_root);
    } else {
        char *n = xasprintf(".%s.trace", path_basename(session_dir));
        out = path_join(parent, n);
        free(n);
    }
    free(parent);
    free(parent_name);
    return out;
}

static long trace_last_n(const char *dir) {
    char *path = path_join(dir, "requests.jsonl");
    size_t len = 0;
    char *raw = read_file(path, &len);
    free(path);
    long last = 0;
    if (raw) {
        char *save = NULL;
        for (char *line = strtok_r(raw, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            Json *rec = j_parse(line, strlen(line), NULL);
            if (rec && rec->type == J_OBJ) {
                long n = (long)j_get_num(rec, "n", 0);
                if (n > last) last = n;
            }
            j_free(rec);
        }
        free(raw);
    }
    return last;
}

static void trace_append_record(const char *dir, Json *rec) {
    mkdir_p(dir, 0700);
    char *path = path_join(dir, "requests.jsonl");
    char *line = j_stringify_compact(rec);
    j_free(rec);
    FILE *f = fopen(path, "a");
    if (f) {
        fputs(line, f);
        fputc('\n', f);
        fclose(f);
    }
    free(line);
    free(path);
}

static int trace_begin_request(const Config *cfg, const char *url, const char *payload) {
    if (!cfg || !cfg->trace_dir || !*cfg->trace_dir) return 0;
    if (!g_trace_cache_dir || strcmp(g_trace_cache_dir, cfg->trace_dir) != 0) {
        free(g_trace_cache_dir);
        g_trace_cache_dir = xstrdup(cfg->trace_dir);
        g_trace_cache_n = trace_last_n(cfg->trace_dir);
    }
    mkdir_p(cfg->trace_dir, 0700);
    long n = ++g_trace_cache_n;
    char *rel = xasprintf("req-%04ld.json", n);
    char *full = path_join(cfg->trace_dir, rel);
    write_file_atomic(full, payload ? payload : "", payload ? strlen(payload) : 0, 0600);
    free(full);
    char sha[65];
    sha256_hex(payload ? payload : "", payload ? strlen(payload) : 0, sha);
    Json *rec = j_obj();
    j_obj_set_num(rec, "n", (double)n);
    j_obj_set_str(rec, "kind", "request");
    j_obj_set_num(rec, "ts", trace_round_n(now_ts(), 1000.0));
    j_obj_set_num(rec, "turn", (double)cfg->trace_turn);
    j_obj_set_str(rec, "provider", cfg->provider ? cfg->provider : "");
    j_obj_set_str(rec, "model", cfg->model ? cfg->model : "");
    j_obj_set_str(rec, "url", url ? url : "");
    j_obj_set_num(rec, "bytes", payload ? (double)strlen(payload) : 0);
    j_obj_set_str(rec, "sha", sha);
    j_obj_set_str(rec, "file", rel);
    free(rel);
    trace_append_record(cfg->trace_dir, rec);
    return (int)n;
}

static void trace_end_response(const Config *cfg, int n, int rc, const HttpResult *hr, double latency) {
    if (!cfg || n <= 0 || !cfg->trace_dir) return;
    mkdir_p(cfg->trace_dir, 0700);
    const char *body = "";
    size_t blen = 0;
    if (hr && hr->body) {
        body = hr->body;
        blen = hr->body_len;
    } else if (hr && rc != 0 && hr->error[0]) {
        body = hr->error;
        blen = strlen(body);
    }
    char *rel = xasprintf("resp-%04ld.txt", (long)n);
    char *full = path_join(cfg->trace_dir, rel);
    write_file_atomic(full, body, blen, 0600);
    free(full);
    char sha[65];
    sha256_hex(body, blen, sha);
    Json *rec = j_obj();
    j_obj_set_num(rec, "n", (double)n);
    j_obj_set_str(rec, "kind", "response");
    j_obj_set_num(rec, "ts", trace_round_n(now_ts(), 1000.0));
    j_obj_set_bool(rec, "ok", rc == 0 && hr && hr->status >= 200 && hr->status < 300);
    if (hr) j_obj_set_num(rec, "status", (double)hr->status);
    j_obj_set_num(rec, "latency_s", trace_round_n(latency, 1000.0));
    j_obj_set_num(rec, "bytes", (double)blen);
    j_obj_set_str(rec, "sha", sha);
    j_obj_set_str(rec, "file", rel);
    if (hr && rc != 0 && hr->error[0]) j_obj_set_str(rec, "error", hr->error);
    free(rel);
    trace_append_record(cfg->trace_dir, rec);
}

static int trace_http_post(const Config *cfg, const char *url, const char *const *headers, const char *payload,
                           const char *ua, long idle, HttpChunkFn fn, void *ud, HttpResult *hr) {
    int n = trace_begin_request(cfg, url, payload);
    double t0 = mono_now();
    int rc = http_post(url, headers, payload, strlen(payload), ua, idle, fn, ud, hr);
    trace_end_response(cfg, n, rc, hr, mono_now() - t0);
    return rc;
}

void provider_trace_edit(const Config *cfg, const Json *fields) {
    if (!cfg || !cfg->trace_dir || !*cfg->trace_dir) return;
    mkdir_p(cfg->trace_dir, 0700);
    Json *rec = j_obj();
    j_obj_set_str(rec, "kind", "edit");
    j_obj_set_num(rec, "ts", trace_round_n(now_ts(), 1000.0));
    if (fields && fields->type == J_OBJ) {
        for (size_t i = 0; i < fields->u.obj.len; i++) {
            j_obj_set(rec, fields->u.obj.mem[i].key, j_dup(fields->u.obj.mem[i].val));
        }
    }
    trace_append_record(cfg->trace_dir, rec);
}

/* ------------------------------------------------------------------ 小工具 */

static void url_host_lower(const char *url, char *out, size_t n) {
    out[0] = '\0';
    if (!url) return;
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    size_t i = 0;
    while (*p && *p != '/' && *p != ':' && *p != '?' && i + 1 < n) {
        out[i++] = (char)tolower((unsigned char)*p++);
    }
    out[i] = '\0';
}

static int host_is_domain(const char *host, const char *domain) {
    size_t hl = strlen(host), dl = strlen(domain);
    if (hl == dl && strcmp(host, domain) == 0) return 1;
    return hl > dl && host[hl - dl - 1] == '.' && strcmp(host + hl - dl, domain) == 0;
}

static int host_ends_with(const char *host, const char *suffix) {
    size_t hl = strlen(host), sl = strlen(suffix);
    return hl >= sl && strcmp(host + hl - sl, suffix) == 0;
}

static char *content_plain(const Json *content) {
    if (!content) return xstrdup("");
    if (content->type == J_STR) return xstrdup(content->u.str);
    StrBuf sb;
    sb_init(&sb);
    if (content->type == J_ARR) {
        for (size_t i = 0; i < content->u.arr.len; i++) {
            Json *p = content->u.arr.items[i];
            if (!p || p->type != J_OBJ) continue;
            const char *t = j_get_str(p, "type");
            if (t && (strcmp(t, "text") == 0 || strcmp(t, "input_text") == 0 || strcmp(t, "output_text") == 0)) {
                const char *s = j_get_str(p, "text");
                if (s) sb_add(&sb, s);
            } else if (t && strcmp(t, "refusal") == 0) {
                const char *s = j_get_str(p, "refusal");
                if (s) sb_add(&sb, s);
            }
        }
    }
    return sb_detach(&sb);
}

static Json *make_text_part(const char *type, const char *text) {
    Json *p = j_obj();
    j_obj_set_str(p, "type", type);
    j_obj_set_str(p, "text", text ? text : "");
    return p;
}

Json *item_user_text(const char *text) {
    Json *m = j_obj();
    j_obj_set_str(m, "type", "message");
    j_obj_set_str(m, "role", "user");
    Json *c = j_arr();
    j_arr_push(c, make_text_part("input_text", text));
    j_obj_set(m, "content", c);
    return m;
}

Json *item_developer_text(const char *text) {
    Json *m = j_obj();
    j_obj_set_str(m, "type", "message");
    j_obj_set_str(m, "role", "developer");
    Json *c = j_arr();
    j_arr_push(c, make_text_part("input_text", text));
    j_obj_set(m, "content", c);
    return m;
}

Json *item_assistant_text(const char *text) {
    Json *m = j_obj();
    j_obj_set_str(m, "type", "message");
    j_obj_set_str(m, "role", "assistant");
    Json *c = j_arr();
    j_arr_push(c, make_text_part("output_text", text ? text : ""));
    j_obj_set(m, "content", c);
    return m;
}

Json *item_tool_result(const char *call_id, const char *output) {
    Json *m = j_obj();
    j_obj_set_str(m, "type", "function_call_output");
    j_obj_set_str(m, "call_id", call_id ? call_id : "");
    j_obj_set_str(m, "output", output ? output : "");
    return m;
}

const char *provider_image_part_for(const char *provider) {
    return provider_image_part(provider);
}

const char *provider_transcript_image_part(const char *provider) { return provider_image_part(provider); }

int provider_valid_name(const char *name) {
    return name && (strcmp(name, SL_PROVIDER_RESPONSES) == 0 || strcmp(name, SL_PROVIDER_ANTHROPIC) == 0 ||
                    strcmp(name, SL_PROVIDER_CHAT) == 0);
}

static Json *question_tool_spec(void) {
    Json *tool = j_obj();
    j_obj_set_str(tool, "type", "function");
    j_obj_set_str(tool, "name", "request_user_input");
    j_obj_set_bool(tool, "strict", 0);
    j_obj_set_str(tool, "description",
        "Ask the user only when missing information, preferences, or genuine ambiguity cannot be resolved by "
        "exploration and would materially affect the outcome. Prefer reasonable assumptions over routine "
        "confirmation. Send one to three short, self-contained questions together; each accepts one option "
        "or free text.");
    Json *params = j_obj();
    j_obj_set_str(params, "type", "object");
    Json *props = j_obj();
    Json *wait = j_obj();
    j_obj_set_str(wait, "type", "boolean");
    j_obj_set_str(wait, "description", "Wait for the answers instead of continuing. ShellLoom asks synchronously in the terminal.");
    j_obj_set(props, "wait", wait);
    Json *rid = j_obj();
    j_obj_set_str(rid, "type", "string");
    j_obj_set_str(rid, "description", "Pending request ID from an earlier request; not needed in the synchronous terminal flow.");
    j_obj_set(props, "request_id", rid);
    Json *append = j_obj();
    j_obj_set_str(append, "type", "boolean");
    j_obj_set_str(append, "description", "Ask a separate group without replacing pending questions.");
    j_obj_set(props, "append", append);
    Json *qs = j_obj();
    j_obj_set_str(qs, "type", "array");
    j_obj_set_num(qs, "minItems", 1);
    j_obj_set_num(qs, "maxItems", 3);
    j_obj_set_str(qs, "description", "Present independent questions together in display order.");
    Json *items = j_obj();
    j_obj_set_str(items, "type", "object");
    Json *iprops = j_obj();
    Json *title = j_obj();
    j_obj_set_str(title, "type", "string");
    j_obj_set_str(title, "description", "One clear, concise question about a single fact or decision.");
    j_obj_set(iprops, "title", title);
    Json *opts = j_obj();
    j_obj_set_str(opts, "type", "array");
    j_obj_set_num(opts, "maxItems", 6);
    j_obj_set_str(opts, "description", "Suggested single-select answers; omit when free text is more appropriate.");
    Json *optitem = j_obj();
    j_obj_set_str(optitem, "type", "string");
    j_obj_set(opts, "items", optitem);
    j_obj_set(iprops, "options", opts);
    j_obj_set(items, "properties", iprops);
    Json *ireq = j_arr();
    j_arr_push(ireq, j_str("title"));
    j_obj_set(items, "required", ireq);
    j_obj_set_bool(items, "additionalProperties", 0);
    j_obj_set(qs, "items", items);
    j_obj_set(props, "questions", qs);
    j_obj_set(params, "properties", props);
    j_obj_set_bool(params, "additionalProperties", 0);
    j_obj_set(tool, "parameters", params);
    return tool;
}

Json *provider_tools_spec(const char *user, int interactive, int allow_questions) {
    Json *tools = j_arr();
    Json *tool = j_obj();
    j_obj_set_str(tool, "type", "function");
    j_obj_set_str(tool, "name", "bash");
    char *desc = xasprintf(
        "Run a bash command (bash -lc) as %s in the workdir from config.json. Returns combined stdout+stderr and the "
        "exit code; the process group is killed after timeout_s seconds (default from config.json). For a job that "
        "should keep running, start it detached and log to a file: nohup CMD > LOG 2>&1 &  then read LOG later.",
        user && *user ? user : "root");
    j_obj_set_str(tool, "description", desc);
    free(desc);
    Json *params = j_obj();
    j_obj_set_str(params, "type", "object");
    Json *props = j_obj();
    Json *cmd = j_obj();
    j_obj_set_str(cmd, "type", "string");
    j_obj_set(props, "command", cmd);
    Json *to = j_obj();
    j_obj_set_str(to, "type", "integer");
    j_obj_set_str(to, "description", "seconds before the command is killed");
    j_obj_set(props, "timeout_s", to);
    if (interactive) {
        Json *d = j_obj();
        j_obj_set_str(d, "type", "string");
        j_obj_set_str(d, "description",
            "Required: a clear, concise description of what this command does, in active voice and in the "
            "person's language. Never use words like 'complex' or 'risk'; just describe what it does. "
            "Use plain words, not internal reasoning. Do not echo the command's text, flags or file paths: "
            "the person often reads this description without seeing the command. "
            "For simple commands (git, npm, standard CLI tools), keep it brief (about 5-10 English words, "
            "or similarly concise in the person's language): "
            "ls -> 'List files in current directory'; git status -> 'Show working tree status'; "
            "npm install -> 'Install package dependencies'. "
            "For commands harder to parse at a glance (pipes, obscure flags, etc.), add enough context to "
            "clarify what they do: find . -name '*.tmp' -delete -> 'Find and delete temporary files recursively'; "
            "git reset --hard origin/main -> 'Discard all local changes and match remote main'; "
            "curl -s url | jq '.data[]' -> 'Fetch JSON from URL and extract data array elements'.");
        j_obj_set(props, "description", d);
    }
    j_obj_set(params, "properties", props);
    Json *req = j_arr();
    j_arr_push(req, j_str("command"));
    if (interactive) j_arr_push(req, j_str("description"));
    j_obj_set(params, "required", req);
    j_obj_set_bool(params, "additionalProperties", 0);
    j_obj_set(tool, "parameters", params);
    j_arr_push(tools, tool);
    if (interactive && allow_questions) j_arr_push(tools, question_tool_spec());
    return tools;
}

/* ------------------------------------------------------------------ 错误辅助 */

static int regex_search(const char *pattern, const char *text, int icase) {
    if (!text) return 0;
    regex_t re;
    int flags = REG_EXTENDED | (icase ? REG_ICASE : 0);
    if (regcomp(&re, pattern, flags) != 0) return 0;
    int ok = regexec(&re, text, 0, NULL, 0) == 0;
    regfree(&re);
    return ok;
}

static void collapse_ws_dup(const char *s, size_t max_len, char *out, size_t outsz) {
    StrBuf sb;
    sb_init(&sb);
    int last_space = 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ' || c == '\f' || c == '\v') {
            if (sb.len > 0 && !last_space) sb_addch(&sb, ' ');
            last_space = 1;
        } else {
            sb_addch(&sb, (char)c);
            last_space = 0;
        }
        if (max_len && sb.len >= max_len) break;
    }
    if (max_len && sb.data) {
        size_t keep = utf8_truncate_len(sb.data, sb.len);
        sb.len = keep;
        sb.data[keep] = '\0';
    }
    while (sb.len > 0 && sb.data[sb.len - 1] == ' ') sb.len--;
    if (sb.data) sb.data[sb.len] = '\0';
    snprintf(out, outsz, "%s", sb.data ? sb.data : "");
    sb_free(&sb);
}

static char *strip_html(const char *text, size_t max_len) {
    StrBuf plain;
    sb_init(&plain);
    int in_tag = 0;
    for (const char *p = text; *p; p++) {
        if (*p == '<') { in_tag = 1; sb_addch(&plain, ' '); continue; }
        if (*p == '>') { in_tag = 0; continue; }
        if (!in_tag) sb_addch(&plain, *p);
    }
    char *out = xmalloc(max_len + 1);
    collapse_ws_dup(plain.data ? plain.data : "", max_len, out, max_len + 1);
    sb_free(&plain);
    return out;
}

static char *error_detail_inner(const char *body) {
    if (!body) return xstrdup("no details");
    char *text = trim_dup(body);
    if (!*text) {
        free(text);
        return xstrdup("no details");
    }
    Json *data = j_parse(text, strlen(text), NULL);
    if (!data && strchr(text, '{')) {
        /* 有些网关把服务商的错误 JSON 包在一段普通文字里：尝试从第一个 '{' 解析。 */
        const char *brace = strchr(text, '{');
        data = j_parse(brace, strlen(brace), NULL);
        if (!data) {
            /* 截取到最后一个 '}' 再试。 */
            const char *last = strrchr(brace, '}');
            if (last && last > brace) {
                char *frag = xstrndup(brace, (size_t)(last - brace + 1));
                data = j_parse(frag, strlen(frag), NULL);
                free(frag);
            }
        }
    }
    if (data) {
        Json *d = data;
        if (d->type == J_ARR && d->u.arr.len > 0) d = d->u.arr.items[0];
        if (d->type == J_OBJ) {
            Json *inner = j_get(d, "error");
            if (!inner) inner = d;
            if (inner->type == J_STR) {
                char *r = error_detail_inner(inner->u.str);
                if (strcmp(r, "no details") != 0) { free(text); j_free(data); return r; }
                free(r);
            } else if (inner->type == J_OBJ) {
                const char *keys[] = {"message", "detail", "error_description", NULL};
                for (int i = 0; keys[i]; i++) {
                    const char *m = j_get_str(inner, keys[i]);
                    if (m && *m) {
                        if (strchr(m, '{')) {
                            char *deeper = error_detail_inner(m);
                            if (strcmp(deeper, "no details") != 0 && deeper[0] != '{') {
                                free(text); j_free(data); return deeper;
                            }
                            free(deeper);
                        }
                        char *out = xmalloc(401);
                        collapse_ws_dup(m, 400, out, 401);
                        free(text); j_free(data); return out;
                    }
                }
            }
            const char *detail = j_get_str(d, "detail");
            if (detail && *detail) {
                char *out = xmalloc(401);
                collapse_ws_dup(detail, 400, out, 401);
                free(text); j_free(data); return out;
            }
        }
        j_free(data);
    }
    /* HTML 页面取 <title> */
    if (regex_search("<title>[^<]*</title>", text, 1)) {
        const char *s = strcasestr(text, "<title>");
        if (s) {
            s += 7;
            const char *e = strcasestr(s, "</title>");
            size_t n = e ? (size_t)(e - s) : strlen(s);
            char *title = xstrndup(s, n);
            char *out = xmalloc(401);
            collapse_ws_dup(title, 200, out, 401);
            free(title); free(text); return out;
        }
    }
    char *out = strip_html(text, 400);
    free(text);
    if (!*out) {
        free(out);
        return xstrdup("no details");
    }
    return out;
}

char *provider_error_detail(const char *body) { return error_detail_inner(body); }

char *provider_error_code(const char *body) {
    if (!body) return NULL;
    Json *d = j_parse(body, strlen(body), NULL);
    if (!d && strchr(body, '{')) {
        const char *brace = strchr(body, '{');
        d = j_parse(brace, strlen(brace), NULL);
    }
    if (!d) return NULL;
    char *code = NULL;
    Json *err = (d->type == J_OBJ) ? j_get(d, "error") : NULL;
    if (err && err->type == J_OBJ) {
        const char *c = j_get_str(err, "code");
        if (c && *c) code = xstrdup(c);
        else {
            const char *t = j_get_str(err, "type");
            if (t && *t) code = xstrdup(t);
        }
    }
    if (!code && d->type == J_OBJ) {
        const char *c = j_get_str(d, "code");
        if (c && *c) code = xstrdup(c);
    }
    if (!code && d->type == J_OBJ) {
        const char *t = j_get_str(d, "type");
        if (t && *t && strcmp(t, "error") != 0) code = xstrdup(t);
    }
    j_free(d);
    return code;
}

int provider_non_retryable(const char *code) {
    if (!code) return 0;
    static const char *codes[] = {
        "subscription_sharing_usage_limit_exceeded", "subscription_sharing_user_not_eligible",
        "subscription_sharing_unsupported_capability", "subscription_sharing_route_not_supported",
        "subscription_sharing_invalid_user", "chatpass_v2_scope_not_authorized",
        "chatpass_v2_invalid_authorization_context", "insufficient_quota", "credit_balance_exhausted",
        "quota_exceeded", "usage_limit_reached", "billing_hard_limit_reached", "invalid_api_key",
        "authentication_error", "permission_error", "invalid_request_error", "context_length_exceeded",
        "model_not_found", "content_policy_violation", "invalid_prompt", "reasoning_deadline_exceeded", NULL};
    for (int i = 0; codes[i]; i++) {
        if (strcasecmp(code, codes[i]) == 0) return 1;
    }
    return 0;
}

static const char *UNPAIRED_PATTERN =
    "`tool_use` ids were found without `tool_result` blocks|No tool output found for function call|"
    "must be followed by tool messages responding to each|number of function response parts|"
    "not the same number of function calls and responses";

int provider_rejects_transcript_edit(int status, const char *body, const char *code) {
    if (status == 400) return 1;
    if (status == 422) {
        char *msg = provider_error_detail(body);
        int ok = regex_search("(^|[^A-Za-z0-9_])(messages|input)(\\[[0-9]+\\]|\\.[0-9]+)(\\.content)?([^A-Za-z0-9_]|$)", msg, 1) &&
                 regex_search("(^|[^A-Za-z0-9_])(missing field|invalid type|unknown variant|unknown field)([^A-Za-z0-9_]|$)", msg, 1);
        free(msg);
        return ok;
    }
    if (status == 200 && code && (strcasecmp(code, "validation_error") == 0 || strcasecmp(code, "invalid_request_error") == 0)) {
        char *msg = provider_error_detail(body);
        int ok = regex_search(UNPAIRED_PATTERN, msg, 1) || strcasestr(msg, "no tool call found for function call output") != NULL;
        free(msg);
        return ok;
    }
    return 0;
}

int provider_overflow(int status, const char *body, const char *code) {
    (void)status;
    if (!body) return code && strcasecmp(code, "context_length_exceeded") == 0;
    if (regex_search("rate limit|too many requests|throttl", body, 1)) return 0;
    if (code && strcasecmp(code, "context_length_exceeded") == 0) return 1;
    return regex_search("context[_ ](length|window).*(exceed|limit)|exceeds.*context (window|length)|"
                        "maximum context|prompt (is )?too long|input token count.*exceeds|"
                        "maximum prompt length|prompt token limit exceeded|exceeded model token limit|"
                        "context window exceeds|reduce the length of the messages|"
                        "exceeds the available context size|exceeded the model's context size", body, 1);
}

int provider_image_input_error(const char *body) {
    if (!body) return 0;
    return regex_search("input_image image_url normalization error|(^|[^A-Za-z0-9_])invalid_image(_[a-z]+)?([^A-Za-z0-9_]|$)|"
                        "(^|[^A-Za-z0-9_])invalid image([^A-Za-z0-9_]|$)|"
                        "(^|[^A-Za-z0-9_])image data([^A-Za-z0-9_]|$).*(^|[^A-Za-z0-9_])(invalid|valid image|decode)([^A-Za-z0-9_]|$)", body, 1);
}

int provider_context_exhausted(const ModelReply *r) {
    if (!r || !r->incomplete_reason) return 0;
    return strcmp(r->status, "incomplete") == 0 &&
           (strcmp(r->incomplete_reason, "model_context_window_exceeded") == 0 ||
            strcmp(r->incomplete_reason, "context_window_exceeded") == 0 ||
            strcmp(r->incomplete_reason, "context_length_exceeded") == 0);
}

/* ------------------------------------------------------------------ 回复对象辅助 */

static void reply_init(ModelReply *r) {
    memset(r, 0, sizeof(*r));
    r->append_items = j_arr();
    r->reply = xstrdup("");
    r->reasoning_text = xstrdup("");
    r->status = xstrdup("completed");
    r->first_token_s = -1;
}

void model_reply_free(ModelReply *r) {
    if (!r) return;
    j_free(r->append_items);
    for (int i = 0; i < r->ncalls; i++) {
        free(r->calls[i].call_id);
        free(r->calls[i].name);
        free(r->calls[i].arguments);
        free(r->calls[i].invalid);
    }
    free(r->calls);
    free(r->reply);
    free(r->reasoning_text);
    j_free(r->input_transformations);
    free(r->status);
    free(r->incomplete_reason);
    free(r->refusal_category);
    free(r->model);
    memset(r, 0, sizeof(*r));
}

static void add_call(ModelReply *r, const char *call_id, const char *name, const char *args, const char *invalid) {
    if (r->ncalls == r->cap_calls) {
        r->cap_calls = r->cap_calls ? r->cap_calls * 2 : 4;
        r->calls = xrealloc(r->calls, (size_t)r->cap_calls * sizeof(ToolCall));
    }
    ToolCall *c = &r->calls[r->ncalls++];
    c->call_id = xstrdup(call_id ? call_id : "");
    c->name = xstrdup(name ? name : "");
    c->arguments = xstrdup((args && *args) ? args : "{}");
    c->invalid = invalid ? xstrdup(invalid) : NULL;
}

void provider_error_free(ProviderError *e) {
    if (!e) return;
    free(e->body);
    free(e->code);
    free(e->message);
    memset(e, 0, sizeof(*e));
}

static void error_set(ProviderError *e, int status, const char *body, const char *msg) {
    provider_error_free(e);
    e->status = status;
    e->body = xstrdup(body ? body : "");
    e->retry_after = -1;
    e->code = provider_error_code(body);
    if (msg) e->message = xstrdup(msg);
}

static void error_apply_body_retry(ProviderError *e) {
    if (!e->body || e->retry_after >= 0) return;
    Json *d = j_parse(e->body, strlen(e->body), NULL);
    if (!d) return;
    Json *obj = (d->type == J_OBJ) ? j_get(d, "error") : NULL;
    if (!obj || obj->type != J_OBJ) obj = d;
    if (obj->type == J_OBJ) {
        Json *ms = j_get(obj, "retry_after_ms");
        if (ms && ms->type == J_NUM) e->retry_after = ms->u.num / 1000.0;
    }
    j_free(d);
}

/* ------------------------------------------------------------------ SSE 解析器 */

typedef void (*SseEventFn)(void *ud, const char *event, const char *data);

typedef struct {
    StrBuf buf;
    char *event;
    StrBuf data;
    int has_data;
} SseState;

static void sse_init(SseState *s) {
    sb_init(&s->buf);
    s->event = NULL;
    sb_init(&s->data);
    s->has_data = 0;
}

static void sse_free(SseState *s) {
    sb_free(&s->buf);
    free(s->event);
    s->event = NULL;
    sb_free(&s->data);
    s->has_data = 0;
}

static void sse_dispatch(SseState *s, SseEventFn cb, void *ud) {
    if (s->has_data) {
        cb(ud, s->event, s->data.data ? s->data.data : "");
    }
    free(s->event);
    s->event = NULL;
    sb_reset(&s->data);
    s->has_data = 0;
}

static void sse_process_line(SseState *s, const char *line, SseEventFn cb, void *ud) {
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n')) n--;
    char *l = xstrndup(line, n);
    if (l[0] == '\0') {
        sse_dispatch(s, cb, ud);
        free(l);
        return;
    }
    if (l[0] == ':') {
        free(l);
        return;
    }
    char *colon = strchr(l, ':');
    if (!colon) {
        free(l);
        return;
    }
    *colon = '\0';
    const char *value = colon + 1;
    if (*value == ' ') value++;
    if (strcmp(l, "event") == 0) {
        free(s->event);
        s->event = xstrdup(value);
    } else if (strcmp(l, "data") == 0) {
        if (s->has_data) sb_addch(&s->data, '\n');
        sb_add(&s->data, value);
        s->has_data = 1;
    }
    free(l);
}

static void sse_feed(SseState *s, const char *chunk, size_t len, SseEventFn cb, void *ud) {
    sb_addn(&s->buf, chunk, len);
    while (1) {
        char *nl = s->buf.data ? memchr(s->buf.data, '\n', s->buf.len) : NULL;
        if (!nl) break;
        size_t line_len = (size_t)(nl - s->buf.data);
        char *line = xstrndup(s->buf.data, line_len);
        size_t consumed = line_len + 1;
        memmove(s->buf.data, s->buf.data + consumed, s->buf.len - consumed);
        s->buf.len -= consumed;
        s->buf.data[s->buf.len] = '\0';
        sse_process_line(s, line, cb, ud);
        free(line);
    }
}

static void sse_finish(SseState *s, SseEventFn cb, void *ud) {
    if (s->buf.len > 0) {
        char *line = xstrndup(s->buf.data, s->buf.len);
        sb_reset(&s->buf);
        sse_process_line(s, line, cb, ud);
        free(line);
    }
    sse_dispatch(s, cb, ud);
}

/* ------------------------------------------------------------------ 部署名与模型名 */

static char *deployment_name(const char *model, const Json *accounts) {
    const char *name = model ? model : "";
    if (accounts && accounts->type == J_OBJ) {
        for (size_t i = 0; i < accounts->u.obj.len; i++) {
            const char *prefix = accounts->u.obj.mem[i].key;
            const char *acct = j_get_str(accounts, prefix);
            size_t pl = strlen(prefix);
            if (*prefix && acct && *acct && strncmp(name, prefix, pl) == 0 && strlen(name) > pl) {
                size_t stem = pl;
                while (stem > 0 && prefix[stem - 1] == '-') stem--;
                return xasprintf("%.*s/%s@%s", (int)stem, prefix, name + pl, acct);
            }
        }
    }
    return xstrdup(name);
}

static const char *claude_model_slice(const char *model) {
    const char *hit = model ? strstr(model, "claude-") : NULL;
    return hit ? hit : (model ? model : "");
}

/* ------------------------------------------------------------------ Responses */

/* DeepSeek 的 Responses API 是无状态实现，不支持 include / store / prompt_cache_key /
 * parallel_tool_calls / service_tier，推理条目使用纯文本 content 而不是 encrypted_content。
 * 按官方地址（deepseek.com）或模型名识别，避免把不兼容字段发给 DeepSeek。 */
int provider_responses_deepseek_compat(const Config *cfg) {
    const char *base = (cfg->api_base && *cfg->api_base) ? cfg->api_base
                                                         : provider_default_api_base(SL_PROVIDER_RESPONSES);
    char host[256];
    url_host_lower(base, host, sizeof(host));
    if (host_is_domain(host, "deepseek.com")) return 1;
    const char *model = cfg->model ? cfg->model : "";
    const char *slash = strrchr(model, '/');
    if (slash) model = slash + 1;
    return strncmp(model, "deepseek-", 9) == 0;
}

static char *reasoning_content_text(const Json *content) {
    StrBuf sb;
    sb_init(&sb);
    if (!content) return sb_detach(&sb);
    if (content->type == J_STR) {
        if (content->u.str) sb_add(&sb, content->u.str);
    } else if (content->type == J_ARR) {
        for (size_t i = 0; i < j_len(content); i++) {
            Json *part = j_arr_get(content, i);
            if (!part || part->type != J_OBJ) continue;
            const char *text = j_get_str(part, "text");
            if (text) sb_add(&sb, text);
        }
    }
    return sb_detach(&sb);
}

static int reasoning_has_plain_content(const Json *it) {
    char *text = reasoning_content_text(j_get(it, "content"));
    int ok = text && *text;
    free(text);
    return ok;
}

/* DeepSeek 只接受 input_text / output_text 文本块里的 type 与 text，
 * 不接受 Responses 返回的 annotations / logprobs，也不接受 message 的 phase。 */
static Json *deepseek_message_content(const Json *content) {
    if (!content) return j_arr();
    if (content->type != J_ARR) return j_dup(content);
    Json *out = j_arr();
    for (size_t i = 0; i < j_len(content); i++) {
        Json *part = j_arr_get(content, i);
        if (!part || part->type != J_OBJ) continue;
        const char *pt = j_get_str(part, "type");
        const char *text = j_get_str(part, "text");
        if (text && pt && (strcmp(pt, "output_text") == 0 || strcmp(pt, "input_text") == 0 ||
                           strcmp(pt, "text") == 0)) {
            Json *clean = j_obj();
            j_obj_set_str(clean, "type", strcmp(pt, "text") == 0 ? "input_text" : pt);
            j_obj_set_str(clean, "text", text);
            j_arr_push(out, clean);
        } else {
            j_arr_push(out, j_dup(part));
        }
    }
    return out;
}

static int item_is_timing(const char *t) {
    return t && (strcmp(t, "reasoning_deadline") == 0 || strcmp(t, "current_time_reminder") == 0 ||
                 strcmp(t, "clock_call") == 0 || strcmp(t, "clock_call_output") == 0);
}

static Json *responses_wire_items(const Json *items, int deepseek, int persistent) {
    Json *out = j_arr();
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (!it || it->type != J_OBJ) continue;
        const char *t = j_get_str(it, "type");
        if (!persistent && item_is_timing(t)) continue;
        if (t && strcmp(t, "reasoning") == 0) {
            if (deepseek) {
                char *text = reasoning_content_text(j_get(it, "content"));
                if (!text || !*text) {
                    free(text);
                    continue;
                }
                Json *cp = j_obj();
                j_obj_set_str(cp, "type", "reasoning");
                Json *parts = j_arr();
                Json *part = j_obj();
                j_obj_set_str(part, "type", "reasoning_text");
                j_obj_set_str(part, "text", text);
                j_arr_push(parts, part);
                j_obj_set(cp, "content", parts);
                j_arr_push(out, cp);
                free(text);
                continue;
            }
            if (!j_get_str(it, "encrypted_content")) continue;
            Json *cp = j_dup(it);
            j_obj_del(cp, "id");
            j_obj_del(cp, "anthropic_thinking");
            j_arr_push(out, cp);
            continue;
        }
        Json *cp = j_dup(it);
        if (t && (strcmp(t, "message") == 0 || strcmp(t, "function_call") == 0)) {
            j_obj_del(cp, "id");
            j_obj_del(cp, "reasoning_content");
        }
        if (deepseek && t && strcmp(t, "message") == 0) {
            j_obj_del(cp, "phase");
            Json *content = j_get(cp, "content");
            if (content) j_obj_set(cp, "content", deepseek_message_content(content));
        }
        j_arr_push(out, cp);
    }
    return out;
}

static Json *responses_body(const Config *cfg, const char *prompt, const Json *items, const Json *tools,
                            const char *session_id) {
    int deepseek = provider_responses_deepseek_compat(cfg);
    char *model = deployment_name(cfg->model, cfg->accounts);
    const char *effort = cfg->reasoning_effort ? cfg->reasoning_effort : "medium";
    int persistent = strcmp(effort, "persistent") == 0 && config_supports_persistent(cfg, cfg->model);
    if (strcmp(effort, "persistent") == 0 && !persistent) effort = "high";
    Json *body = j_obj();
    j_obj_set_str(body, "model", model);
    free(model);
    j_obj_set_str(body, "instructions", prompt ? prompt : "");
    j_obj_set(body, "input", responses_wire_items(items, deepseek, persistent));
    Json *wire_tools = j_dup(tools);
    if (persistent) {
        Json *clock = j_obj();
        j_obj_set_str(clock, "type", "clock");
        j_arr_push(wire_tools, clock);
    }
    j_obj_set(body, "tools", wire_tools);
    if (!deepseek) j_obj_set_bool(body, "parallel_tool_calls", cfg->parallel_tool_calls);
    if (persistent) {
        Json *exp = j_obj();
        Json *pobj = j_obj();
        j_obj_set_str(pobj, "deadline", "24h");
        j_obj_set(exp, "persistent", pobj);
        Json *reasoning = j_obj();
        j_obj_set(reasoning, "experimental", exp);
        j_obj_set(body, "reasoning", reasoning);
    } else {
        Json *reasoning = j_obj();
        j_obj_set_str(reasoning, "effort", effort);
        if (!deepseek && cfg->reasoning_summary && *cfg->reasoning_summary) {
            j_obj_set_str(reasoning, "summary", cfg->reasoning_summary);
        }
        j_obj_set(body, "reasoning", reasoning);
    }
    if (!deepseek) {
        j_obj_set_bool(body, "store", 0);
        Json *include = j_arr();
        j_arr_push(include, j_str("reasoning.encrypted_content"));
        j_obj_set(body, "include", include);
    }
    j_obj_set_bool(body, "stream", cfg->stream ? 1 : 0);
    if (!deepseek && cfg->service_tier && *cfg->service_tier) {
        j_obj_set_str(body, "service_tier", cfg->service_tier);
    }
    if (!deepseek && cfg->prompt_cache_key && session_id) {
        j_obj_set_str(body, "prompt_cache_key", session_id);
    }
    if (cfg->max_output_tokens > 0) j_obj_set_num(body, "max_output_tokens", (double)cfg->max_output_tokens);
    return body;
}

typedef struct {
    const Config *cfg;
    ModelReply *out;
    ProviderError *err;
    ProviderDeltaFn on_delta;
    void *delta_ud;
    SseState sse;
    Json **done;           /* 输出条目，来源 response.output_item.done */
    int *done_idx;
    int ndone;
    int cap_done;
    Json *final_response;
    int completed;
    int failed;
    StrBuf delta_text;
    StrBuf reasoning_buf;
    double t0;
} ResponsesStream;

static void responses_done_add(ResponsesStream *st, Json *item, int has_index, int index) {
    if (has_index) {
        for (int i = 0; i < st->ndone; i++) {
            if (st->done_idx[i] == index) {
                j_free(st->done[i]);
                st->done[i] = j_dup(item);
                return;
            }
        }
    }
    if (st->ndone == st->cap_done) {
        st->cap_done = st->cap_done ? st->cap_done * 2 : 8;
        st->done = xrealloc(st->done, (size_t)st->cap_done * sizeof(Json *));
        st->done_idx = xrealloc(st->done_idx, (size_t)st->cap_done * sizeof(int));
    }
    st->done_idx[st->ndone] = has_index ? index : 1000000 + st->ndone;
    st->done[st->ndone] = j_dup(item);
    st->ndone++;
}

static void responses_sse_event(void *ud, const char *event, const char *data) {
    ResponsesStream *st = ud;
    if (!data || !*data) return;
    if (strcmp(data, "[DONE]") == 0) return;
    Json *d = j_parse(data, strlen(data), NULL);
    if (!d) return;
    if (d->type != J_OBJ) {
        j_free(d);
        return;
    }
    const char *kind = j_get_str(d, "type");
    if (!kind) kind = event ? event : "";
    if (st->out && st->out->first_token_s < 0 &&
        (strcmp(kind, "response.output_item.done") == 0 ||
         strcmp(kind, "response.output_text.delta") == 0 ||
         strcmp(kind, "response.reasoning_text.delta") == 0 ||
         strcmp(kind, "response.reasoning_summary_text.delta") == 0 ||
         strcmp(kind, "response.reasoning_text.done") == 0 ||
         strcmp(kind, "response.reasoning_summary_text.done") == 0)) {
        st->out->first_token_s = mono_now() - st->t0;
    }
    if (strcmp(kind, "response.output_item.done") == 0) {
        Json *item = j_get(d, "item");
        if (item && item->type == J_OBJ) {
            Json *idx = j_get(d, "output_index");
            int has_index = idx && idx->type == J_NUM;
            int index = has_index ? (int)idx->u.num : -1;
            responses_done_add(st, item, has_index, index);
        }
    } else if (strcmp(kind, "response.completed") == 0 || strcmp(kind, "response.incomplete") == 0) {
        Json *resp = j_get(d, "response");
        if (resp && resp->type == J_OBJ) {
            j_free(st->final_response);
            st->final_response = j_dup(resp);
        }
        st->completed = 1;
    } else if (strcmp(kind, "response.failed") == 0) {
        Json *resp = j_get(d, "response");
        Json *err = resp ? j_get(resp, "error") : NULL;
        if (!err) err = j_get(d, "error");
        char *errjson = NULL;
        if (err && err->type == J_OBJ) {
            Json *wrap = j_obj();
            j_obj_set(wrap, "error", j_dup(err));
            errjson = j_stringify_compact(wrap);
            j_free(wrap);
        } else {
            errjson = xstrdup(data);
        }
        free(st->err->body);
        free(st->err->code);
        st->err->body = errjson;
        st->err->code = provider_error_code(errjson);
        st->err->status = 200;
        st->err->stream_failure = 1;
        st->failed = 1;
    } else if (strcmp(kind, "error") == 0) {
        free(st->err->body);
        free(st->err->code);
        st->err->body = xstrdup(data);
        st->err->code = provider_error_code(data);
        if (!st->err->code) {
            const char *c = j_get_str(d, "code");
            if (c) st->err->code = xstrdup(c);
        }
        st->err->status = 200;
        st->err->stream_failure = 1;
        st->failed = 1;
    } else if (strcmp(kind, "response.output_text.delta") == 0) {
        const char *delta = j_get_str(d, "delta");
        if (delta && *delta) {
            sb_add(&st->delta_text, delta);
            if (st->on_delta) st->on_delta("text", delta, st->delta_ud);
        }
    } else if (strcmp(kind, "response.reasoning_text.delta") == 0 ||
               strcmp(kind, "response.reasoning_summary_text.delta") == 0) {
        const char *delta = j_get_str(d, "delta");
        if (delta && *delta) {
            sb_add(&st->reasoning_buf, delta);
            if (st->on_delta) st->on_delta("reasoning", delta, st->delta_ud);
        }
    } else if ((strcmp(kind, "response.reasoning_text.done") == 0 ||
                strcmp(kind, "response.reasoning_summary_text.done") == 0) &&
               st->reasoning_buf.len == 0) {
        const char *text = j_get_str(d, "text");
        if (text && *text) {
            sb_add(&st->reasoning_buf, text);
            if (st->on_delta) st->on_delta("reasoning", text, st->delta_ud);
        }
    }
    j_free(d);
}

static void responses_parse_usage(const Json *usage, ModelReply *out) {
    if (!usage || usage->type != J_OBJ) return;
    out->input_tokens = (long)j_get_num(usage, "input_tokens", (double)out->input_tokens);
    Json *det = j_get(usage, "input_tokens_details");
    if (det && det->type == J_OBJ) {
        out->cached_tokens = (long)j_get_num(det, "cached_tokens", (double)out->cached_tokens);
        out->cache_write_tokens = (long)j_get_num(det, "cache_write_tokens", (double)out->cache_write_tokens);
    }
    out->output_tokens = (long)j_get_num(usage, "output_tokens", (double)out->output_tokens);
    Json *odet = j_get(usage, "output_tokens_details");
    if (odet && odet->type == J_OBJ) {
        out->reasoning_tokens = (long)j_get_num(odet, "reasoning_tokens", (double)out->reasoning_tokens);
    }
    Json *cu = j_get(usage, "cost_usd");
    if (cu && cu->type == J_NUM) {
        out->has_reported_cost = 1;
        out->reported_cost = cu->u.num;
    }
    Json *bk = j_get(usage, "byok_cost_usd");
    if (bk && bk->type == J_NUM) {
        out->byok = 1;
        out->byok_cost = bk->u.num;
        out->has_reported_cost = 1;
        out->reported_cost = bk->u.num;
    }
}

static void responses_consume(const Json *response, const Config *cfg, ModelReply *out) {
    const Json *output = j_get(response, "output");
    const char *status = j_get_str(response, "status");
    if (status) {
        free(out->status);
        out->status = xstrdup(status);
    }
    Json *inc = j_get(response, "incomplete_details");
    if (inc && inc->type == J_OBJ) {
        const char *reason = j_get_str(inc, "reason");
        if (reason) {
            free(out->incomplete_reason);
            out->incomplete_reason = xstrdup(reason);
        }
    }
    const char *model = j_get_str(response, "model");
    if (model) {
        free(out->model);
        out->model = xstrdup(model);
    }
    Json *xt = j_get(response, "input_transformations");
    if (xt && xt->type == J_ARR && j_len(xt) > 0) {
        j_free(out->input_transformations);
        out->input_transformations = j_dup(xt);
    }
    Json *refusal = j_get(response, "refusal");
    if (refusal && refusal->type == J_OBJ) {
        out->refused = 1;
        const char *cat = j_get_str(refusal, "category");
        if (cat) {
            free(out->refusal_category);
            out->refusal_category = xstrdup(cat);
        }
    }
    responses_parse_usage(j_get(response, "usage"), out);
    StrBuf text;
    sb_init(&text);
    if (output && output->type == J_ARR) {
        for (size_t i = 0; i < output->u.arr.len; i++) {
            Json *it = output->u.arr.items[i];
            if (!it || it->type != J_OBJ) continue;
            const char *t = j_get_str(it, "type");
            const char *role = j_get_str(it, "role");
            if (t && strcmp(t, "reasoning") == 0) {
                const char *enc = j_get_str(it, "encrypted_content");
                if (!out->reasoning_text || !*out->reasoning_text) {
                    char *rt = reasoning_content_text(j_get(it, "content"));
                    if (rt && *rt) {
                        free(out->reasoning_text);
                        out->reasoning_text = rt;
                    } else {
                        free(rt);
                    }
                }
                if (cfg->keep_reasoning_items && (enc || reasoning_has_plain_content(it))) {
                    Json *cp = j_obj();
                    static const char *keys[] = {"type", "id", "summary", "encrypted_content", "content", NULL};
                    for (int k = 0; keys[k]; k++) {
                        Json *v = j_get(it, keys[k]);
                        if (v) j_obj_set(cp, keys[k], j_dup(v));
                    }
                    j_arr_push(out->append_items, cp);
                }
            } else if (t && strcmp(t, "message") == 0) {
                if (role && strcmp(role, "user") == 0) {
                    j_arr_push(out->append_items, j_dup(it));
                    continue;
                }
                Json *msg = j_obj();
                j_obj_set_str(msg, "type", "message");
                j_obj_set_str(msg, "role", role ? role : "assistant");
                if (j_get_str(it, "id")) j_obj_set_str(msg, "id", j_get_str(it, "id"));
                Json *content = j_get(it, "content");
                j_obj_set(msg, "content", content ? j_dup(content) : j_arr());
                const char *phase = j_get_str(it, "phase");
                if (phase && *phase) j_obj_set_str(msg, "phase", phase);
                j_arr_push(out->append_items, msg);
                if (content && content->type == J_ARR) {
                    for (size_t j = 0; j < content->u.arr.len; j++) {
                        Json *part = content->u.arr.items[j];
                        if (!part || part->type != J_OBJ) continue;
                        const char *pt = j_get_str(part, "type");
                        if (pt && strcmp(pt, "refusal") == 0) out->refused = 1;
                        const char *s = j_get_str(part, "text");
                        if (s && pt && (strcmp(pt, "output_text") == 0 || strcmp(pt, "text") == 0)) sb_add(&text, s);
                    }
                } else if (content && content->type == J_STR) {
                    sb_add(&text, content->u.str);
                }
            } else if (t && strcmp(t, "function_call") == 0) {
                const char *name = j_get_str(it, "name");
                if (!name || !*name) continue;
                const char *call_id = j_get_str(it, "call_id");
                char *gen_id = NULL;
                if (!call_id || !*call_id) {
                    char rnd[13];
                    random_hex(rnd, 6);
                    gen_id = xasprintf("call_%d_%s", out->ncalls + 1, rnd);
                    call_id = gen_id;
                }
                Json *cp = j_obj();
                j_obj_set_str(cp, "type", "function_call");
                Json *idv = j_get(it, "id");
                if (idv && idv->type == J_STR) j_obj_set_str(cp, "id", idv->u.str);
                j_obj_set_str(cp, "call_id", call_id);
                j_obj_set_str(cp, "name", name);
                const char *args = j_get_str(it, "arguments");
                j_obj_set_str(cp, "arguments", args && *args ? args : "{}");
                j_arr_push(out->append_items, cp);
                add_call(out, call_id, name, args, NULL);
                free(gen_id);
            } else {
                j_arr_push(out->append_items, j_dup(it));
            }
        }
    }
    free(out->reply);
    out->reply = sb_detach(&text);
}

static size_t responses_stream_chunk(const char *data, size_t len, void *ud) {
    ResponsesStream *st = ud;
    sse_feed(&st->sse, data, len, responses_sse_event, st);
    return len;
}

static int responses_send(const Config *cfg, const char *prompt, const Json *items, const Json *tools,
                          const char *session_id, const char *token, ProviderDeltaFn on_delta, void *delta_ud,
                          ModelReply *out, ProviderError *err) {
    Json *body = responses_body(cfg, prompt, items, tools, session_id);
    char *payload = j_stringify_compact(body);
    j_free(body);
    char *base = xstrdup(cfg->api_base ? cfg->api_base : provider_default_api_base(SL_PROVIDER_RESPONSES));
    size_t bl = strlen(base);
    while (bl > 0 && base[bl - 1] == '/') base[--bl] = '\0';
    char *url = xasprintf("%s/responses", base);
    free(base);
    char *auth = token ? xasprintf("Authorization: Bearer %s", token) : NULL;
    char *sessh = NULL;
    if (!provider_responses_deepseek_compat(cfg) && cfg->prompt_cache_key && session_id) {
        char *uuid = uuid_dashed_from_hex(session_id);
        sessh = xasprintf("session_id: %s", uuid);
        free(uuid);
    }
    const char *headers[4];
    int nh = 0;
    headers[nh++] = "Content-Type: application/json";
    if (auth) headers[nh++] = auth;
    if (sessh) headers[nh++] = sessh;
    headers[nh] = NULL;
    double t0 = mono_now();
    HttpResult hr;
    ResponsesStream st;
    memset(&st, 0, sizeof(st));
    st.cfg = cfg;
    st.out = out;
    st.err = err;
    st.on_delta = on_delta;
    st.delta_ud = delta_ud;
    st.t0 = t0;
    sb_init(&st.delta_text);
    sb_init(&st.reasoning_buf);
    int streaming = cfg->stream ? 1 : 0;
    if (streaming) sse_init(&st.sse);
    long idle = cfg->stream_idle_timeout_ms > 0 ? (cfg->stream_idle_timeout_ms + 999) / 1000 : 300;
    int rc = trace_http_post(cfg, url, headers, payload, SL_NAME "/" SL_VERSION, idle,
                             streaming ? responses_stream_chunk : NULL, streaming ? &st : NULL, &hr);
    out->latency_s = mono_now() - t0;
    int ret = -1;
    if (rc != 0) {
        error_set(err, 0, "", hr.error);
        err->network = 1;
        err->aborted = hr.aborted;
        err->timed_out = hr.timed_out;
        if (hr.aborted) err->message = xstrdup("cancelled");
        goto cleanup;
    }
    if (hr.status < 200 || hr.status >= 300) {
        error_set(err, hr.status, hr.body ? hr.body : "", NULL);
        if (hr.retry_after >= 0) err->retry_after = hr.retry_after;
        goto cleanup;
    }
    if (streaming) {
        sse_finish(&st.sse, responses_sse_event, &st);
        if (st.failed) {
            error_apply_body_retry(err);
            goto cleanup;
        }
        if (!st.completed) {
            error_set(err, 0, "", "the stream ended before response.completed");
            err->interrupted = 1;
            goto cleanup;
        }
        Json *resp = st.final_response;
        if (!resp) {
            error_set(err, 0, "", "the API returned an empty response");
            err->interrupted = 1;
            goto cleanup;
        }
        if (st.ndone > 0) {
            /* 按 output_index 排序后替换 output（done 事件里是完整条目）。 */
            for (int i = 0; i < st.ndone; i++) {
                for (int j = i + 1; j < st.ndone; j++) {
                    if (st.done_idx[j] < st.done_idx[i]) {
                        int ti = st.done_idx[i]; st.done_idx[i] = st.done_idx[j]; st.done_idx[j] = ti;
                        Json *tj = st.done[i]; st.done[i] = st.done[j]; st.done[j] = tj;
                    }
                }
            }
            Json *arr = j_arr();
            for (int i = 0; i < st.ndone; i++) j_arr_push(arr, j_dup(st.done[i]));
            j_obj_set(resp, "output", arr);
        }
        responses_consume(resp, cfg, out);
        if (st.reasoning_buf.len > 0) {
            free(out->reasoning_text);
            out->reasoning_text = sb_detach(&st.reasoning_buf);
        }
        ret = 0;
        goto cleanup;
    }
    /* 非流式：直接是 response 对象 */
    {
        Json *resp = hr.body ? j_parse(hr.body, hr.body_len, NULL) : NULL;
        if (!resp || resp->type != J_OBJ) {
            error_set(err, 0, "", "the API returned a response that could not be parsed");
            err->interrupted = 1;
            j_free(resp);
            goto cleanup;
        }
        if (j_get(resp, "error")) {
            error_set(err, 200, hr.body, NULL);
            err->stream_failure = 1;
            j_free(resp);
            goto cleanup;
        }
        const char *status = j_get_str(resp, "status");
        if (!status || (strcmp(status, "completed") != 0 && strcmp(status, "incomplete") != 0)) {
            error_set(err, 0, "", "the API returned an unfinished response");
            err->interrupted = 1;
            j_free(resp);
            goto cleanup;
        }
        responses_consume(resp, cfg, out);
        j_free(resp);
        ret = 0;
    }
cleanup:
    if (streaming) sse_free(&st.sse);
    for (int i = 0; i < st.ndone; i++) j_free(st.done[i]);
    free(st.done);
    free(st.done_idx);
    j_free(st.final_response);
    sb_free(&st.delta_text);
    sb_free(&st.reasoning_buf);
    http_result_free(&hr);
    free(url);
    free(auth);
    free(sessh);
    free(payload);
    return ret;
}

/* ------------------------------------------------------------------ Chat Completions */

static void model_slug_lower(const char *model, char *out, size_t n) {
    const char *s = model ? model : "";
    const char *slash = strrchr(s, '/');
    if (slash) s = slash + 1;
    size_t i = 0;
    while (*s && *s != '@' && *s != ':' && i + 1 < n) {
        out[i++] = (char)tolower((unsigned char)*s++);
    }
    out[i] = '\0';
}

static int chat_expects_reasoning_back(const Config *cfg, const char *host, const char *slug) {
    const char *setting = cfg->send_reasoning ? cfg->send_reasoning : "auto";
    if (strcmp(setting, "true") == 0 || strcmp(setting, "on") == 0 || strcmp(setting, "always") == 0 || strcmp(setting, "1") == 0) return 1;
    if (strcmp(setting, "false") == 0 || strcmp(setting, "off") == 0 || strcmp(setting, "never") == 0 || strcmp(setting, "0") == 0) return 0;
    static const char *hosts[] = {"deepseek.com", "moonshot.ai", "moonshot.cn", "kimi.ai", "kimi.com", "bigmodel.cn", "z.ai",
                                  "minimax.io", "minimax.cn", "minimaxi.com", "aliyuncs.com", "qwencloud.com", NULL};
    for (int i = 0; hosts[i]; i++) if (host_ends_with(host, hosts[i])) return 1;
    if (regex_search("^(deepseek-(reasoner|r[0-9]|v3\\.2|v[4-9]|flash)|kimi-k[2-9]|glm-(4\\.[5-9]|[5-9])|"
                     "minimax-m[2-9]|qwen[3-9]|qwq)", slug, 1)) return 1;
    return 0;
}

static int chat_fill_empty_reasoning(const Config *cfg, const char *host, const char *slug) {
    (void)cfg;
    static const char *hosts[] = {"deepseek.com", "moonshot.ai", "moonshot.cn", "kimi.ai", "kimi.com", "bigmodel.cn", "z.ai", NULL};
    for (int i = 0; hosts[i]; i++) if (host_ends_with(host, hosts[i])) return 1;
    return regex_search("^(deepseek-(reasoner|r[0-9]|v[4-9])|kimi-k[2-9]|glm-)", slug, 1);
}

static char *part_image_url_value(const Json *part) {
    if (!part || part->type != J_OBJ) return NULL;
    const char *t = j_get_str(part, "type");
    if (!t) return NULL;
    if (strcmp(t, "image_url") == 0 || strcmp(t, "input_image") == 0) {
        Json *raw = j_get(part, "image_url");
        if (raw && raw->type == J_STR) return xstrdup(raw->u.str);
        if (raw && raw->type == J_OBJ) {
            const char *u = j_get_str(raw, "url");
            if (u) return xstrdup(u);
        }
        return NULL;
    }
    if (strcmp(t, "image") == 0) {
        Json *src = j_get(part, "source");
        if (src && src->type == J_OBJ) {
            const char *st = j_get_str(src, "type");
            const char *u = j_get_str(src, "url");
            if (st && strcmp(st, "url") == 0 && u) return xstrdup(u);
            const char *mt = j_get_str(src, "media_type");
            const char *data = j_get_str(src, "data");
            if (st && strcmp(st, "base64") == 0 && mt && data) return xasprintf("data:%s;base64,%s", mt, data);
        }
    }
    return NULL;
}

/* 把规范 content 转成 Chat 的 content：无图片时是字符串，有图片时是 parts 数组。 */
static Json *chat_content_from_canonical(const Json *content) {
    if (!content) return j_str("");
    if (content->type == J_STR) return j_str(content->u.str);
    if (content->type != J_ARR) return j_str("");
    int has_image = 0;
    for (size_t i = 0; i < content->u.arr.len; i++) {
        Json *p = content->u.arr.items[i];
        if (p && p->type == J_OBJ) {
            const char *t = j_get_str(p, "type");
            if (t && (strcmp(t, "input_image") == 0 || strcmp(t, "image_url") == 0 || strcmp(t, "image") == 0)) has_image = 1;
        }
    }
    if (!has_image) {
        char *plain = content_plain(content);
        Json *out = j_str(plain);
        free(plain);
        return out;
    }
    Json *parts = j_arr();
    for (size_t i = 0; i < content->u.arr.len; i++) {
        Json *p = content->u.arr.items[i];
        if (!p || p->type != J_OBJ) continue;
        const char *t = j_get_str(p, "type");
        if (!t) continue;
        if (strcmp(t, "input_text") == 0 || strcmp(t, "output_text") == 0 || strcmp(t, "text") == 0) {
            const char *s = j_get_str(p, "text");
            if (s) {
                Json *o = j_obj();
                j_obj_set_str(o, "type", "text");
                j_obj_set_str(o, "text", s);
                j_arr_push(parts, o);
            }
        } else if (strcmp(t, "input_image") == 0 || strcmp(t, "image_url") == 0 || strcmp(t, "image") == 0) {
            char *url = part_image_url_value(p);
            if (url) {
                Json *o = j_obj();
                j_obj_set_str(o, "type", "image_url");
                Json *iu = j_obj();
                j_obj_set_str(iu, "url", url);
                j_obj_set(o, "image_url", iu);
                j_arr_push(parts, o);
                free(url);
            }
        } else if (strcmp(t, "refusal") == 0) {
            const char *r = j_get_str(p, "refusal");
            if (r) {
                Json *o = j_obj();
                j_obj_set_str(o, "type", "text");
                j_obj_set_str(o, "text", r);
                j_arr_push(parts, o);
            }
        }
    }
    return parts;
}

static int message_has_tool_calls(const Json *msg) {
    if (!msg || msg->type != J_OBJ) return 0;
    const char *role = j_get_str(msg, "role");
    if (!role || strcmp(role, "assistant") != 0) return 0;
    Json *tc = j_get(msg, "tool_calls");
    return tc && tc->type == J_ARR && tc->u.arr.len > 0;
}

static Json *chat_messages_from_canonical(const char *prompt, const Json *items, const Config *cfg, const char *host, const char *slug) {
    Json *msgs = j_arr();
    Json *sys = j_obj();
    j_obj_set_str(sys, "role", "system");
    j_obj_set_str(sys, "content", prompt ? prompt : "");
    j_arr_push(msgs, sys);
    int send_reasoning = chat_expects_reasoning_back(cfg, host, slug);
    int fill_empty = chat_fill_empty_reasoning(cfg, host, slug);
    Json *last = sys;
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (!it || it->type != J_OBJ) continue;
        const char *t = j_get_str(it, "type");
        const char *role = j_get_str(it, "role");
        if (t && strcmp(t, "reasoning") == 0) continue;
        if (t && strcmp(t, "function_call") == 0) {
            const char *cid = j_get_str(it, "call_id");
            const char *name = j_get_str(it, "name");
            const char *args = j_get_str(it, "arguments");
            Json *tc = j_obj();
            j_obj_set_str(tc, "id", cid ? cid : "call_0");
            j_obj_set_str(tc, "type", "function");
            Json *fn = j_obj();
            j_obj_set_str(fn, "name", name ? name : "");
            j_obj_set_str(fn, "arguments", (args && *args) ? args : "{}");
            j_obj_set(tc, "function", fn);
            if (j_get_str(last, "role") && strcmp(j_get_str(last, "role"), "assistant") == 0) {
                Json *tcs = j_get(last, "tool_calls");
                if (!tcs || tcs->type != J_ARR) {
                    tcs = j_arr();
                    j_obj_set(last, "tool_calls", tcs);
                    if (!j_get(last, "content")) j_obj_set_str(last, "content", "");
                }
                j_arr_push(tcs, tc);
                if (send_reasoning && fill_empty && !j_get(last, "reasoning_content")) j_obj_set_str(last, "reasoning_content", "");
            } else {
                Json *m = j_obj();
                j_obj_set_str(m, "role", "assistant");
                j_obj_set_str(m, "content", "");
                Json *tcs = j_arr();
                j_arr_push(tcs, tc);
                j_obj_set(m, "tool_calls", tcs);
                j_arr_push(msgs, m);
                last = m;
            }
            continue;
        }
        if (t && strcmp(t, "function_call_output") == 0) {
            Json *m = j_obj();
            j_obj_set_str(m, "role", "tool");
            const char *cid = j_get_str(it, "call_id");
            j_obj_set_str(m, "tool_call_id", cid ? cid : "");
            Json *o = j_get(it, "output");
            if (o && o->type == J_STR) j_obj_set_str(m, "content", o->u.str);
            else {
                char *plain = content_plain(o);
                j_obj_set_str(m, "content", plain);
                free(plain);
            }
            j_arr_push(msgs, m);
            last = m;
            continue;
        }
        if (role && (strcmp(role, "developer") == 0 || strcmp(role, "system") == 0)) {
            char *plain = content_plain(j_get(it, "content"));
            Json *m = j_obj();
            j_obj_set_str(m, "role", "user");
            j_obj_set_str(m, "content", plain);
            free(plain);
            j_arr_push(msgs, m);
            last = m;
            continue;
        }
        if (role && strcmp(role, "user") == 0) {
            Json *m = j_obj();
            j_obj_set_str(m, "role", "user");
            j_obj_set(m, "content", chat_content_from_canonical(j_get(it, "content")));
            j_arr_push(msgs, m);
            last = m;
            continue;
        }
        if (role && strcmp(role, "assistant") == 0) {
            char *plain = content_plain(j_get(it, "content"));
            const char *rc = j_get_str(it, "reasoning_content");
            const char *lr = j_get_str(last, "role");
            if (plain[0] == '\0') {
                if (send_reasoning && rc && *rc) {
                    if (lr && strcmp(lr, "assistant") == 0) {
                        j_obj_set_str(last, "reasoning_content", rc);
                    } else {
                        Json *m = j_obj();
                        j_obj_set_str(m, "role", "assistant");
                        j_obj_set_str(m, "content", "");
                        j_obj_set_str(m, "reasoning_content", rc);
                        j_arr_push(msgs, m);
                        last = m;
                    }
                }
                free(plain);
                continue;
            }
            if (lr && strcmp(lr, "assistant") == 0 && !message_has_tool_calls(last)) {
                const char *prev = j_get_str(last, "content");
                char *merged = xasprintf("%s%s", prev ? prev : "", plain);
                j_obj_set_str(last, "content", merged);
                free(merged);
                if (send_reasoning && rc && *rc && !j_get(last, "reasoning_content")) j_obj_set_str(last, "reasoning_content", rc);
            } else {
                Json *m = j_obj();
                j_obj_set_str(m, "role", "assistant");
                j_obj_set_str(m, "content", plain);
                if (send_reasoning && rc && *rc) j_obj_set_str(m, "reasoning_content", rc);
                j_arr_push(msgs, m);
                last = m;
            }
            free(plain);
            continue;
        }
    }
    (void)send_reasoning;
    return msgs;
}

static Json *chat_tools_wire(const Json *tools) {
    Json *out = j_arr();
    for (size_t i = 0; i < j_len(tools); i++) {
        Json *t = j_arr_get(tools, i);
        if (!t || t->type != J_OBJ) continue;
        Json *w = j_obj();
        j_obj_set_str(w, "type", "function");
        Json *fn = j_obj();
        if (j_get_str(t, "name")) j_obj_set_str(fn, "name", j_get_str(t, "name"));
        if (j_get_str(t, "description")) j_obj_set_str(fn, "description", j_get_str(t, "description"));
        Json *params = j_get(t, "parameters");
        j_obj_set(fn, "parameters", params ? j_dup(params) : j_obj());
        j_obj_set(w, "function", fn);
        j_arr_push(out, w);
    }
    return out;
}

static void chat_effort_fields(Json *body, const char *effort, const char *host, const char *slug) {
    if (!effort || !*effort) return;
    if (strcmp(effort, "persistent") == 0) effort = "high";
    int off = strcmp(effort, "none") == 0 || strcmp(effort, "off") == 0;
    if (strstr(host, "openrouter.ai")) {
        Json *r = j_obj();
        j_obj_set_str(r, "effort", off ? "none" : effort);
        j_obj_set(r, "reasoning", r);
        return;
    }
    if (host_ends_with(host, ".mistral.ai") && starts_with(slug, "deepseek-v4")) {
        j_obj_set_str(body, "reasoning_effort", off ? "none" : effort);
        return;
    }
    if (host_is_domain(host, "deepseek.com") || starts_with(slug, "deepseek-reasoner") || starts_with(slug, "deepseek-v3.2") ||
        starts_with(slug, "deepseek-v4")) {
        Json *th = j_obj();
        j_obj_set_str(th, "type", off ? "disabled" : "enabled");
        j_obj_set(body, "thinking", th);
        if (!off && (starts_with(slug, "deepseek-v4") || starts_with(slug, "deepseek-flash"))) j_obj_set_str(body, "reasoning_effort", effort);
        return;
    }
    if (host_ends_with(host, "moonshot.ai") || host_ends_with(host, "moonshot.cn") || host_ends_with(host, "kimi.ai") ||
        host_ends_with(host, "kimi.com") || starts_with(slug, "kimi-k2") || starts_with(slug, "kimi-k3")) {
        if (starts_with(slug, "kimi-k3")) {
            if (!off) j_obj_set_str(body, "reasoning_effort", effort);
        } else if (starts_with(slug, "kimi-k2.7")) {
            Json *th = j_obj(); j_obj_set_str(th, "type", "enabled"); j_obj_set(body, "thinking", th);
        } else if (starts_with(slug, "kimi-k2.5") || starts_with(slug, "kimi-k2.6")) {
            Json *th = j_obj(); j_obj_set_str(th, "type", off ? "disabled" : "enabled"); j_obj_set(body, "thinking", th);
        }
        return;
    }
    if (host_ends_with(host, "bigmodel.cn") || host_ends_with(host, "z.ai") || starts_with(slug, "glm-4.5") ||
        starts_with(slug, "glm-4.6") || starts_with(slug, "glm-4.7") || starts_with(slug, "glm-5")) {
        Json *th = j_obj();
        if (regex_search("^glm-(5\\.[3-9]|[6-9])", slug, 0)) {
            j_obj_set_str(th, "type", "enabled");
            if (!off) j_obj_set_str(body, "reasoning_effort", effort);
        } else if (starts_with(slug, "glm-5.2") && !off) {
            j_obj_set_str(th, "type", "enabled");
            j_obj_set_str(body, "reasoning_effort", effort);
        } else {
            j_obj_set_str(th, "type", off ? "disabled" : "enabled");
        }
        j_obj_set(body, "thinking", th);
        return;
    }
    if (host_ends_with(host, "minimax.io") || host_ends_with(host, "minimax.cn") || host_ends_with(host, "minimaxi.com") ||
        starts_with(slug, "minimax-m2") || starts_with(slug, "minimax-m3")) {
        if (starts_with(slug, "minimax-m3.1")) {
            if (!off) j_obj_set_str(body, "reasoning_effort", effort);
        } else if (starts_with(slug, "minimax-m3")) {
            Json *th = j_obj(); j_obj_set_str(th, "type", off ? "disabled" : "adaptive"); j_obj_set(body, "thinking", th);
        }
        return;
    }
    if (host_ends_with(host, "aliyuncs.com") || host_ends_with(host, "qwencloud.com")) {
        j_obj_set_bool(body, "enable_thinking", off ? 0 : 1);
        if (!off && (starts_with(slug, "qwen3.8") || starts_with(slug, "qwen4"))) j_obj_set_str(body, "reasoning_effort", effort);
        return;
    }
    if (host_ends_with(host, "mistral.ai") || starts_with(slug, "mistral-large-4") || starts_with(slug, "mistral-medium-26") ||
        starts_with(slug, "mistral-medium-3")) {
        if (starts_with(slug, "mistral-large-4")) {
            if (!off) j_obj_set_str(body, "reasoning_effort", effort);
        } else if (starts_with(slug, "mistral-medium-26") || starts_with(slug, "mistral-medium-3")) {
            j_obj_set_str(body, "reasoning_effort", off ? "none" : effort);
        }
        return;
    }
    if (host_is_domain(host, "groq.com") && (starts_with(slug, "gpt-oss") || starts_with(slug, "qwen3"))) {
        if (!off || starts_with(slug, "qwen3")) j_obj_set_str(body, "reasoning_effort", off ? "none" : effort);
        return;
    }
    int google = host_is_domain(host, "generativelanguage.googleapis.com");
    if (google || starts_with(slug, "gemini-2.5") || starts_with(slug, "gemini-3") || starts_with(slug, "gemini-4") ||
        starts_with(slug, "o1") || starts_with(slug, "o3") || starts_with(slug, "o4") || starts_with(slug, "gpt-5") ||
        starts_with(slug, "gpt-6") || starts_with(slug, "grok-3-mini") || starts_with(slug, "grok-4") ||
        starts_with(slug, "qwen3") || starts_with(slug, "qwen4")) {
        if (off && google) return;
        j_obj_set_str(body, "reasoning_effort", effort);
    }
}

static Json *chat_build_body(const Config *cfg, const char *prompt, const Json *items, const Json *tools,
                             int include_stream_options, int streaming, const char *host, const char *slug) {
    char *model = deployment_name(cfg->model, cfg->accounts);
    Json *body = j_obj();
    j_obj_set_str(body, "model", model);
    free(model);
    j_obj_set(body, "messages", chat_messages_from_canonical(prompt, items, cfg, host, slug));
    j_obj_set(body, "tools", chat_tools_wire(tools));
    j_obj_set_bool(body, "stream", streaming);
    if (streaming && include_stream_options) {
        Json *so = j_obj();
        j_obj_set_bool(so, "include_usage", 1);
        j_obj_set(body, "stream_options", so);
    }
    if (cfg->max_output_tokens > 0) {
        const char *key = (starts_with(slug, "o1") || starts_with(slug, "o3") || starts_with(slug, "o4") ||
                           starts_with(slug, "gpt-5") || starts_with(slug, "gpt-6")) ? "max_completion_tokens" : "max_tokens";
        j_obj_set_num(body, key, (double)cfg->max_output_tokens);
    }
    if (!cfg->parallel_tool_calls) j_obj_set_bool(body, "parallel_tool_calls", 0);
    chat_effort_fields(body, cfg->reasoning_effort, host, slug);
    if (cfg->request_extra && cfg->request_extra->type == J_OBJ) {
        for (size_t i = 0; i < cfg->request_extra->u.obj.len; i++) {
            j_obj_set(body, cfg->request_extra->u.obj.mem[i].key, j_dup(cfg->request_extra->u.obj.mem[i].val));
        }
    }
    return body;
}

static void chat_parse_usage_obj(const Json *u, ModelReply *out) {
    if (!u || u->type != J_OBJ) return;
    out->input_tokens = (long)j_get_num(u, "prompt_tokens", 0);
    out->output_tokens = (long)j_get_num(u, "completion_tokens", 0);
    Json *det = j_get(u, "prompt_tokens_details");
    long cached = 0, written = 0;
    if (det && det->type == J_OBJ) {
        cached = (long)j_get_num(det, "cached_tokens", 0);
        written = (long)j_get_num(det, "cache_write_tokens", 0);
    }
    if (!cached) cached = (long)j_get_num(u, "prompt_cache_hit_tokens", 0);
    out->cached_tokens = cached;
    out->cache_write_tokens = written;
    Json *odet = j_get(u, "completion_tokens_details");
    if (odet && odet->type == J_OBJ) out->reasoning_tokens = (long)j_get_num(odet, "reasoning_tokens", 0);
    Json *cost = j_get(u, "cost");
    if (cost && cost->type == J_NUM) {
        out->has_reported_cost = 1;
        out->reported_cost = cost->u.num;
        if (j_get_bool(u, "is_byok", 0)) {
            Json *cd = j_get(u, "cost_details");
            Json *up = (cd && cd->type == J_OBJ) ? j_get(cd, "upstream_inference_cost") : NULL;
            if (up && up->type == J_NUM) {
                out->byok = 1;
                out->byok_cost = out->reported_cost + up->u.num;
                out->reported_cost = out->byok_cost;
            }
        }
    }
}

typedef struct {
    int has_index;
    int index;
    char *id;
    char *name;
    StrBuf args;
} ChatSlot;

typedef struct {
    const Config *cfg;
    ModelReply *out;
    ProviderError *err;
    ProviderDeltaFn on_delta;
    void *delta_ud;
    SseState sse;
    StrBuf content;
    StrBuf reasoning;
    ChatSlot *slots;
    int nslots;
    int cap_slots;
    int done;
    int has_finish;
    char *finish_reason;
    int refused;
    Json *raw_usage;
    int failed;
    char *model;
    double t0;
} ChatStream;

static int json_args_complete(const char *text) {
    if (!text || !*text) return 0;
    Json *j = j_parse(text, strlen(text), NULL);
    int ok = j && j->type == J_OBJ;
    j_free(j);
    return ok;
}

static int chat_new_slot(ChatStream *st, int has_index, int index, const char *id) {
    if (st->nslots == st->cap_slots) {
        st->cap_slots = st->cap_slots ? st->cap_slots * 2 : 4;
        st->slots = xrealloc(st->slots, (size_t)st->cap_slots * sizeof(ChatSlot));
    }
    ChatSlot *s = &st->slots[st->nslots];
    memset(s, 0, sizeof(*s));
    s->has_index = has_index;
    s->index = index;
    s->id = (id && *id) ? xstrdup(id) : NULL;
    s->name = xstrdup("");
    sb_init(&s->args);
    return st->nslots++;
}

static void chat_slot_add(ChatStream *st, const Json *tc) {
    if (!tc || tc->type != J_OBJ) return;
    Json *idx = j_get(tc, "index");
    int has_index = idx && idx->type == J_NUM;
    int index = has_index ? (int)idx->u.num : 0;
    const char *id = j_get_str(tc, "id");
    if (id && !*id) id = NULL;
    Json *fn = j_get(tc, "function");
    const char *name = (fn && fn->type == J_OBJ) ? j_get_str(fn, "name") : NULL;
    const char *args = (fn && fn->type == J_OBJ) ? j_get_str(fn, "arguments") : NULL;
    int chosen = -1;
    if (has_index) {
        for (int i = 0; i < st->nslots; i++) {
            if (st->slots[i].has_index && st->slots[i].index == index) {
                if (id && st->slots[i].id && strcmp(id, st->slots[i].id) != 0) {
                    /* 复用 index 的新 id：旧槽不再接收后续增量 */
                    st->slots[i].has_index = 0;
                    st->slots[i].index = -100000 - i;
                } else {
                    chosen = i;
                    if (id && !st->slots[i].id) st->slots[i].id = xstrdup(id);
                }
                break;
            }
        }
    }
    if (chosen < 0 && id) {
        for (int i = 0; i < st->nslots; i++) {
            if (st->slots[i].id && strcmp(st->slots[i].id, id) == 0) {
                chosen = i;
                if (has_index) { st->slots[i].has_index = 1; st->slots[i].index = index; }
                break;
            }
        }
    }
    if (chosen < 0 && !has_index) {
        if (st->nslots > 0) {
            ChatSlot *last = &st->slots[st->nslots - 1];
            if (!(name && *name && last->name[0] && json_args_complete(last->args.data ? last->args.data : ""))) {
                chosen = st->nslots - 1;
            }
        }
    }
    if (chosen < 0) chosen = chat_new_slot(st, has_index, index, id);
    ChatSlot *s = &st->slots[chosen];
    if (id && !s->id) s->id = xstrdup(id);
    if (name) {
        char *merged = xasprintf("%s%s", s->name, name);
        free(s->name);
        s->name = merged;
    }
    if (args) sb_add(&s->args, args);
}

static void chat_sse_event(void *ud, const char *event, const char *data) {
    (void)event;
    ChatStream *st = ud;
    if (!data || !*data) return;
    if (strcmp(data, "[DONE]") == 0) {
        st->done = 1;
        return;
    }
    Json *chunk = j_parse(data, strlen(data), NULL);
    if (!chunk) return;
    if (chunk->type != J_OBJ) {
        j_free(chunk);
        return;
    }
    Json *err = j_get(chunk, "error");
    if (err) {
        Json *wrap = j_obj();
        j_obj_set(wrap, "error", err->type == J_OBJ ? j_dup(err) : j_obj());
        if (err->type != J_OBJ) {
            if (err->type == J_STR) j_obj_set_str(j_get(wrap, "error"), "message", err->u.str);
        }
        char *body = j_stringify_compact(wrap);
        j_free(wrap);
        free(st->err->body);
        free(st->err->code);
        st->err->body = body;
        st->err->code = provider_error_code(body);
        st->err->status = 200;
        st->err->stream_failure = 1;
        st->failed = 1;
        j_free(chunk);
        return;
    }
    const char *model = j_get_str(chunk, "model");
    if (model) {
        free(st->model);
        st->model = xstrdup(model);
    }
    Json *usage = j_get(chunk, "usage");
    if (usage && usage->type == J_OBJ) {
        j_free(st->raw_usage);
        st->raw_usage = j_dup(usage);
    }
    Json *choices = j_get(chunk, "choices");
    if (choices && choices->type == J_ARR) {
        if (st->out && st->out->first_token_s < 0 && choices->u.arr.len > 0) {
            st->out->first_token_s = mono_now() - st->t0;
        }
        for (size_t i = 0; i < choices->u.arr.len; i++) {
            Json *ch = choices->u.arr.items[i];
            if (!ch || ch->type != J_OBJ) continue;
            Json *delta = j_get(ch, "delta");
            if (delta && delta->type == J_OBJ) {
                if (j_get_str(delta, "refusal")) st->refused = 1;
                const char *piece = j_get_str(delta, "reasoning_content");
                if (!piece) piece = j_get_str(delta, "reasoning");
                if (piece && *piece) {
                    sb_add(&st->reasoning, piece);
                    if (st->on_delta) st->on_delta("reasoning", piece, st->delta_ud);
                }
                const char *content = j_get_str(delta, "content");
                if (content && *content) {
                    sb_add(&st->content, content);
                    if (st->on_delta) st->on_delta("text", content, st->delta_ud);
                }
                Json *tcs = j_get(delta, "tool_calls");
                if (tcs && tcs->type == J_ARR) {
                    for (size_t j = 0; j < tcs->u.arr.len; j++) chat_slot_add(st, tcs->u.arr.items[j]);
                }
            }
            const char *finish = j_get_str(ch, "finish_reason");
            if (finish && *finish) {
                st->has_finish = 1;
                free(st->finish_reason);
                st->finish_reason = xstrdup(finish);
            }
        }
    }
    j_free(chunk);
}

/* 把累积的 Chat 助手消息转成规范条目与 ModelReply。assistant_text/reasoning 可为空。 */
static void chat_finish_reply(const Config *cfg, const char *assistant_text, const char *reasoning,
                              ChatSlot *slots, int nslots, const Json *raw_usage, const char *model,
                              const char *finish_reason, int refused_flag, ModelReply *out) {
    (void)cfg;
    const char *text = assistant_text ? assistant_text : "";
    const char *think = reasoning ? reasoning : "";
    free(out->reply);
    out->reply = xstrdup(text);
    if (think[0]) {
        free(out->reasoning_text);
        out->reasoning_text = xstrdup(think);
    }
    int ncalls = 0;
    for (int i = 0; i < nslots; i++) {
        if (slots[i].name && slots[i].name[0]) ncalls++;
    }
    if (text[0] || (think[0] && ncalls > 0) || (slots && nslots > 0 && text[0])) {
        Json *msg = j_obj();
        j_obj_set_str(msg, "type", "message");
        j_obj_set_str(msg, "role", "assistant");
        Json *content = j_arr();
        if (text[0]) j_arr_push(content, make_text_part("output_text", text));
        j_obj_set(msg, "content", content);
        if (think[0] && ncalls > 0) j_obj_set_str(msg, "reasoning_content", think);
        j_arr_push(out->append_items, msg);
    }
    int call_no = 0;
    for (int i = 0; i < nslots; i++) {
        ChatSlot *s = &slots[i];
        if (!s->name || !s->name[0]) continue;
        call_no++;
        char *gen_id = NULL;
        const char *cid = s->id;
        if (!cid || !*cid) {
            char rnd[13];
            random_hex(rnd, 6);
            gen_id = xasprintf("call_%d_%s", call_no, rnd);
            cid = gen_id;
        }
        const char *args = (s->args.data && s->args.len) ? s->args.data : "{}";
        Json *fc = j_obj();
        j_obj_set_str(fc, "type", "function_call");
        j_obj_set_str(fc, "call_id", cid);
        j_obj_set_str(fc, "name", s->name);
        j_obj_set_str(fc, "arguments", args);
        j_arr_push(out->append_items, fc);
        add_call(out, cid, s->name, args, NULL);
        free(gen_id);
    }
    chat_parse_usage_obj(raw_usage, out);
    if (model) {
        free(out->model);
        out->model = xstrdup(model);
    }
    if (finish_reason && strcmp(finish_reason, "length") == 0) {
        free(out->status);
        out->status = xstrdup("incomplete");
        free(out->incomplete_reason);
        out->incomplete_reason = xstrdup("length");
    }
    if (refused_flag || (finish_reason && strcmp(finish_reason, "content_filter") == 0)) out->refused = 1;
}

static void chat_stream_free(ChatStream *st) {
    sse_free(&st->sse);
    sb_free(&st->content);
    sb_free(&st->reasoning);
    for (int i = 0; i < st->nslots; i++) {
        free(st->slots[i].id);
        free(st->slots[i].name);
        sb_free(&st->slots[i].args);
    }
    free(st->slots);
    free(st->finish_reason);
    free(st->model);
    j_free(st->raw_usage);
}

static size_t chat_stream_chunk(const char *data, size_t len, void *ud) {
    ChatStream *st = ud;
    sse_feed(&st->sse, data, len, chat_sse_event, st);
    return len;
}

static void chat_consume_json(const Json *resp, ModelReply *out) {
    Json *choices = j_get(resp, "choices");
    Json *ch = (choices && choices->type == J_ARR) ? j_arr_get(choices, 0) : NULL;
    Json *msg = (ch && ch->type == J_OBJ) ? j_get(ch, "message") : NULL;
    const char *finish = (ch && ch->type == J_OBJ) ? j_get_str(ch, "finish_reason") : NULL;
    Json *content = msg ? j_get(msg, "content") : NULL;
    char *text = NULL;
    if (content && content->type == J_STR) text = xstrdup(content->u.str);
    else text = content_plain(content);
    const char *rc = msg ? j_get_str(msg, "reasoning_content") : NULL;
    if (!rc && msg) rc = j_get_str(msg, "reasoning");
    ChatStream tmp;
    memset(&tmp, 0, sizeof(tmp));
    Json *tcs = msg ? j_get(msg, "tool_calls") : NULL;
    if (tcs && tcs->type == J_ARR) {
        for (size_t i = 0; i < tcs->u.arr.len; i++) {
            Json *tc = tcs->u.arr.items[i];
            if (!tc || tc->type != J_OBJ) continue;
            const char *id = j_get_str(tc, "id");
            Json *fn = j_get(tc, "function");
            const char *name = (fn && fn->type == J_OBJ) ? j_get_str(fn, "name") : NULL;
            const char *args = (fn && fn->type == J_OBJ) ? j_get_str(fn, "arguments") : NULL;
            int s = chat_new_slot(&tmp, 1, (int)i, id);
            free(tmp.slots[s].name);
            tmp.slots[s].name = xstrdup(name ? name : "");
            if (args) sb_add(&tmp.slots[s].args, args);
        }
    }
    int refused = msg && j_get(msg, "refusal") != NULL;
    chat_finish_reply(NULL, text, rc, tmp.slots, tmp.nslots, j_get(resp, "usage"), j_get_str(resp, "model"),
                      finish, refused, out);
    for (int i = 0; i < tmp.nslots; i++) {
        free(tmp.slots[i].id);
        free(tmp.slots[i].name);
        sb_free(&tmp.slots[i].args);
    }
    free(tmp.slots);
    free(text);
}

static int chat_send(const Config *cfg, const char *prompt, const Json *items, const Json *tools,
                     const char *session_id, const char *token, ProviderDeltaFn on_delta, void *delta_ud,
                     ModelReply *out, ProviderError *err) {
    if (!cfg->api_base || !*cfg->api_base) {
        error_set(err, 400, "{\"error\":{\"message\":\"openai-chat needs api_base, e.g. https://openrouter.ai/api/v1\","
                            "\"type\":\"invalid_request_error\"}}", NULL);
        return -1;
    }
    char host[256], slug[256];
    url_host_lower(cfg->api_base, host, sizeof(host));
    model_slug_lower(cfg->model, slug, sizeof(slug));
    char *base = xstrdup(cfg->api_base);
    size_t bl = strlen(base);
    while (bl > 0 && base[bl - 1] == '/') base[--bl] = '\0';
    char *url = xasprintf("%s/chat/completions", base);
    free(base);
    char *auth = token ? xasprintf("Authorization: Bearer %s", token) : NULL;
    char *sessh = NULL;
    if (strstr(host, "openrouter.ai") && session_id) {
        char *uuid = uuid_dashed_from_hex(session_id);
        sessh = xasprintf("x-session-id: %s", uuid);
        free(uuid);
    }
    const char *headers[4];
    int nh = 0;
    headers[nh++] = "Content-Type: application/json";
    if (auth) headers[nh++] = auth;
    if (sessh) headers[nh++] = sessh;
    headers[nh] = NULL;
    int streaming = cfg->stream ? 1 : 0;
    int include_so = 1;
    int ret = -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        Json *body = chat_build_body(cfg, prompt, items, tools, include_so, streaming, host, slug);
        char *payload = j_stringify_compact(body);
        j_free(body);
        double t0 = mono_now();
        HttpResult hr;
        ChatStream st;
        memset(&st, 0, sizeof(st));
        st.cfg = cfg;
        st.out = out;
        st.err = err;
        st.on_delta = on_delta;
        st.delta_ud = delta_ud;
        st.t0 = t0;
        sb_init(&st.content);
        sb_init(&st.reasoning);
        if (streaming) sse_init(&st.sse);
        long idle = cfg->stream_idle_timeout_ms > 0 ? (cfg->stream_idle_timeout_ms + 999) / 1000 : 300;
        int rc = trace_http_post(cfg, url, headers, payload, SL_NAME "/" SL_VERSION, idle,
                                 streaming ? chat_stream_chunk : NULL, streaming ? &st : NULL, &hr);
        out->latency_s = mono_now() - t0;
        int retry_without_so = 0;
        if (rc != 0) {
            error_set(err, 0, "", hr.error);
            err->network = 1;
            err->aborted = hr.aborted;
            err->timed_out = hr.timed_out;
        } else if (hr.status < 200 || hr.status >= 300) {
            error_set(err, hr.status, hr.body ? hr.body : "", NULL);
            if (hr.retry_after >= 0) err->retry_after = hr.retry_after;
            if (attempt == 0 && streaming && include_so && hr.status == 400 && hr.body && strstr(hr.body, "stream_options")) {
                retry_without_so = 1;
            }
        } else if (streaming) {
            sse_finish(&st.sse, chat_sse_event, &st);
            if (st.failed) {
                error_apply_body_retry(err);
            } else if (!st.done && !st.has_finish) {
                error_set(err, 0, "", "the stream ended before its final chunk");
                err->interrupted = 1;
            } else {
                chat_finish_reply(cfg, st.content.data ? st.content.data : "", st.reasoning.data ? st.reasoning.data : "",
                                  st.slots, st.nslots, st.raw_usage, st.model, st.finish_reason, st.refused, out);
                ret = 0;
            }
        } else {
            Json *resp = hr.body ? j_parse(hr.body, hr.body_len, NULL) : NULL;
            if (!resp || resp->type != J_OBJ) {
                error_set(err, 0, "", "the API returned a response that could not be parsed");
                err->interrupted = 1;
            } else if (j_get(resp, "error")) {
                error_set(err, 200, hr.body, NULL);
                err->stream_failure = 1;
            } else {
                Json *choices = j_get(resp, "choices");
                Json *ch = (choices && choices->type == J_ARR) ? j_arr_get(choices, 0) : NULL;
                Json *msg = (ch && ch->type == J_OBJ) ? j_get(ch, "message") : NULL;
                const char *finish = (ch && ch->type == J_OBJ) ? j_get_str(ch, "finish_reason") : NULL;
                if (!msg || msg->type != J_OBJ || !finish) {
                    error_set(err, 0, "", "the API returned an unfinished response");
                    err->interrupted = 1;
                } else {
                    chat_consume_json(resp, out);
                    ret = 0;
                }
            }
            j_free(resp);
        }
        chat_stream_free(&st);
        http_result_free(&hr);
        free(payload);
        if (retry_without_so) {
            include_so = 0;
            continue;
        }
        break;
    }
    free(url);
    free(auth);
    free(sessh);
    return ret;
}

/* ------------------------------------------------------------------ Anthropic Messages */

typedef struct {
    char *orig;
    char *mapped;
} IdMap;

typedef struct {
    IdMap *items;
    int len;
    int cap;
} IdMapList;

static int anth_id_valid(const char *s) {
    size_t n = strlen(s);
    if (n < 1 || n > 64) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static const char *anth_tool_id(IdMapList *ids, const char *raw) {
    const char *s = raw ? raw : "";
    for (int i = 0; i < ids->len; i++) {
        if (strcmp(ids->items[i].orig, s) == 0) return ids->items[i].mapped;
    }
    char *mapped = NULL;
    int taken = 0;
    if (anth_id_valid(s)) {
        for (int i = 0; i < ids->len; i++) if (strcmp(ids->items[i].mapped, s) == 0) taken = 1;
    }
    if (anth_id_valid(s) && !taken) {
        mapped = xstrdup(s);
    } else {
        StrBuf stem;
        sb_init(&stem);
        for (const char *p = s; *p && stem.len < 48; p++) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '_' || c == '-') sb_addch(&stem, (char)c);
            else sb_addch(&stem, '_');
        }
        char *trimmed = trim_dup(stem.data ? stem.data : "");
        sb_free(&stem);
        /* trim 只去空白；再去掉首尾下划线 */
        char *a = trimmed;
        while (*a == '_') a++;
        size_t n = strlen(a);
        while (n > 0 && a[n - 1] == '_') a[--n] = '\0';
        if (!*a) { free(trimmed); a = xstrdup("call"); trimmed = a; }
        char hex[65];
        sha256_hex(s, strlen(s), hex);
        char cand[96];
        snprintf(cand, sizeof(cand), "%s_%.12s", a, hex);
        cand[64] = '\0';
        mapped = xstrdup(cand);
        free(trimmed);
        /* 避免与已有映射冲突 */
        while (1) {
            int clash = 0;
            for (int i = 0; i < ids->len; i++) if (strcmp(ids->items[i].mapped, mapped) == 0) clash = 1;
            if (!clash) break;
            char hex2[65];
            sha256_hex(mapped, strlen(mapped), hex2);
            char next[96];
            snprintf(next, sizeof(next), "%.51s_%.12s", mapped, hex2);
            free(mapped);
            mapped = xstrdup(next);
        }
    }
    if (ids->len == ids->cap) {
        ids->cap = ids->cap ? ids->cap * 2 : 8;
        ids->items = xrealloc(ids->items, (size_t)ids->cap * sizeof(IdMap));
    }
    ids->items[ids->len].orig = xstrdup(s);
    ids->items[ids->len].mapped = mapped;
    ids->len++;
    return mapped;
}

static void anth_ids_free(IdMapList *ids) {
    for (int i = 0; i < ids->len; i++) {
        free(ids->items[i].orig);
        free(ids->items[i].mapped);
    }
    free(ids->items);
}

/* blocks 所有权被交给 messages；连续同角色消息合并内容块。 */
static void anth_push(Json *msgs, const char *role, Json *blocks) {
    if (!blocks || blocks->type != J_ARR || blocks->u.arr.len == 0) {
        j_free(blocks);
        return;
    }
    Json *last = j_arr_get(msgs, j_len(msgs) > 0 ? j_len(msgs) - 1 : 0);
    if (last && j_len(msgs) > 0 && last->type == J_OBJ && j_get_str(last, "role") && strcmp(j_get_str(last, "role"), role) == 0) {
        Json *content = j_get(last, "content");
        if (content && content->type == J_ARR) {
            for (size_t i = 0; i < blocks->u.arr.len; i++) j_arr_push(content, blocks->u.arr.items[i]);
            blocks->u.arr.len = 0;
        }
        j_free(blocks);
        return;
    }
    Json *m = j_obj();
    j_obj_set_str(m, "role", role);
    j_obj_set(m, "content", blocks);
    j_arr_push(msgs, m);
}

static Json *anth_text_block(const char *text) {
    Json *b = j_obj();
    j_obj_set_str(b, "type", "text");
    j_obj_set_str(b, "text", text ? text : "");
    return b;
}

static Json *anth_blocks_from_content(const Json *content, int allow_images) {
    Json *blocks = j_arr();
    if (!content) return blocks;
    if (content->type == J_STR) {
        if (content->u.str[0]) j_arr_push(blocks, anth_text_block(content->u.str));
        return blocks;
    }
    if (content->type != J_ARR) return blocks;
    for (size_t i = 0; i < content->u.arr.len; i++) {
        Json *p = content->u.arr.items[i];
        if (!p || p->type != J_OBJ) continue;
        const char *t = j_get_str(p, "type");
        if (!t) continue;
        if (strcmp(t, "input_text") == 0 || strcmp(t, "output_text") == 0 || strcmp(t, "text") == 0) {
            const char *s = j_get_str(p, "text");
            if (s && *s) j_arr_push(blocks, anth_text_block(s));
        } else if (strcmp(t, "refusal") == 0) {
            const char *s = j_get_str(p, "refusal");
            if (s && *s) j_arr_push(blocks, anth_text_block(s));
        } else if (allow_images && (strcmp(t, "input_image") == 0 || strcmp(t, "image_url") == 0 || strcmp(t, "image") == 0)) {
            char *url = part_image_url_value(p);
            if (url && strncmp(url, "data:", 5) == 0) {
                const char *semi = strchr(url + 5, ';');
                const char *comma = strchr(url + 5, ',');
                if (semi && comma && strncmp(semi, ";base64,", 8) == 0) {
                    char *media = xstrndup(url + 5, (size_t)(semi - (url + 5)));
                    const char *data = comma + 1;
                    Json *b = j_obj();
                    j_obj_set_str(b, "type", "image");
                    Json *src = j_obj();
                    j_obj_set_str(src, "type", "base64");
                    j_obj_set_str(src, "media_type", media);
                    j_obj_set_str(src, "data", data);
                    j_obj_set(b, "source", src);
                    j_arr_push(blocks, b);
                    free(media);
                } else {
                    Json *b = j_obj();
                    j_obj_set_str(b, "type", "image");
                    Json *src = j_obj();
                    j_obj_set_str(src, "type", "url");
                    j_obj_set_str(src, "url", url);
                    j_obj_set(b, "source", src);
                    j_arr_push(blocks, b);
                }
            } else if (url) {
                Json *b = j_obj();
                j_obj_set_str(b, "type", "image");
                Json *src = j_obj();
                j_obj_set_str(src, "type", "url");
                j_obj_set_str(src, "url", url);
                j_obj_set(b, "source", src);
                j_arr_push(blocks, b);
            } else {
                j_arr_push(blocks, anth_text_block("[harness] image not sent: missing or invalid image URL or source."));
            }
            free(url);
        }
    }
    return blocks;
}

static Json *anth_messages_from_canonical(const Json *items) {
    Json *msgs = j_arr();
    IdMapList ids;
    memset(&ids, 0, sizeof(ids));
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (!it || it->type != J_OBJ) continue;
        const char *t = j_get_str(it, "type");
        const char *role = j_get_str(it, "role");
        if (t && strcmp(t, "reasoning") == 0) {
            Json *ath = j_get(it, "anthropic_thinking");
            if (ath && ath->type == J_ARR) {
                Json *blocks = j_arr();
                for (size_t k = 0; k < ath->u.arr.len; k++) {
                    Json *b = ath->u.arr.items[k];
                    if (!b || b->type != J_OBJ) continue;
                    const char *bt = j_get_str(b, "type");
                    if (bt && strcmp(bt, "thinking") == 0) {
                        const char *sig = j_get_str(b, "signature");
                        if (sig && *sig) {
                            Json *nb = j_obj();
                            j_obj_set_str(nb, "type", "thinking");
                            j_obj_set_str(nb, "thinking", j_get_str(b, "thinking") ? j_get_str(b, "thinking") : "");
                            j_obj_set_str(nb, "signature", sig);
                            j_arr_push(blocks, nb);
                        }
                    } else if (bt && strcmp(bt, "redacted_thinking") == 0) {
                        const char *data = j_get_str(b, "data");
                        if (data && *data) {
                            Json *nb = j_obj();
                            j_obj_set_str(nb, "type", "redacted_thinking");
                            j_obj_set_str(nb, "data", data);
                            j_arr_push(blocks, nb);
                        }
                    }
                }
                anth_push(msgs, "assistant", blocks);
            }
            continue;
        }
        if (t && strcmp(t, "function_call") == 0) {
            const char *cid = j_get_str(it, "call_id");
            const char *name = j_get_str(it, "name");
            const char *args = j_get_str(it, "arguments");
            Json *input = (args && *args) ? j_parse(args, strlen(args), NULL) : NULL;
            if (!input || input->type != J_OBJ) {
                j_free(input);
                input = j_obj();
            }
            Json *blocks = j_arr();
            Json *b = j_obj();
            j_obj_set_str(b, "type", "tool_use");
            j_obj_set_str(b, "id", anth_tool_id(&ids, cid));
            j_obj_set_str(b, "name", name ? name : "");
            j_obj_set(b, "input", input);
            j_arr_push(blocks, b);
            anth_push(msgs, "assistant", blocks);
            continue;
        }
        if (t && strcmp(t, "function_call_output") == 0) {
            const char *cid = j_get_str(it, "call_id");
            Json *o = j_get(it, "output");
            char *plain = NULL;
            if (o && o->type == J_STR) plain = xstrdup(o->u.str);
            else plain = content_plain(o);
            Json *blocks = j_arr();
            Json *b = j_obj();
            j_obj_set_str(b, "type", "tool_result");
            j_obj_set_str(b, "tool_use_id", anth_tool_id(&ids, cid));
            j_obj_set_str(b, "content", plain);
            j_arr_push(blocks, b);
            anth_push(msgs, "user", blocks);
            free(plain);
            continue;
        }
        if (role && (strcmp(role, "developer") == 0 || strcmp(role, "system") == 0)) {
            char *plain = content_plain(j_get(it, "content"));
            Json *blocks = j_arr();
            if (plain[0]) j_arr_push(blocks, anth_text_block(plain));
            anth_push(msgs, "user", blocks);
            free(plain);
            continue;
        }
        if (role && strcmp(role, "user") == 0) {
            anth_push(msgs, "user", anth_blocks_from_content(j_get(it, "content"), 1));
            continue;
        }
        if (role && strcmp(role, "assistant") == 0) {
            anth_push(msgs, "assistant", anth_blocks_from_content(j_get(it, "content"), 0));
            continue;
        }
    }
    anth_ids_free(&ids);
    return msgs;
}

static Json *anth_tools_wire(const Json *tools) {
    Json *out = j_arr();
    for (size_t i = 0; i < j_len(tools); i++) {
        Json *t = j_arr_get(tools, i);
        if (!t || t->type != J_OBJ) continue;
        Json *w = j_obj();
        if (j_get_str(t, "name")) j_obj_set_str(w, "name", j_get_str(t, "name"));
        if (j_get_str(t, "description")) j_obj_set_str(w, "description", j_get_str(t, "description"));
        Json *params = j_get(t, "parameters");
        j_obj_set(w, "input_schema", params ? j_dup(params) : j_obj());
        j_obj_set_bool(w, "eager_input_streaming", 1);
        j_arr_push(out, w);
    }
    return out;
}

static int anth_old_model(const char *model) {
    const char *name = claude_model_slice(model);
    static const char *old[] = {"claude-haiku-4-5", "claude-sonnet-4-5", "claude-opus-4-5", "claude-opus-4-1",
                                "claude-opus-4-0", "claude-sonnet-4-0", "claude-3", NULL};
    for (int i = 0; old[i]; i++) if (strncmp(name, old[i], strlen(old[i])) == 0) return 1;
    return 0;
}

static void anth_mark_cache_points(Json *msgs) {
    int marked = 0;
    size_t n = j_len(msgs);
    if (n < 2) return;
    /* 最后一个消息由顶层 automatic breakpoint 覆盖；在前面的最近消息上放最多 3 个显式断点。 */
    for (size_t i = n - 1; i > 0 && marked < 3; i--) {
        Json *m = j_arr_get(msgs, i - 1);
        if (!m || m->type != J_OBJ) continue;
        const char *role = j_get_str(m, "role");
        if (!role || (strcmp(role, "user") != 0 && strcmp(role, "assistant") != 0)) continue;
        Json *content = j_get(m, "content");
        if (!content || content->type != J_ARR || j_len(content) == 0) continue;
        Json *last = j_arr_get(content, j_len(content) - 1);
        if (!last || last->type != J_OBJ) continue;
        const char *lt = j_get_str(last, "type");
        if (lt && (strcmp(lt, "thinking") == 0 || strcmp(lt, "redacted_thinking") == 0)) continue;
        if (lt && strcmp(lt, "text") == 0) {
            const char *txt = j_get_str(last, "text");
            if (!txt || !*txt) continue;
        }
        if (j_get(last, "cache_control")) continue;
        Json *cc = j_obj();
        j_obj_set_str(cc, "type", "ephemeral");
        j_obj_set(last, "cache_control", cc);
        marked++;
    }
}

static Json *anth_build_body(const Config *cfg, const char *prompt, const Json *items, const Json *tools, int streaming) {
    Json *body = j_obj();
    char *model = deployment_name(cfg->model, cfg->accounts);
    j_obj_set_str(body, "model", model);
    free(model);
    int old_model = anth_old_model(cfg->model);
    long max_tokens = cfg->max_output_tokens > 0 ? cfg->max_output_tokens : (old_model ? 64000 : 128000);
    j_obj_set_num(body, "max_tokens", (double)max_tokens);
    j_obj_set_str(body, "system", prompt ? prompt : "");
    Json *msgs = anth_messages_from_canonical(items);
    anth_mark_cache_points(msgs);
    j_obj_set(body, "messages", msgs);
    j_obj_set(body, "tools", anth_tools_wire(tools));
    Json *top_cc = j_obj();
    j_obj_set_str(top_cc, "type", "ephemeral");
    j_obj_set(body, "cache_control", top_cc);
    const char *effort = cfg->reasoning_effort ? cfg->reasoning_effort : "medium";
    if (strcmp(effort, "persistent") == 0) effort = "high";
    if (!old_model) {
        int off = strcmp(effort, "none") == 0 || strcmp(effort, "off") == 0;
        Json *thinking = j_obj();
        if (off) {
            j_obj_set_str(thinking, "type", "disabled");
            j_obj_set(body, "thinking", thinking);
        } else {
            j_obj_set_str(thinking, "type", "adaptive");
            if (cfg->reasoning_summary && *cfg->reasoning_summary && strcmp(cfg->reasoning_summary, "none") != 0) {
                j_obj_set_str(thinking, "display", "summarized");
            }
            j_obj_set(body, "thinking", thinking);
            Json *oc = j_obj();
            j_obj_set_str(oc, "effort", effort);
            j_obj_set(body, "output_config", oc);
        }
    }
    if (!cfg->parallel_tool_calls) {
        Json *tc = j_obj();
        j_obj_set_str(tc, "type", "auto");
        j_obj_set_bool(tc, "disable_parallel_tool_use", 1);
        j_obj_set(body, "tool_choice", tc);
    }
    j_obj_set_bool(body, "stream", streaming);
    return body;
}

typedef struct {
    int index;
    char *type;
    StrBuf text;
    StrBuf thinking;
    StrBuf signature;
    StrBuf data;
    StrBuf partial_json;
    Json *initial_input;
    char *tool_id;
    char *tool_name;
} AnthBlock;

typedef struct {
    const Config *cfg;
    ModelReply *out;
    ProviderError *err;
    ProviderDeltaFn on_delta;
    void *delta_ud;
    SseState sse;
    AnthBlock *blocks;
    int nblocks;
    int cap_blocks;
    char *stop_reason;
    Json *stop_details;
    char *model;
    long in_input, in_cached, in_write, in_output;
    int stopped;
    int failed;
    int got_message_start;
    double t0;
} AnthStream;

static AnthBlock *anth_block_get(AnthStream *st, int index) {
    for (int i = 0; i < st->nblocks; i++) if (st->blocks[i].index == index) return &st->blocks[i];
    if (st->nblocks == st->cap_blocks) {
        st->cap_blocks = st->cap_blocks ? st->cap_blocks * 2 : 8;
        st->blocks = xrealloc(st->blocks, (size_t)st->cap_blocks * sizeof(AnthBlock));
    }
    AnthBlock *b = &st->blocks[st->nblocks++];
    memset(b, 0, sizeof(*b));
    b->index = index;
    b->type = xstrdup("");
    sb_init(&b->text);
    sb_init(&b->thinking);
    sb_init(&b->signature);
    sb_init(&b->data);
    sb_init(&b->partial_json);
    return b;
}

static void anth_update_usage(const Json *u, AnthStream *st) {
    if (!u || u->type != J_OBJ) return;
    if (j_get(u, "input_tokens")) st->in_input = (long)j_get_num(u, "input_tokens", (double)st->in_input);
    if (j_get(u, "cache_read_input_tokens")) st->in_cached = (long)j_get_num(u, "cache_read_input_tokens", (double)st->in_cached);
    if (j_get(u, "cache_creation_input_tokens")) st->in_write = (long)j_get_num(u, "cache_creation_input_tokens", (double)st->in_write);
    if (j_get(u, "output_tokens")) st->in_output = (long)j_get_num(u, "output_tokens", (double)st->in_output);
}

static void anth_sse_event(void *ud, const char *event, const char *data) {
    AnthStream *st = ud;
    if (!data || !*data) return;
    Json *d = j_parse(data, strlen(data), NULL);
    if (!d || d->type != J_OBJ) {
        j_free(d);
        return;
    }
    const char *kind = j_get_str(d, "type");
    if (!kind) kind = event ? event : "";
    if (st->out && st->out->first_token_s < 0 &&
        (strcmp(kind, "content_block_start") == 0 || strcmp(kind, "content_block_delta") == 0)) {
        st->out->first_token_s = mono_now() - st->t0;
    }
    if (strcmp(kind, "message_start") == 0) {
        st->got_message_start = 1;
        Json *msg = j_get(d, "message");
        if (msg && msg->type == J_OBJ) {
            const char *m = j_get_str(msg, "model");
            if (m) { free(st->model); st->model = xstrdup(m); }
            anth_update_usage(j_get(msg, "usage"), st);
        }
    } else if (strcmp(kind, "content_block_start") == 0) {
        int idx = (int)j_get_num(d, "index", 0);
        Json *cb = j_get(d, "content_block");
        AnthBlock *b = anth_block_get(st, idx);
        if (cb && cb->type == J_OBJ) {
            const char *bt = j_get_str(cb, "type");
            if (bt) { free(b->type); b->type = xstrdup(bt); }
            if (bt && strcmp(bt, "tool_use") == 0) {
                const char *id = j_get_str(cb, "id");
                const char *name = j_get_str(cb, "name");
                if (id) { free(b->tool_id); b->tool_id = xstrdup(id); }
                if (name) { free(b->tool_name); b->tool_name = xstrdup(name); }
                Json *inp = j_get(cb, "input");
                if (inp) { j_free(b->initial_input); b->initial_input = j_dup(inp); }
            } else if (bt && strcmp(bt, "text") == 0) {
                const char *init = j_get_str(cb, "text");
                if (init && *init) {
                    sb_add(&b->text, init);
                    if (st->on_delta) st->on_delta("text", init, st->delta_ud);
                }
            } else if (bt && strcmp(bt, "thinking") == 0) {
                const char *init = j_get_str(cb, "thinking");
                if (init && *init) {
                    sb_add(&b->thinking, init);
                    if (st->on_delta) st->on_delta("reasoning", init, st->delta_ud);
                }
            } else if (bt && strcmp(bt, "redacted_thinking") == 0) {
                const char *data_s = j_get_str(cb, "data");
                if (data_s) sb_add(&b->data, data_s);
            }
        }
    } else if (strcmp(kind, "content_block_delta") == 0) {
        int idx = (int)j_get_num(d, "index", 0);
        Json *delta = j_get(d, "delta");
        AnthBlock *b = anth_block_get(st, idx);
        if (delta && delta->type == J_OBJ) {
            const char *dt = j_get_str(delta, "type");
            if (dt && strcmp(dt, "text_delta") == 0) {
                const char *txt = j_get_str(delta, "text");
                if (txt) {
                    sb_add(&b->text, txt);
                    if (st->on_delta && *txt) st->on_delta("text", txt, st->delta_ud);
                }
            } else if (dt && strcmp(dt, "thinking_delta") == 0) {
                const char *txt = j_get_str(delta, "thinking");
                if (txt) {
                    sb_add(&b->thinking, txt);
                    if (st->on_delta && *txt) st->on_delta("reasoning", txt, st->delta_ud);
                }
            } else if (dt && strcmp(dt, "signature_delta") == 0) {
                const char *sig = j_get_str(delta, "signature");
                if (sig) sb_add(&b->signature, sig);
            } else if (dt && strcmp(dt, "input_json_delta") == 0) {
                const char *pj = j_get_str(delta, "partial_json");
                if (pj) sb_add(&b->partial_json, pj);
            }
        }
    } else if (strcmp(kind, "message_delta") == 0) {
        Json *delta = j_get(d, "delta");
        if (delta && delta->type == J_OBJ) {
            const char *sr = j_get_str(delta, "stop_reason");
            if (sr) { free(st->stop_reason); st->stop_reason = xstrdup(sr); }
            Json *sd = j_get(delta, "stop_details");
            if (!sd) sd = j_get(d, "stop_details");
            if (sd && sd->type == J_OBJ) { j_free(st->stop_details); st->stop_details = j_dup(sd); }
        }
        anth_update_usage(j_get(d, "usage"), st);
    } else if (strcmp(kind, "message_stop") == 0) {
        st->stopped = 1;
    } else if (strcmp(kind, "error") == 0) {
        Json *e = j_get(d, "error");
        Json *wrap = j_obj();
        if (e && e->type == J_OBJ) j_obj_set(wrap, "error", j_dup(e));
        else if (e && e->type == J_STR) {
            Json *eo = j_obj();
            j_obj_set_str(eo, "message", e->u.str);
            j_obj_set(wrap, "error", eo);
        } else j_obj_set(wrap, "error", j_obj());
        char *body = j_stringify_compact(wrap);
        j_free(wrap);
        free(st->err->body);
        free(st->err->code);
        st->err->body = body;
        st->err->code = provider_error_code(body);
        st->err->status = 200;
        st->err->stream_failure = 1;
        st->failed = 1;
    }
    j_free(d);
}

static void anth_consume(const Json *content, const char *stop_reason, const Json *stop_details, const Json *usage,
                         const char *model, ModelReply *out) {
    /* 按 index 顺序提取 blocks（数组本身已按到达顺序，通常就是 index 顺序）。 */
    Json *thinking_arr = j_arr();
    StrBuf thinking_text;
    sb_init(&thinking_text);
    StrBuf text;
    sb_init(&text);
    int cut = stop_reason && (strcmp(stop_reason, "max_tokens") == 0 || strcmp(stop_reason, "refusal") == 0 ||
                              strcmp(stop_reason, "model_context_window_exceeded") == 0);
    if (content && content->type == J_ARR) {
        for (size_t i = 0; i < content->u.arr.len; i++) {
            Json *b = content->u.arr.items[i];
            if (!b || b->type != J_OBJ) continue;
            const char *t = j_get_str(b, "type");
            if (!t) continue;
            if (strcmp(t, "thinking") == 0) {
                const char *th = j_get_str(b, "thinking");
                const char *sig = j_get_str(b, "signature");
                if (th) sb_add(&thinking_text, th);
                if (sig && *sig) {
                    Json *cp = j_obj();
                    j_obj_set_str(cp, "type", "thinking");
                    j_obj_set_str(cp, "thinking", th ? th : "");
                    j_obj_set_str(cp, "signature", sig);
                    j_arr_push(thinking_arr, cp);
                }
            } else if (strcmp(t, "redacted_thinking") == 0) {
                const char *data = j_get_str(b, "data");
                if (data && *data) {
                    Json *cp = j_obj();
                    j_obj_set_str(cp, "type", "redacted_thinking");
                    j_obj_set_str(cp, "data", data);
                    j_arr_push(thinking_arr, cp);
                }
            } else if (strcmp(t, "text") == 0) {
                const char *s = j_get_str(b, "text");
                if (s) sb_add(&text, s);
            }
        }
    }
    if (j_len(thinking_arr) > 0 || thinking_text.len > 0) {
        Json *rs = j_obj();
        j_obj_set_str(rs, "type", "reasoning");
        char rnd[25];
        random_hex(rnd, 12);
        char *rid = xasprintf("rs_%s", rnd);
        j_obj_set_str(rs, "id", rid);
        free(rid);
        Json *sum = j_arr();
        Json *sp = j_obj();
        j_obj_set_str(sp, "type", "summary_text");
        j_obj_set_str(sp, "text", thinking_text.data ? thinking_text.data : "");
        j_arr_push(sum, sp);
        j_obj_set(rs, "summary", sum);
        if (j_len(thinking_arr) > 0) j_obj_set(rs, "anthropic_thinking", thinking_arr);
        else j_free(thinking_arr);
        j_arr_push(out->append_items, rs);
    } else {
        j_free(thinking_arr);
    }
    if (text.len > 0) {
        Json *msg = j_obj();
        j_obj_set_str(msg, "type", "message");
        j_obj_set_str(msg, "role", "assistant");
        Json *c = j_arr();
        j_arr_push(c, make_text_part("output_text", text.data));
        j_obj_set(msg, "content", c);
        j_arr_push(out->append_items, msg);
    }
    free(out->reply);
    out->reply = sb_detach(&text);
    free(out->reasoning_text);
    out->reasoning_text = sb_detach(&thinking_text);
    if (content && content->type == J_ARR) {
        int call_no = 0;
        for (size_t i = 0; i < content->u.arr.len; i++) {
            Json *b = content->u.arr.items[i];
            if (!b || b->type != J_OBJ) continue;
            const char *t = j_get_str(b, "type");
            if (!t || strcmp(t, "tool_use") != 0) continue;
            const char *name = j_get_str(b, "name");
            if (!name || !*name) continue;
            call_no++;
            const char *id = j_get_str(b, "id");
            Json *inp = j_get(b, "input");
            char *args = inp ? j_stringify_compact(inp) : xstrdup("{}");
            char *gen = NULL;
            if (!id || !*id) {
                char rnd[13];
                random_hex(rnd, 6);
                gen = xasprintf("call_%d_%s", call_no, rnd);
                id = gen;
            }
            Json *fc = j_obj();
            j_obj_set_str(fc, "type", "function_call");
            j_obj_set_str(fc, "call_id", id);
            j_obj_set_str(fc, "name", name ? name : "");
            j_obj_set_str(fc, "arguments", args);
            j_arr_push(out->append_items, fc);
            add_call(out, id, name, args, cut ? "the response was cut off before this call was complete; it was not run" : NULL);
            free(args);
            free(gen);
        }
    }
    if (usage && usage->type == J_OBJ) {
        AnthStream tmp;
        memset(&tmp, 0, sizeof(tmp));
        anth_update_usage(usage, &tmp);
        out->input_tokens = tmp.in_input + tmp.in_cached + tmp.in_write;
        out->cached_tokens = tmp.in_cached;
        out->cache_write_tokens = tmp.in_write;
        out->output_tokens = tmp.in_output;
        out->reasoning_tokens = 0;
    }
    if (model) { free(out->model); out->model = xstrdup(model); }
    if (stop_reason && strcmp(stop_reason, "refusal") == 0) {
        out->refused = 1;
        if (stop_details && stop_details->type == J_OBJ) {
            const char *cat = j_get_str(stop_details, "category");
            if (cat) { free(out->refusal_category); out->refusal_category = xstrdup(cat); }
        }
    }
    if (stop_reason && (strcmp(stop_reason, "max_tokens") == 0 || strcmp(stop_reason, "model_context_window_exceeded") == 0)) {
        free(out->status);
        out->status = xstrdup("incomplete");
        free(out->incomplete_reason);
        out->incomplete_reason = xstrdup(stop_reason);
    }
}

static size_t anth_stream_chunk(const char *data, size_t len, void *ud) {
    AnthStream *st = ud;
    sse_feed(&st->sse, data, len, anth_sse_event, st);
    return len;
}

static void anth_stream_free(AnthStream *st) {
    sse_free(&st->sse);
    for (int i = 0; i < st->nblocks; i++) {
        AnthBlock *b = &st->blocks[i];
        free(b->type);
        sb_free(&b->text);
        sb_free(&b->thinking);
        sb_free(&b->signature);
        sb_free(&b->data);
        sb_free(&b->partial_json);
        j_free(b->initial_input);
        free(b->tool_id);
        free(b->tool_name);
    }
    free(st->blocks);
    free(st->stop_reason);
    j_free(st->stop_details);
    free(st->model);
}

static int anth_parse_input(const AnthBlock *b, Json **out_input) {
    const char *pj = b->partial_json.data;
    if (pj && *pj) {
        Json *parsed = j_parse(pj, strlen(pj), NULL);
        if (parsed && parsed->type == J_OBJ) {
            *out_input = parsed;
            return 0;
        }
        j_free(parsed);
    }
    if (b->initial_input && b->initial_input->type == J_OBJ) {
        *out_input = j_dup(b->initial_input);
        return 0;
    }
    *out_input = j_obj();
    return 0;
}

static int anth_send(Config *cfg, const char *prompt, const Json *items, const Json *tools,
                     const char *session_id, const char *token, ProviderDeltaFn on_delta, void *delta_ud,
                     ModelReply *out, ProviderError *err) {
    (void)session_id;
    if (!token || !*token) {
        const char *env = config_key_env(cfg);
        char *msg = env ? xasprintf("set %s", env) : xstrdup("name the variable that holds the key for this address (\"api_key_env\")");
        Json *eo = j_obj();
        j_obj_set_str(eo, "type", "authentication_error");
        j_obj_set_str(eo, "message", msg);
        Json *wrap = j_obj();
        j_obj_set(wrap, "error", eo);
        char *body = j_stringify_compact(wrap);
        error_set(err, 401, body, NULL);
        free(body);
        free(msg);
        return -1;
    }
    int google = cfg->auth && strcmp(cfg->auth, "google") == 0;
    int streaming = cfg->stream ? 1 : 0;
    Json *body = anth_build_body(cfg, prompt, items, tools, streaming);
    char *base = xstrdup(cfg->api_base && *cfg->api_base ? cfg->api_base : provider_default_api_base(SL_PROVIDER_ANTHROPIC));
    size_t bl = strlen(base);
    while (bl > 0 && base[bl - 1] == '/') base[--bl] = '\0';
    char *url = NULL;
    char *xkey = NULL;
    const char *headers[5];
    int nh = 0;
    if (google) {
        j_obj_del(body, "model");
        j_obj_set_str(body, "anthropic_version", "vertex-2023-10-16");
        const char *m = cfg->model ? cfg->model : "";
        url = xasprintf("%s/publishers/anthropic/models/%s:%s", base, m,
                        streaming ? "streamRawPredict" : "rawPredict");
        xkey = xasprintf("Authorization: Bearer %s", token);
        headers[nh++] = "Content-Type: application/json";
        headers[nh++] = xkey;
        headers[nh] = NULL;
    } else {
        url = xasprintf("%s/v1/messages", base);
        xkey = xasprintf("x-api-key: %s", token);
        headers[nh++] = "Content-Type: application/json";
        headers[nh++] = xkey;
        headers[nh++] = "anthropic-version: 2023-06-01";
        headers[nh] = NULL;
    }
    free(base);
    char *payload = j_stringify_compact(body);
    j_free(body);
    free(cfg->anthropic_wire);
    cfg->anthropic_wire = NULL;
    double t0 = mono_now();
    HttpResult hr;
    AnthStream st;
    memset(&st, 0, sizeof(st));
    st.cfg = cfg;
    st.out = out;
    st.err = err;
    st.on_delta = on_delta;
    st.delta_ud = delta_ud;
    st.t0 = t0;
    if (streaming) sse_init(&st.sse);
    long idle = cfg->stream_idle_timeout_ms > 0 ? (cfg->stream_idle_timeout_ms + 999) / 1000 : 300;
    int rc = trace_http_post(cfg, url, headers, payload, SL_NAME "/" SL_VERSION, idle,
                             streaming ? anth_stream_chunk : NULL, streaming ? &st : NULL, &hr);
    out->latency_s = mono_now() - t0;
    int ret = -1;
    if (rc != 0) {
        error_set(err, 0, "", hr.error);
        err->network = 1;
        err->aborted = hr.aborted;
        err->timed_out = hr.timed_out;
        goto cleanup;
    }
    if (hr.status < 200 || hr.status >= 300) {
        error_set(err, hr.status, hr.body ? hr.body : "", NULL);
        if (hr.retry_after >= 0) err->retry_after = hr.retry_after;
        goto cleanup;
    }
    if (streaming) {
        sse_finish(&st.sse, anth_sse_event, &st);
        if (st.failed) {
            error_apply_body_retry(err);
            goto cleanup;
        }
        if (!st.stopped || !st.stop_reason) {
            error_set(err, 0, "", "the stream ended before message_stop (no stop_reason)");
            err->interrupted = 1;
            goto cleanup;
        }
        /* 把流式块转成非流式 content 数组，再复用同一套解析。 */
        Json *content = j_arr();
        /* 按 index 排序 */
        for (int i = 0; i < st.nblocks; i++) {
            for (int j = i + 1; j < st.nblocks; j++) {
                if (st.blocks[j].index < st.blocks[i].index) {
                    AnthBlock t = st.blocks[i]; st.blocks[i] = st.blocks[j]; st.blocks[j] = t;
                }
            }
        }
        for (int i = 0; i < st.nblocks; i++) {
            AnthBlock *b = &st.blocks[i];
            Json *o = j_obj();
            if (strcmp(b->type, "text") == 0) {
                j_obj_set_str(o, "type", "text");
                j_obj_set_str(o, "text", b->text.data ? b->text.data : "");
            } else if (strcmp(b->type, "thinking") == 0) {
                j_obj_set_str(o, "type", "thinking");
                j_obj_set_str(o, "thinking", b->thinking.data ? b->thinking.data : "");
                if (b->signature.len > 0) j_obj_set_str(o, "signature", b->signature.data);
            } else if (strcmp(b->type, "redacted_thinking") == 0) {
                j_obj_set_str(o, "type", "redacted_thinking");
                j_obj_set_str(o, "data", b->data.data ? b->data.data : "");
            } else if (strcmp(b->type, "tool_use") == 0) {
                j_obj_set_str(o, "type", "tool_use");
                j_obj_set_str(o, "id", b->tool_id ? b->tool_id : "");
                j_obj_set_str(o, "name", b->tool_name ? b->tool_name : "");
                Json *inp = NULL;
                anth_parse_input(b, &inp);
                j_obj_set(o, "input", inp);
            } else {
                j_free(o);
                continue;
            }
            j_arr_push(content, o);
        }
        Json *usage = j_obj();
        j_obj_set_num(usage, "input_tokens", (double)st.in_input);
        j_obj_set_num(usage, "cache_read_input_tokens", (double)st.in_cached);
        j_obj_set_num(usage, "cache_creation_input_tokens", (double)st.in_write);
        j_obj_set_num(usage, "output_tokens", (double)st.in_output);
        Json *sd = st.stop_details ? j_dup(st.stop_details) : NULL;
        anth_consume(content, st.stop_reason, sd, usage, st.model, out);
        j_free(content);
        j_free(usage);
        j_free(sd);
        if (out->refused) {
            /* 拒绝响应不进入 transcript；释放已构造条目避免泄漏。 */
            j_free(out->append_items);
            out->append_items = j_arr();
        }
        ret = 0;
        goto cleanup;
    }
    {
        Json *resp = hr.body ? j_parse(hr.body, hr.body_len, NULL) : NULL;
        if (!resp || resp->type != J_OBJ) {
            error_set(err, 0, "", "the API returned a response that could not be parsed");
            err->interrupted = 1;
            j_free(resp);
            goto cleanup;
        }
        if (j_get(resp, "error") || (j_get_str(resp, "type") && strcmp(j_get_str(resp, "type"), "error") == 0)) {
            error_set(err, 200, hr.body, NULL);
            err->stream_failure = 1;
            j_free(resp);
            goto cleanup;
        }
        const char *sr = j_get_str(resp, "stop_reason");
        if (!sr) {
            error_set(err, 0, "", "the API returned an unfinished response");
            err->interrupted = 1;
            j_free(resp);
            goto cleanup;
        }
        anth_consume(j_get(resp, "content"), sr, j_get(resp, "stop_details"), j_get(resp, "usage"),
                     j_get_str(resp, "model"), out);
        if (out->refused) {
            j_free(out->append_items);
            out->append_items = j_arr();
        }
        j_free(resp);
        ret = 0;
    }
cleanup:
    if (ret == 0 && out->ncalls > 0 && cfg->cache_keepalive_s > 0 && cfg->cache_keepalive_s < 300 &&
        !cfg->anthropic_keepalive_off) {
        long ct = out->cached_tokens + out->cache_write_tokens;
        if (ct > 0) {
            cfg->anthropic_wire = xstrdup(payload);
            cfg->anthropic_wire_t0 = t0;
            cfg->anthropic_cache_tokens = ct;
        }
    }
    if (streaming) sse_free(&st.sse);
    anth_stream_free(&st);
    http_result_free(&hr);
    free(url);
    free(xkey);
    free(payload);
    return ret;
}

int provider_anthropic_keepalive(Config *cfg, const char *token, long *input_tokens, long *cached_tokens,
                                 long *write_tokens, long *output_tokens, int *hit) {
    if (!cfg || !cfg->anthropic_wire || !token || !*token) return -1;
    if (cfg->auth && strcmp(cfg->auth, "google") == 0) return -1;
    Json *body = j_parse(cfg->anthropic_wire, strlen(cfg->anthropic_wire), NULL);
    if (!body || body->type != J_OBJ) { j_free(body); return -1; }
    j_obj_set_num(body, "max_tokens", 0);
    j_obj_del(body, "stream");
    char *payload = j_stringify_compact(body);
    j_free(body);
    char *base = xstrdup(cfg->api_base && *cfg->api_base ? cfg->api_base : provider_default_api_base(SL_PROVIDER_ANTHROPIC));
    size_t bl = strlen(base);
    while (bl > 0 && base[bl - 1] == '/') base[--bl] = '\0';
    char *url = xasprintf("%s/v1/messages", base);
    free(base);
    char *xkey = xasprintf("x-api-key: %s", token);
    const char *headers[] = {"Content-Type: application/json", xkey, "anthropic-version: 2023-06-01", NULL};
    HttpResult hr;
    int rc = http_post(url, headers, payload, strlen(payload), SL_NAME "/" SL_VERSION, 30, NULL, NULL, &hr);
    free(url); free(xkey); free(payload);
    if (rc != 0 || hr.status < 200 || hr.status >= 300) {
        if (hr.status == 400 || hr.status == 404 || hr.status == 422) cfg->anthropic_keepalive_off = 1;
        http_result_free(&hr);
        return -1;
    }
    Json *resp = j_parse(hr.body ? hr.body : "", hr.body_len, NULL);
    http_result_free(&hr);
    if (!resp || resp->type != J_OBJ) { j_free(resp); return -1; }
    Json *u = j_get(resp, "usage");
    long raw_in = 0, rd = 0, wr = 0, out = 0;
    if (u && u->type == J_OBJ) {
        raw_in = (long)j_get_num(u, "input_tokens", 0);
        rd = (long)j_get_num(u, "cache_read_input_tokens", 0);
        wr = (long)j_get_num(u, "cache_creation_input_tokens", 0);
        out = (long)j_get_num(u, "output_tokens", 0);
    }
    j_free(resp);
    int h = (rd >= cfg->anthropic_cache_tokens) && wr == 0 && out == 0;
    if (hit) *hit = h;
    if (input_tokens) *input_tokens = raw_in + rd + wr;
    if (cached_tokens) *cached_tokens = rd;
    if (write_tokens) *write_tokens = wr;
    if (output_tokens) *output_tokens = out;
    if (!h) { free(cfg->anthropic_wire); cfg->anthropic_wire = NULL; }
    return 0;
}

/* ------------------------------------------------------------------ 入口与 transcript 工具 */

int provider_send(Config *cfg, const char *prompt, const Json *items, const Json *tools,
                  const char *session_id, const char *token,
                  ProviderDeltaFn on_delta, void *delta_ud, ModelReply *out, ProviderError *err) {
    reply_init(out);
    provider_error_free(err);
    err->retry_after = -1;
    const char *prov = cfg->provider ? cfg->provider : SL_PROVIDER_RESPONSES;
    int rc;
    if (strcmp(prov, SL_PROVIDER_RESPONSES) == 0) {
        rc = responses_send(cfg, prompt, items, tools, session_id, token, on_delta, delta_ud, out, err);
    } else if (strcmp(prov, SL_PROVIDER_CHAT) == 0) {
        rc = chat_send(cfg, prompt, items, tools, session_id, token, on_delta, delta_ud, out, err);
    } else if (strcmp(prov, SL_PROVIDER_ANTHROPIC) == 0) {
        rc = anth_send(cfg, prompt, items, tools, session_id, token, on_delta, delta_ud, out, err);
    } else {
        error_set(err, 400, "{\"error\":{\"message\":\"unknown provider\",\"type\":\"invalid_request_error\"}}", NULL);
        rc = -1;
    }
    if (rc != 0 && out->append_items) {
        /* 失败时释放半成品条目，保持调用方无需清理。 */
        j_free(out->append_items);
        out->append_items = j_arr();
        for (int i = 0; i < out->ncalls; i++) {
            free(out->calls[i].call_id); free(out->calls[i].name);
            free(out->calls[i].arguments); free(out->calls[i].invalid);
        }
        free(out->calls);
        out->calls = NULL;
        out->ncalls = 0;
        out->cap_calls = 0;
    }
    return rc;
}

/* 返回未配对的 function_call 的 call_id 列表（json 字符串数组）。 */
int provider_open_calls(const Json *items, Json *out_call_ids) {
    int added = 0;
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (!it || it->type != J_OBJ) continue;
        const char *t = j_get_str(it, "type");
        if (!t || strcmp(t, "function_call") != 0) continue;
        const char *cid = j_get_str(it, "call_id");
        if (!cid) continue;
        int answered = 0;
        for (size_t j = 0; j < j_len(items); j++) {
            Json *o = j_arr_get(items, j);
            if (!o || o->type != J_OBJ) continue;
            const char *ot = j_get_str(o, "type");
            const char *ocid = j_get_str(o, "call_id");
            if (ot && strcmp(ot, "function_call_output") == 0 && ocid && strcmp(ocid, cid) == 0) {
                answered = 1;
                break;
            }
        }
        if (!answered) {
            j_arr_push(out_call_ids, j_str(cid));
            added++;
        }
    }
    return added;
}

int provider_pair_calls(Json *items, const char *text) {
    int added = 0;
    /* 先记录已有输出的 call_id */
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (!it || it->type != J_OBJ) continue;
        const char *t = j_get_str(it, "type");
        if (!t || strcmp(t, "function_call") != 0) continue;
        const char *cid = j_get_str(it, "call_id");
        if (!cid) continue;
        int answered = 0;
        for (size_t j = 0; j < j_len(items); j++) {
            Json *o = j_arr_get(items, j);
            if (!o || o->type != J_OBJ) continue;
            const char *ot = j_get_str(o, "type");
            const char *ocid = j_get_str(o, "call_id");
            if (ot && strcmp(ot, "function_call_output") == 0 && ocid && strcmp(ocid, cid) == 0) { answered = 1; break; }
        }
        if (answered) continue;
        /* 找该调用所在连续组的末尾，把输出插在组后（下一条非 call/output 之前）。 */
        size_t insert_at = i + 1;
        while (insert_at < j_len(items)) {
            Json *n = j_arr_get(items, insert_at);
            const char *nt = (n && n->type == J_OBJ) ? j_get_str(n, "type") : NULL;
            if (nt && (strcmp(nt, "function_call") == 0 || strcmp(nt, "function_call_output") == 0)) insert_at++;
            else break;
        }
        Json *out = item_tool_result(cid, text);
        j_arr_push(items, NULL);
        for (size_t k = j_len(items) - 1; k > insert_at; k--) {
            items->u.arr.items[k] = items->u.arr.items[k - 1];
        }
        items->u.arr.items[insert_at] = out;
        added++;
        /* i 之后插入了元素，继续扫描即可 */
    }
    return added;
}

int provider_strip_reasoning(Json *items) {
    int removed = 0;
    size_t w = 0;
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        const char *t = (it && it->type == J_OBJ) ? j_get_str(it, "type") : NULL;
        if (t && strcmp(t, "reasoning") == 0) {
            j_free(it);
            removed++;
        } else {
            items->u.arr.items[w++] = it;
        }
    }
    items->u.arr.len = w;
    /* 同时去掉助手消息上的 reasoning_content 扩展字段 */
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (it && it->type == J_OBJ && j_get(it, "reasoning_content")) j_obj_del(it, "reasoning_content");
    }
    return removed;
}

int provider_strip_images(Json *items) {
    int removed = 0;
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (!it || it->type != J_OBJ) continue;
        Json *content = j_get(it, "content");
        if (!content || content->type != J_ARR) continue;
        for (size_t k = 0; k < content->u.arr.len; k++) {
            Json *p = content->u.arr.items[k];
            if (!p || p->type != J_OBJ) continue;
            const char *t = j_get_str(p, "type");
            if (t && (strcmp(t, "input_image") == 0 || strcmp(t, "image") == 0 || strcmp(t, "image_url") == 0)) {
                Json *rep = make_text_part("input_text",
                    "[harness] image removed: the API rejected an attached image earlier in this session; inspect such files with bash before viewing them.");
                j_free(p);
                content->u.arr.items[k] = rep;
                removed++;
            }
        }
    }
    return removed;
}
