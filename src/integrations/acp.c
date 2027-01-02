/* shellloom — ACP v1 智能体：initialize / session/new / session/prompt / session/cancel / session/load。 */
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "acp.h"
#include "agent.h"
#include "config.h"
#include "session.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    char *id;
    char *dir;
    Agent *a;
    int busy;
    char *tool_id;
    int tool_seq;
} AcpSession;

typedef struct {
    AcpSession **sessions;
    int n, cap;
    int initialized;
    int next_tool;
    const Json *overrides;
} AcpServer;

static AcpServer g_server;

static void acp_write(const Json *msg) {
    char *line = j_stringify_compact(msg);
    if (!line) return;
    fputs(line, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    free(line);
}

static void acp_reply_result(Json *id, Json *result) {
    Json *msg = j_obj();
    j_obj_set_str(msg, "jsonrpc", "2.0");
    j_obj_set(msg, "id", id ? j_dup(id) : j_null());
    j_obj_set(msg, "result", result ? result : j_obj());
    acp_write(msg);
    j_free(msg);
}

static void acp_reply_error(Json *id, int code, const char *message) {
    Json *msg = j_obj();
    j_obj_set_str(msg, "jsonrpc", "2.0");
    j_obj_set(msg, "id", id ? j_dup(id) : j_null());
    Json *err = j_obj();
    j_obj_set_num(err, "code", code);
    j_obj_set_str(err, "message", message ? message : "error");
    j_obj_set(msg, "error", err);
    acp_write(msg);
    j_free(msg);
}

static void acp_update(AcpSession *s, Json *update) {
    Json *params = j_obj();
    j_obj_set_str(params, "sessionId", s->id);
    j_obj_set(params, "update", update);
    Json *msg = j_obj();
    j_obj_set_str(msg, "jsonrpc", "2.0");
    j_obj_set_str(msg, "method", "session/update");
    j_obj_set(msg, "params", params);
    acp_write(msg);
    j_free(msg);
}

static void acp_text_update(AcpSession *s, const char *kind, const char *text) {
    if (!text || !*text) return;
    Json *u = j_obj();
    j_obj_set_str(u, "sessionUpdate", kind);
    Json *c = j_obj();
    j_obj_set_str(c, "type", "text");
    j_obj_set_str(c, "text", text);
    j_obj_set(u, "content", c);
    acp_update(s, u);
}

static void acp_delta(const char *kind, const char *text, void *ud) {
    AcpSession *s = ud;
    if (strcmp(kind, "text") == 0) acp_text_update(s, "agent_message_chunk", text);
    else if (strcmp(kind, "reasoning") == 0) acp_text_update(s, "agent_thought_chunk", text);
}

static void acp_retry(const char *reason, double wait_s, int attempt, int max_attempts, void *ud) {
    (void)reason; (void)wait_s; (void)attempt; (void)max_attempts;
    AcpSession *s = ud;
    acp_text_update(s, "agent_message_chunk",
                    "\n\n[Retrying the model request; partial output may repeat.]\n\n");
}

static void acp_tool_start(const char *name, const Json *args, const char *opath, void *ud) {
    (void)opath;
    AcpSession *s = ud;
    free(s->tool_id);
    s->tool_id = xasprintf("tool_%d", ++g_server.next_tool);
    Json *u = j_obj();
    j_obj_set_str(u, "sessionUpdate", "tool_call");
    j_obj_set_str(u, "toolCallId", s->tool_id);
    const char *desc = args && args->type == J_OBJ ? j_get_str(args, "description") : NULL;
    j_obj_set_str(u, "title", (desc && *desc) ? desc : (name ? name : "tool"));
    j_obj_set_str(u, "kind", (name && strcmp(name, "bash") == 0) ? "execute" : "other");
    j_obj_set_str(u, "status", "in_progress");
    j_obj_set(u, "rawInput", args && args->type == J_OBJ ? j_dup(args) : j_obj());
    acp_update(s, u);
}

static void acp_tool_end(const char *name, const Json *args, const char *result, void *ud) {
    (void)name; (void)args;
    AcpSession *s = ud;
    if (!s->tool_id) return;
    Json *u = j_obj();
    j_obj_set_str(u, "sessionUpdate", "tool_call_update");
    j_obj_set_str(u, "toolCallId", s->tool_id);
    int failed = (result && strstr(result, "[exit ") != NULL && strstr(result, "[exit 0") == NULL) ||
                 (result && (strstr(result, "timed out") != NULL || strstr(result, "killed") != NULL));
    j_obj_set_str(u, "status", failed ? "failed" : "completed");
    Json *content = j_arr();
    Json *wrap = j_obj();
    j_obj_set_str(wrap, "type", "content");
    Json *inner = j_obj();
    j_obj_set_str(inner, "type", "text");
    j_obj_set_str(inner, "text", result ? result : "");
    j_obj_set(wrap, "content", inner);
    j_arr_push(content, wrap);
    j_obj_set(u, "content", content);
    acp_update(s, u);
    free(s->tool_id);
    s->tool_id = NULL;
}

static void acp_attach_callbacks(Agent *a, AcpSession *s) {
    a->log_stderr = 0;
    a->quiet_stderr = 1;
    a->cb.delta = acp_delta;
    a->cb.retry = acp_retry;
    a->cb.tool_start = acp_tool_start;
    a->cb.tool_end = acp_tool_end;
    a->cb.ud = s;
}

static AcpSession *acp_find_session(const char *id) {
    if (!id) return NULL;
    for (int i = 0; i < g_server.n; i++) {
        if (strcmp(g_server.sessions[i]->id, id) == 0) return g_server.sessions[i];
    }
    return NULL;
}

static AcpSession *acp_add_session(AcpSession *s) {
    if (g_server.n == g_server.cap) {
        g_server.cap = g_server.cap ? g_server.cap * 2 : 4;
        g_server.sessions = xrealloc(g_server.sessions, (size_t)g_server.cap * sizeof(AcpSession *));
    }
    g_server.sessions[g_server.n++] = s;
    return s;
}

static void acp_session_free(AcpSession *s) {
    if (!s) return;
    agent_free(s->a);
    free(s->id);
    free(s->dir);
    free(s->tool_id);
    free(s);
}

static int b64val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static unsigned char *b64decode(const char *s, size_t *out_len) {
    if (!s) return NULL;
    size_t n = strlen(s);
    unsigned char *out = xmalloc(n / 4 * 3 + 4);
    size_t o = 0;
    int val = 0, bits = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        int v = b64val(c);
        if (v < 0) { free(out); return NULL; }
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

static int save_acp_image(AcpSession *s, const char *b64, const char *mime, char **path_out) {
    if (!mime || (strncmp(mime, "image/", 6) != 0)) return -1;
    size_t len = 0;
    unsigned char *data = b64decode(b64, &len);
    if (!data || len == 0) { free(data); return -1; }
    const char *ext = "png";
    if (strstr(mime, "jpeg") || strstr(mime, "jpg")) ext = "jpg";
    else if (strstr(mime, "gif")) ext = "gif";
    else if (strstr(mime, "webp")) ext = "webp";
    int supported = 0;
    if (len >= 8 && memcmp(data, "\211PNG\r\n\032\n", 8) == 0) supported = 1;
    else if (len >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) supported = 1;
    else if (len >= 6 && (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0)) supported = 1;
    else if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) supported = 1;
    if (!supported) { free(data); return -1; }
    char *dir = path_join(s->dir, "images");
    mkdir_p(dir, 0700);
    char rnd[7];
    random_hex(rnd, 3);
    char *path = xasprintf("%s/acp-%s.%s", dir, rnd, ext);
    int rc = write_file(path, (const char *)data, len);
    free(data);
    free(dir);
    if (rc != 0) { free(path); return -1; }
    *path_out = path;
    return 0;
}

static void acp_replay(AcpSession *s);

static int acp_open_session(Json *id, const Json *params, int load) {
    const char *cwd = j_get_str(params, "cwd");
    if (!cwd || cwd[0] != '/') {
        acp_reply_error(id, -32602, "cwd must be an existing absolute directory.");
        return 0;
    }
    char resolved[PATH_MAX];
    const char *cwd_real = realpath(cwd, resolved) ? resolved : cwd;
    if (!is_dir(cwd_real)) {
        acp_reply_error(id, -32602, "cwd must be an existing absolute directory.");
        return 0;
    }
    if (g_server.n >= 64) {
        acp_reply_error(id, -32001, "Too many open sessions; start another ACP connection.");
        return 0;
    }
    char *dir = NULL;
    AcpSession *s = xcalloc(1, sizeof(*s));
    if (load) {
        const char *sid = j_get_str(params, "sessionId");
        if (!sid || !*sid || strchr(sid, '/') || strcmp(sid, ".") == 0 || strcmp(sid, "..") == 0) {
            acp_reply_error(id, -32602, "Invalid sessionId.");
            return 0;
        }
        char *root = sessions_dir();
        dir = path_join(root, sid);
        free(root);
        char *cfgpath = path_join(dir, "config.json");
        Json *cfg = config_read_json(cfgpath);
        free(cfgpath);
        const char *wd = cfg ? j_get_str(cfg, "workdir") : NULL;
        char wdr[PATH_MAX];
        const char *wd_a = wd ? (realpath(wd, wdr) ? wdr : wd) : "";
        if (!cfg || cfg->type != J_OBJ || strcmp(wd_a, cwd_real) != 0) {
            j_free(cfg);
            free(dir);
            free(s);
            acp_reply_error(id, -32602, "Session not found or cwd does not match the saved session directory.");
            return 0;
        }
        j_free(cfg);
        for (int i = 0; i < g_server.n; i++) {
            if (strcmp(g_server.sessions[i]->id, sid) == 0) {
                if (g_server.sessions[i]->busy) {
                    free(dir);
                    free(s);
                    acp_reply_error(id, -32000, "Cannot load a session while a prompt is running.");
                    return 0;
                }
                acp_session_free(g_server.sessions[i]);
                g_server.sessions[i] = g_server.sessions[g_server.n - 1];
                g_server.n--;
                break;
            }
        }
        s->id = xstrdup(sid);
        s->dir = dir;
        s->a = agent_new(dir, 1);
        agent_start(s->a);
    } else {
        Json *settings = settings_read();
        const char *prof = g_server.overrides ? j_get_str(g_server.overrides, "profile") : NULL;
        if (!prof || !*prof) prof = j_get_str(settings, "active_profile");
        if (prof && *prof) {
            char *perr = NULL;
            if (config_profile_merge_settings(settings, prof, &perr) != 0) {
                if (g_server.overrides && j_get_str(g_server.overrides, "profile")) {
                    acp_reply_error(id, -32602, perr ? perr : "Unknown profile.");
                    free(perr);
                    j_free(settings);
                    free(s);
                    return 0;
                }
                free(perr);
            }
        }
        Json *ov = g_server.overrides ? j_dup(g_server.overrides) : j_obj();
        if (ov && ov->type == J_OBJ) j_obj_del(ov, "profile");
        Json *cfgjson = config_new_session_json(cwd_real, 1, settings, ov);
        j_free(ov);
        j_free(settings);
        const char *base_err = j_get_str(cfgjson, "api_base_error");
        if (base_err) {
            acp_reply_error(id, -32602, base_err);
            j_free(cfgjson);
            free(s);
            return 0;
        }
        int trusted = settings_trust(cwd_real) == 1;
        j_obj_set_bool(cfgjson, "project_instructions", trusted);
        dir = session_create(cwd_real, 1, cfgjson);
        j_free(cfgjson);
        if (!dir) {
            free(s);
            acp_reply_error(id, -32603, "Could not create a session directory.");
            return 0;
        }
        s->id = xstrdup(path_basename(dir));
        s->dir = xstrdup(dir);
        free(dir);
        s->a = agent_new(s->dir, 1);
        agent_start(s->a);
    }
    AcpSession *slot = acp_add_session(s);
    acp_attach_callbacks(slot->a, slot);
    if (load) acp_replay(slot);
    if (load) acp_reply_result(id, j_obj());
    else {
        Json *res = j_obj();
        j_obj_set_str(res, "sessionId", slot->id);
        acp_reply_result(id, res);
    }
    return 0;
}

static void acp_replay(AcpSession *s) {
    Json *items = s->a->items;
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (!it || it->type != J_OBJ) continue;
        const char *type = j_get_str(it, "type");
        if (type && strcmp(type, "message") == 0) {
            const char *role = j_get_str(it, "role");
            Json *content = j_get(it, "content");
            StrBuf text;
            sb_init(&text);
            if (content && content->type == J_ARR) {
                for (size_t k = 0; k < j_len(content); k++) {
                    Json *p = j_arr_get(content, k);
                    const char *pt = p && p->type == J_OBJ ? j_get_str(p, "type") : NULL;
                    const char *t = p && p->type == J_OBJ ? j_get_str(p, "text") : NULL;
                    if (t && pt && (strcmp(pt, "input_text") == 0 || strcmp(pt, "output_text") == 0 ||
                                    strcmp(pt, "text") == 0)) {
                        if (text.len) sb_addch(&text, '\n');
                        sb_add(&text, t);
                    }
                }
            }
            if (text.len) {
                const char *kind = role && strcmp(role, "user") == 0 ? "user_message_chunk" : "agent_message_chunk";
                acp_text_update(s, kind, text.data);
            }
            sb_free(&text);
        } else if (type && strcmp(type, "function_call") == 0) {
            const char *args_s = j_get_str(it, "arguments");
            Json *args = args_s ? j_parse(args_s, strlen(args_s), NULL) : NULL;
            acp_tool_start(j_get_str(it, "name"), args && args->type == J_OBJ ? args : NULL, NULL, s);
            j_free(args);
        } else if (type && strcmp(type, "function_call_output") == 0) {
            acp_tool_end("bash", NULL, j_get_str(it, "output"), s);
        }
    }
}

static int acp_prompt(Json *id, const Json *params) {
    if (params && params->type != J_OBJ) {
        acp_reply_error(id, -32602, "params must be an object.");
        return 0;
    }
    const char *sid = j_get_str(params, "sessionId");
    AcpSession *s = acp_find_session(sid);
    if (!s) {
        acp_reply_error(id, -32602, "Unknown sessionId; create or load the session first.");
        return 0;
    }
    Json *blocks = j_get(params, "prompt");
    if (!blocks || blocks->type != J_ARR || j_len(blocks) == 0) {
        acp_reply_error(id, -32602, "prompt must be a nonempty list of content blocks.");
        return 0;
    }
    StrBuf text;
    sb_init(&text);
    char **images = NULL;
    int nimg = 0;
    for (size_t i = 0; i < j_len(blocks); i++) {
        Json *b = j_arr_get(blocks, i);
        if (!b || b->type != J_OBJ) {
            sb_free(&text); acp_reply_error(id, -32602, "Content blocks must be objects."); return 0;
        }
        const char *kind = j_get_str(b, "type");
        if (kind && strcmp(kind, "text") == 0) {
            const char *t = j_get_str(b, "text");
            if (!t) { sb_free(&text); acp_reply_error(id, -32602, "Text content must be a string."); return 0; }
            if (text.len) sb_add(&text, "\n\n");
            sb_add(&text, t);
        } else if (kind && strcmp(kind, "resource_link") == 0) {
            const char *name = j_get_str(b, "name");
            const char *uri = j_get_str(b, "uri");
            if (!name || !*name || !uri || !*uri) {
                sb_free(&text); acp_reply_error(id, -32602, "resource_link needs name and uri."); return 0;
            }
            if (text.len) sb_add(&text, "\n\n");
            sb_addf(&text, "%s: %s", name, uri);
        } else if (kind && (strcmp(kind, "image") == 0 || strcmp(kind, "resource") == 0)) {
            Json *res = strcmp(kind, "image") == 0 ? b : j_get(b, "resource");
            const char *mime = res && res->type == J_OBJ ? j_get_str(res, "mimeType") : NULL;
            const char *data = res && res->type == J_OBJ
                                   ? j_get_str(res, strcmp(kind, "image") == 0 ? "data" : "blob")
                                   : NULL;
            const char *rtext = res && res->type == J_OBJ ? j_get_str(res, "text") : NULL;
            const char *uri = res && res->type == J_OBJ ? j_get_str(res, "uri") : NULL;
            if (strcmp(kind, "resource") == 0 && rtext) {
                if (text.len) sb_add(&text, "\n\n");
                sb_addf(&text, "%s:\n%s", uri ? uri : "resource", rtext);
                continue;
            }
            if (!mime || strncmp(mime, "image/", 6) != 0) {
                if (strcmp(kind, "resource") == 0 && data) {
                    size_t blen = 0;
                    unsigned char *raw = b64decode(data, &blen);
                    if (raw) {
                        int ascii = 1;
                        for (size_t k = 0; k < blen; k++) if (raw[k] == 0 || raw[k] > 0x7f) { ascii = 0; break; }
                        if (ascii) {
                            if (text.len) sb_add(&text, "\n\n");
                            sb_addf(&text, "%s:\n", uri ? uri : "resource");
                            sb_addn(&text, (const char *)raw, blen);
                            free(raw);
                            continue;
                        }
                        free(raw);
                    }
                }
                sb_free(&text);
                acp_reply_error(id, -32602, "Unsupported content type or MIME type.");
                return 0;
            }
            if (!data) {
                sb_free(&text);
                acp_reply_error(id, -32602, "Image content needs data.");
                return 0;
            }
            if (nimg >= 8) {
                sb_free(&text);
                acp_reply_error(id, -32602, "Too many images (maximum 8).");
                return 0;
            }
            char *path = NULL;
            if (save_acp_image(s, data, mime, &path) != 0) {
                sb_free(&text);
                acp_reply_error(id, -32602, "Unsupported image format or invalid base64 content.");
                return 0;
            }
            images = xrealloc(images, (size_t)(nimg + 1) * sizeof(char *));
            images[nimg++] = path;
        } else {
            sb_free(&text);
            acp_reply_error(id, -32602, "Unsupported prompt content type.");
            return 0;
        }
    }
    char *prompt = sb_detach(&text);
    if (!*prompt && nimg == 0) {
        free(prompt); free(images);
        acp_reply_error(id, -32602, "The prompt is empty.");
        return 0;
    }
    if (s->busy) {
        free(prompt); free(images);
        acp_reply_error(id, -32000, "A prompt is already running in this session.");
        return 0;
    }
    {
        char *cred_problem = agent_credentials_problem(&s->a->cfg);
        if (cred_problem) {
            free(prompt);
            for (int i = 0; i < nimg; i++) free(images[i]);
            free(images);
            free(cred_problem);
            acp_reply_error(id, -32000, "Authentication required. Run `shellloom login` in a terminal first.");
            return 0;
        }
    }
    char *submit = NULL;
    if (j_len(s->a->items) == 0) {
        const char *cwd = s->a->cfg.workdir && *s->a->cfg.workdir ? s->a->cfg.workdir : ".";
        int include_project = j_get_bool(s->a->cfg.raw, "project_instructions", 0);
        char *ctx = session_context_block(cwd, include_project);
        submit = xasprintf("%s%s", ctx, prompt);
        free(ctx);
    } else {
        submit = xstrdup(prompt);
    }
    s->busy = 1;
    char *status = NULL, *summary = NULL;
    agent_submit_with_images(s->a, submit, images, nimg, 1, &status, &summary);
    s->busy = 0;
    free(submit);
    free(prompt);
    for (int i = 0; i < nimg; i++) free(images[i]);
    free(images);
    const char *st = status ? status : "error";
    const char *reason = "end_turn";
    int rpc_error = 0;
    if (strcmp(st, "replied") == 0 || strcmp(st, "done") == 0) reason = "end_turn";
    else if (strcmp(st, "cancelled") == 0) reason = "cancelled";
    else if (strcmp(st, "stopped_refusal") == 0) reason = "refusal";
    else if (strcmp(st, "stopped_max_turns") == 0) reason = "max_turn_requests";
    else if (strcmp(st, "context_full") == 0) reason = "max_tokens";
    else rpc_error = 1;
    if (rpc_error) {
        if (summary && *summary) acp_text_update(s, "agent_message_chunk", summary);
        acp_reply_error(id, -32603, "The ShellLoom turn failed or reached a usage limit.");
    } else {
        Json *res = j_obj();
        j_obj_set_str(res, "stopReason", reason);
        acp_reply_result(id, res);
    }
    free(status);
    free(summary);
    return 0;
}

static int acp_dispatch_line(const char *line, size_t len) {
    Json *msg = j_parse(line, len, NULL);
    if (!msg || msg->type != J_OBJ) {
        j_free(msg);
        acp_reply_error(NULL, -32700, "Parse error");
        return -1;
    }
    const char *jsonrpc = j_get_str(msg, "jsonrpc");
    const char *method = j_get_str(msg, "method");
    Json *id_present = j_get(msg, "id");
    Json *id = id_present;
    if (!jsonrpc || strcmp(jsonrpc, "2.0") != 0 || !method || !*method) {
        acp_reply_error(NULL, -32600, "Invalid request");
        j_free(msg);
        return -1;
    }
    int is_notification = id_present == NULL;
    if (is_notification && strcmp(method, "session/cancel") != 0) {
        j_free(msg);
        return 0;
    }
    Json *params = j_get(msg, "params");
    if (!params) params = j_obj();
    if (params->type != J_OBJ && strcmp(method, "session/cancel") != 0) {
        if (!is_notification) acp_reply_error(id, -32602, "params must be an object.");
        j_free(msg);
        return -1;
    }
    if (strcmp(method, "initialize") == 0) {
        Json *pv = j_get(params, "protocolVersion");
        if (g_server.initialized) {
            if (!is_notification) acp_reply_error(id, -32600, "Already initialized.");
        } else if (!pv || pv->type != J_NUM || pv->u.num < 1) {
            if (!is_notification) acp_reply_error(id, -32602, "protocolVersion must be a positive integer.");
        } else {
            g_server.initialized = 1;
            Json *res = j_obj();
            j_obj_set_num(res, "protocolVersion", 1);
            Json *info = j_obj();
            j_obj_set_str(info, "name", "shellloom");
            j_obj_set_str(info, "version", SL_VERSION);
            j_obj_set(res, "agentInfo", info);
            Json *caps = j_obj();
            j_obj_set_bool(caps, "loadSession", 1);
            Json *pc = j_obj();
            j_obj_set_bool(pc, "image", 1);
            j_obj_set_bool(pc, "embeddedContext", 1);
            j_obj_set(caps, "promptCapabilities", pc);
            Json *mc = j_obj();
            j_obj_set_bool(mc, "http", 1);
            j_obj_set_bool(mc, "sse", 0);
            j_obj_set(caps, "mcpCapabilities", mc);
            j_obj_set(res, "agentCapabilities", caps);
            j_obj_set(res, "authMethods", j_arr());
            if (!is_notification) acp_reply_result(id, res);
            else j_free(res);
        }
        j_free(msg);
        return 0;
    }
    if (!g_server.initialized) {
        if (!is_notification) acp_reply_error(id, -32600, "Initialize the connection first.");
        j_free(msg);
        return 0;
    }
    if (strcmp(method, "session/new") == 0 || strcmp(method, "session/load") == 0) {
        acp_open_session(id, params, strcmp(method, "session/load") == 0);
        j_free(msg);
        return 0;
    }
    if (strcmp(method, "session/prompt") == 0) {
        acp_prompt(id, params);
        j_free(msg);
        return 0;
    }
    if (strcmp(method, "session/cancel") == 0) {
        if (!params || params->type != J_OBJ) params = j_obj();
        AcpSession *s = acp_find_session(j_get_str(params, "sessionId"));
        if (s && s->busy) agent_request_cancel();
        if (!is_notification) acp_reply_result(id, j_obj());
        j_free(msg);
        return 0;
    }
    if (!is_notification) acp_reply_error(id, -32601, "Method not found");
    j_free(msg);
    return 0;
}

int acp_run(const Json *overrides) {
    memset(&g_server, 0, sizeof(g_server));
    g_server.overrides = overrides;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n == 0) continue;
        if (n > 16 * 1024 * 1024) {
            acp_reply_error(NULL, -32600, "ACP message exceeds 16 MiB.");
            break;
        }
        acp_dispatch_line(line, (size_t)n);
    }
    free(line);
    for (int i = 0; i < g_server.n; i++) acp_session_free(g_server.sessions[i]);
    free(g_server.sessions);
    return 0;
}
