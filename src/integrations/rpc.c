/* shellloom — RPC JSONL 模式：stdin 每行一个 JSON 命令，stdout 流式输出 RPC 响应与事件。
 *
 * 应答形状：{"type":"rpc_response","id":...,"command":"...","success":bool,...}
 * 事件形状：与 --json 事件流一致的 type 字段（session/model_call/text/reasoning/
 * tool_start / tool_end / tool_output / usage / retry / context_edit / compaction _ / result /
 * agent_start / agent_end / queue_update / user 等）。 */
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "rpc.h"
#include "agent.h"
#include "config.h"
#include "session.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    long turn;
    long model_calls, tool_calls, bash_calls;
    long input_tokens, cached_tokens, cache_write_tokens, output_tokens, reasoning_tokens;
    long last_context_tokens;
    double cost_usd;
    int cost_known;
} RpcStats;

typedef struct {
    Agent *a;
    char *dir;
    const Json *overrides;
    pthread_mutex_t mu;      /* 保护 running / follow_ups / stats / bash_cancel */
    pthread_mutex_t out_mu;  /* 保护 stdout 写入 */
    pthread_cond_t done_cond;
    int running;
    int shutdown;
    char **follow_ups;
    int n_fu, cap_fu;
    RpcStats stats;
} Rpc;

static void rpc_out_json(Rpc *r, Json *msg) {
    if (!msg) return;
    char *line = j_stringify_compact(msg);
    j_free(msg);
    if (!line) return;
    pthread_mutex_lock(&r->out_mu);
    fputs(line, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    pthread_mutex_unlock(&r->out_mu);
    free(line);
}

static void rpc_emit_event(Rpc *r, Json *ev) {
    if (!ev) return;
    if (ev->type == J_OBJ && !j_get_str(ev, "type")) j_obj_set_str(ev, "type", "event");
    rpc_out_json(r, ev);
}

static void rpc_respond(Rpc *r, Json *id, const char *command, int success,
                        Json *fields, const char *error) {
    Json *resp = j_obj();
    j_obj_set_str(resp, "type", "rpc_response");
    j_obj_set(resp, "id", id ? j_dup(id) : j_null());
    j_obj_set_str(resp, "command", command ? command : "");
    j_obj_set_bool(resp, "success", success);
    if (error) j_obj_set_str(resp, "error", error);
    if (fields && fields->type == J_OBJ) {
        for (size_t i = 0; i < j_len(fields); i++) {
            const char *k = fields->u.obj.mem[i].key;
            if (strcmp(k, "type") == 0 || strcmp(k, "id") == 0 || strcmp(k, "command") == 0 || strcmp(k, "success") == 0) continue;
            j_obj_set(resp, k, j_dup(fields->u.obj.mem[i].val));
        }
    }
    j_free(fields);
    rpc_out_json(r, resp);
}

static void rpc_error(Rpc *r, Json *id, const char *command, const char *msg) {
    rpc_respond(r, id, command, 0, NULL, msg);
}

static void rpc_ok(Rpc *r, Json *id, const char *command, Json *fields) {
    rpc_respond(r, id, command, 1, fields, NULL);
}

static void stats_from_meta(RpcStats *s, const Json *meta) {
    if (!s || !meta || meta->type != J_OBJ) return;
    s->turn = (long)j_get_num(meta, "turn", 0);
    s->model_calls = (long)j_get_num(meta, "model_calls", 0);
    s->tool_calls = (long)j_get_num(meta, "tool_calls", 0);
    s->bash_calls = (long)j_get_num(meta, "bash_calls", 0);
    s->input_tokens = (long)j_get_num(meta, "input_tokens", 0);
    s->cached_tokens = (long)j_get_num(meta, "cached_tokens", 0);
    s->cache_write_tokens = (long)j_get_num(meta, "cache_write_tokens", 0);
    s->output_tokens = (long)j_get_num(meta, "output_tokens", 0);
    s->reasoning_tokens = (long)j_get_num(meta, "reasoning_tokens", 0);
    s->last_context_tokens = (long)j_get_num(meta, "last_context_tokens", 0);
    s->cost_usd = j_get_num(meta, "cost_usd", 0);
    s->cost_known = j_get_bool(meta, "cost_known", 1);
}

static void rpc_refresh_stats(Rpc *r) {
    pthread_mutex_lock(&r->mu);
    stats_from_meta(&r->stats, r->a ? r->a->meta : NULL);
    pthread_mutex_unlock(&r->mu);
}

static void rpc_session_event(Rpc *r, int resumed) {
    SessionInfo info;
    memset(&info, 0, sizeof(info));
    session_read_info(r->a->root, &info);
    Json *o = j_obj();
    j_obj_set_str(o, "type", "session");
    j_obj_set_num(o, "schema", 1);
    j_obj_set_str(o, "id", info.id ? info.id : "");
    j_obj_set_str(o, "path", r->a->root);
    j_obj_set_str(o, "version", SL_VERSION);
    j_obj_set_bool(o, "resumed", resumed ? 1 : 0);
    j_obj_set_str(o, "cwd", (r->a->cfg.workdir && *r->a->cfg.workdir) ? r->a->cfg.workdir : (info.cwd ? info.cwd : ""));
    j_obj_set_str(o, "created", info.created ? info.created : "");
    j_obj_set_str(o, "model", r->a->cfg.model ? r->a->cfg.model : "");
    j_obj_set_str(o, "provider", r->a->cfg.provider ? r->a->cfg.provider : "");
    j_obj_set_str(o, "api_base", r->a->cfg.api_base ? r->a->cfg.api_base : "");
    j_obj_set_bool(o, "interactive", 0);
    rpc_emit_event(r, o);
    session_info_free(&info);
}

/* ------------------------------------------------------------------ 事件回调 */

static void cb_model_call(long turn, void *ud) {
    Rpc *r = ud;
    pthread_mutex_lock(&r->mu);
    r->stats.turn = turn;
    pthread_mutex_unlock(&r->mu);
    Json *o = j_obj();
    j_obj_set_str(o, "type", "model_call");
    j_obj_set_num(o, "turn", (double)turn);
    rpc_emit_event(r, o);
}

static void cb_delta(const char *kind, const char *text, void *ud) {
    Rpc *r = ud;
    if (!text || !*text) return;
    const char *type = "text";
    if (kind && strcmp(kind, "reasoning") == 0) type = "reasoning";
    else if (kind && *kind && strcmp(kind, "text") != 0) return;
    Json *o = j_obj();
    j_obj_set_str(o, "type", type);
    j_obj_set_str(o, "delta", text);
    rpc_emit_event(r, o);
}

static void cb_tool_start(const char *name, const Json *args, const char *opath, void *ud) {
    Rpc *r = ud;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "tool_start");
    j_obj_set_str(o, "name", name ? name : "");
    j_obj_set(o, "args", args ? j_dup(args) : j_obj());
    if (opath && *opath) j_obj_set_str(o, "output_path", opath);
    rpc_emit_event(r, o);
}

static void cb_tool_end(const char *name, const Json *args, const char *result, void *ud) {
    Rpc *r = ud;
    (void)args;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "tool_end");
    j_obj_set_str(o, "name", name ? name : "");
    j_obj_set_str(o, "result", result ? result : "");
    rpc_emit_event(r, o);
}

static void cb_tool_output(const char *name, const char *chunk, size_t len, void *ud) {
    Rpc *r = ud;
    if (!chunk || len == 0) return;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "tool_output");
    j_obj_set_str(o, "name", name ? name : "bash");
    Json *v = j_strn(chunk, len);
    j_obj_set(o, "delta", v);
    rpc_emit_event(r, o);
}

static void cb_retry(const char *reason, double wait_s, int attempt, int max_attempts, void *ud) {
    Rpc *r = ud;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "retry");
    j_obj_set_str(o, "reason", reason ? reason : "");
    j_obj_set_num(o, "wait_s", wait_s);
    j_obj_set_num(o, "attempt", (double)attempt);
    j_obj_set_num(o, "max_attempts", (double)max_attempts);
    if (max_attempts <= 0) j_obj_set_bool(o, "unbounded", 1);
    rpc_emit_event(r, o);
}

static void cb_usage(long turn, const Json *meta, void *ud) {
    Rpc *r = ud;
    pthread_mutex_lock(&r->mu);
    stats_from_meta(&r->stats, meta);
    r->stats.turn = turn;
    RpcStats st = r->stats;
    pthread_mutex_unlock(&r->mu);
    Json *o = j_obj();
    j_obj_set_str(o, "type", "usage");
    j_obj_set_num(o, "turn", (double)turn);
    j_obj_set_num(o, "context_tokens", (double)st.last_context_tokens);
    j_obj_set_num(o, "input_tokens", (double)st.input_tokens);
    j_obj_set_num(o, "cached_tokens", (double)st.cached_tokens);
    j_obj_set_num(o, "cache_write_tokens", (double)st.cache_write_tokens);
    j_obj_set_num(o, "output_tokens", (double)st.output_tokens);
    j_obj_set_num(o, "reasoning_tokens", (double)st.reasoning_tokens);
    j_obj_set_num(o, "cost_usd", st.cost_usd);
    j_obj_set_bool(o, "cost_known", st.cost_known);
    rpc_emit_event(r, o);
}

static void cb_context_edit(const Json *fields, void *ud) {
    Rpc *r = ud;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "context_edit");
    if (fields && fields->type == J_OBJ) {
        for (size_t i = 0; i < j_len(fields); i++)
            j_obj_set(o, fields->u.obj.mem[i].key, j_dup(fields->u.obj.mem[i].val));
    }
    rpc_emit_event(r, o);
}

static void cb_compaction(const char *kind, const Json *fields, void *ud) {
    Rpc *r = ud;
    Json *o = j_obj();
    j_obj_set_str(o, "type", kind ? kind : "compaction");
    if (fields && fields->type == J_OBJ) {
        for (size_t i = 0; i < j_len(fields); i++)
            j_obj_set(o, fields->u.obj.mem[i].key, j_dup(fields->u.obj.mem[i].val));
    }
    rpc_emit_event(r, o);
}

static void rpc_attach_callbacks(Rpc *r) {
    memset(&r->a->cb, 0, sizeof(r->a->cb));
    r->a->cb.ud = r;
    r->a->cb.model_call = cb_model_call;
    r->a->cb.delta = cb_delta;
    r->a->cb.tool_start = cb_tool_start;
    r->a->cb.tool_end = cb_tool_end;
    r->a->cb.tool_output = cb_tool_output;
    r->a->cb.retry = cb_retry;
    r->a->cb.usage = cb_usage;
    r->a->cb.context_edit = cb_context_edit;
    r->a->cb.compaction = cb_compaction;
    r->a->log_stderr = 0;
    r->a->quiet_stderr = 1;
}

/* ------------------------------------------------------------------ 队列与状态 */

static char *rpc_fu_pop_first_locked(Rpc *r) {
    if (r->n_fu <= 0) return NULL;
    char *out = r->follow_ups[0];
    memmove(&r->follow_ups[0], &r->follow_ups[1], (size_t)(r->n_fu - 1) * sizeof(char *));
    r->n_fu--;
    return out;
}

static Json *rpc_fu_json_locked(Rpc *r) {
    Json *arr = j_arr();
    for (int i = 0; i < r->n_fu; i++) j_arr_push(arr, j_str(r->follow_ups[i]));
    return arr;
}

static Json *rpc_queue_payload(Rpc *r) {
    Json *steer = agent_steer_queue_json(r->a);
    pthread_mutex_lock(&r->mu);
    Json *fu = rpc_fu_json_locked(r);
    pthread_mutex_unlock(&r->mu);
    Json *o = j_obj();
    j_obj_set(o, "steering", steer);
    j_obj_set(o, "followUp", fu);
    return o;
}

static void rpc_emit_queue_update(Rpc *r) {
    Json *o = rpc_queue_payload(r);
    j_obj_set_str(o, "type", "queue_update");
    rpc_emit_event(r, o);
}

static int rpc_fu_add(Rpc *r, const char *text) {
    if (!text || !*text) return 0;
    pthread_mutex_lock(&r->mu);
    if (r->n_fu == r->cap_fu) {
        r->cap_fu = r->cap_fu ? r->cap_fu * 2 : 4;
        r->follow_ups = xrealloc(r->follow_ups, (size_t)r->cap_fu * sizeof(char *));
    }
    r->follow_ups[r->n_fu++] = xstrdup(text);
    pthread_mutex_unlock(&r->mu);
    return 1;
}


/* ------------------------------------------------------------------ 工作线程 */

typedef struct {
    Rpc *r;
    char *text;
} RpcJob;

static void emit_result_event(Rpc *r, const char *status, const char *summary) {
    Json *o = j_obj();
    j_obj_set_str(o, "type", "result");
    j_obj_set_str(o, "status", status ? status : "error");
    j_obj_set_str(o, "summary", summary ? summary : "");
    j_obj_set_str(o, "session", r->a->root);
    j_obj_set_str(o, "model", r->a->cfg.model ? r->a->cfg.model : "");
    pthread_mutex_lock(&r->mu);
    RpcStats st = r->stats;
    pthread_mutex_unlock(&r->mu);
    Json *u = j_obj();
    j_obj_set_num(u, "model_calls", (double)st.model_calls);
    j_obj_set_num(u, "tool_calls", (double)st.tool_calls);
    j_obj_set_num(u, "input_tokens", (double)st.input_tokens);
    j_obj_set_num(u, "cached_tokens", (double)st.cached_tokens);
    j_obj_set_num(u, "cache_write_tokens", (double)st.cache_write_tokens);
    j_obj_set_num(u, "output_tokens", (double)st.output_tokens);
    j_obj_set_num(u, "cost_usd", st.cost_usd);
    j_obj_set(o, "usage", u);
    rpc_emit_event(r, o);
}

static void *rpc_worker_main(void *arg) {
    RpcJob *job = arg;
    Rpc *r = job->r;
    char *text = job->text;
    free(job);
    for (;;) {
        Json *ue = j_obj();
        j_obj_set_str(ue, "type", "user");
        j_obj_set_str(ue, "text", text ? text : "");
        rpc_emit_event(r, ue);
        Json *as = j_obj();
        j_obj_set_str(as, "type", "agent_start");
        rpc_emit_event(r, as);
        char *status = NULL, *summary = NULL;
        agent_submit_with_images(r->a, text ? text : "", NULL, 0, 0, &status, &summary);
        free(text);
        text = NULL;
        int replied = status && strcmp(status, "replied") == 0;
        emit_result_event(r, status, summary);
        pthread_mutex_lock(&r->mu);
        stats_from_meta(&r->stats, r->a->meta);
        char *next = NULL;
        if (replied && !r->shutdown && r->n_fu > 0) next = rpc_fu_pop_first_locked(r);
        pthread_mutex_unlock(&r->mu);
        if (!next) {
            Json *ae = j_obj();
            j_obj_set_str(ae, "type", "agent_end");
            j_obj_set_str(ae, "status", status ? status : "error");
            rpc_emit_event(r, ae);
            pthread_mutex_lock(&r->mu);
            r->running = 0;
            pthread_cond_broadcast(&r->done_cond);
            pthread_mutex_unlock(&r->mu);
            free(status);
            free(summary);
            break;
        }
        free(status);
        free(summary);
        rpc_emit_queue_update(r);
        text = next;
    }
    return NULL;
}

static void rpc_start_worker(Rpc *r, const char *text) {
    RpcJob *job = xcalloc(1, sizeof(*job));
    job->r = r;
    job->text = xstrdup(text ? text : "");
    pthread_mutex_lock(&r->mu);
    r->running = 1;
    pthread_mutex_unlock(&r->mu);
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, rpc_worker_main, job) != 0) {
        pthread_mutex_lock(&r->mu);
        r->running = 0;
        pthread_cond_broadcast(&r->done_cond);
        pthread_mutex_unlock(&r->mu);
        free(job->text);
        free(job);
        Json *e = j_obj();
        j_obj_set_str(e, "type", "result");
        j_obj_set_str(e, "status", "error");
        j_obj_set_str(e, "summary", "Could not start worker thread.");
        rpc_emit_event(r, e);
    }
    pthread_attr_destroy(&attr);
}

/* ------------------------------------------------------------------ 会话与配置辅助 */

static Agent *rpc_build_agent(Rpc *r, const Json *overrides, char **dir_out) {
    char cwdbuf[PATH_MAX];
    if (!getcwd(cwdbuf, sizeof(cwdbuf))) return NULL;
    char resolved[PATH_MAX];
    const char *cwd = realpath(cwdbuf, resolved) ? resolved : cwdbuf;
    Json *settings = settings_read();
    const char *prof = overrides ? j_get_str(overrides, "profile") : NULL;
    if (!prof || !*prof) prof = j_get_str(settings, "active_profile");
    if (prof && *prof) {
        char *perr = NULL;
        if (config_profile_merge_settings(settings, prof, &perr) != 0) {
            if (overrides && j_get_str(overrides, "profile")) {
                fprintf(stderr, "rpc: %s\n", perr ? perr : "unknown profile");
                free(perr);
                j_free(settings);
                return NULL;
            }
        }
        free(perr);
    }
    Json *ov = overrides ? j_dup(overrides) : j_obj();
    if (ov && ov->type == J_OBJ) j_obj_del(ov, "profile");
    Json *cfgjson = config_new_session_json(cwd, 0, settings, ov);
    j_free(ov);
    j_free(settings);
    if (!cfgjson) return NULL;
    const char *base_err = j_get_str(cfgjson, "api_base_error");
    if (base_err) {
        fprintf(stderr, "rpc: %s\n", base_err);
        j_free(cfgjson);
        return NULL;
    }
    j_obj_set_bool(cfgjson, "project_instructions", settings_trust(cwd) == 1);
    char *dir = session_create(cwd, 0, cfgjson);
    j_free(cfgjson);
    if (!dir) return NULL;
    Agent *a = agent_new(dir, 0);
    agent_start(a);
    if (dir_out) *dir_out = dir;
    else free(dir);
    (void)r;
    return a;
}

static int rpc_open_existing(Rpc *r, const char *dir) {
    if (!dir || !is_dir(dir)) return -1;
    agent_session_end(r->a);
    agent_reopen(r->a, dir, 0);
    rpc_attach_callbacks(r);
    free(r->dir);
    r->dir = xstrdup(dir);
    rpc_refresh_stats(r);
    return 0;
}

static void rpc_new_session(Rpc *r, const char *cwd_in, const char *title) {
    const char *cwd = cwd_in && *cwd_in ? cwd_in : (r->a->cfg.workdir && *r->a->cfg.workdir ? r->a->cfg.workdir : ".");
    Json *cfgjson = r->a->cfg.raw ? j_dup(r->a->cfg.raw) : NULL;
    if (!cfgjson || cfgjson->type != J_OBJ) {
        Json *settings = settings_read();
        cfgjson = config_new_session_json(cwd, 0, settings, NULL);
        j_free(settings);
    }
    int trust = settings_trust(cwd);
    if (trust < 0) trust = 0;
    j_obj_set_bool(cfgjson, "project_instructions", trust == 1);
    char *dir = session_create(cwd, 0, cfgjson);
    j_free(cfgjson);
    if (!dir) return;
    if (title && *title) session_set_title(dir, title);
    rpc_open_existing(r, dir);
    free(dir);
}

static Json *rpc_state_fields(Rpc *r) {
    Json *o = j_obj();
    pthread_mutex_lock(&r->mu);
    RpcStats st = r->stats;
    int running = r->running;
    Json *fu = rpc_fu_json_locked(r);
    pthread_mutex_unlock(&r->mu);
    j_obj_set_str(o, "model", r->a->cfg.model ? r->a->cfg.model : "");
    j_obj_set_str(o, "provider", r->a->cfg.provider ? r->a->cfg.provider : "");
    j_obj_set_str(o, "api_base", r->a->cfg.api_base ? r->a->cfg.api_base : "");
    j_obj_set_str(o, "thinking_level", r->a->cfg.reasoning_effort ? r->a->cfg.reasoning_effort : "");
    j_obj_set_str(o, "cwd", r->a->cfg.workdir ? r->a->cfg.workdir : "");
    j_obj_set_str(o, "session_path", r->a->root);
    SessionInfo info;
    memset(&info, 0, sizeof(info));
    session_read_info(r->a->root, &info);
    j_obj_set_str(o, "session_id", info.id ? info.id : "");
    j_obj_set_str(o, "session_name", info.title ? info.title : "");
    session_info_free(&info);
    j_obj_set_bool(o, "running", running);
    j_obj_set(o, "steering", agent_steer_queue_json(r->a));
    j_obj_set(o, "followUp", fu);
    j_obj_set_num(o, "turn", (double)st.turn);
    j_obj_set_num(o, "model_calls", (double)st.model_calls);
    j_obj_set_num(o, "input_tokens", (double)st.input_tokens);
    j_obj_set_num(o, "cached_tokens", (double)st.cached_tokens);
    j_obj_set_num(o, "output_tokens", (double)st.output_tokens);
    j_obj_set_num(o, "cost_usd", st.cost_usd);
    j_obj_set_num(o, "context_tokens", (double)st.last_context_tokens);
    j_obj_set_bool(o, "cost_known", st.cost_known);
    return o;
}

static const char *last_assistant_text(const Agent *a) {
    const char *out = "";
    for (size_t i = 0; i < j_len(a->items); i++) {
        Json *it = j_arr_get(a->items, i);
        if (!it || it->type != J_OBJ) continue;
        if (strcmp(j_get_str(it, "type") ? j_get_str(it, "type") : "", "message") != 0) continue;
        if (strcmp(j_get_str(it, "role") ? j_get_str(it, "role") : "", "assistant") != 0) continue;
        Json *content = j_get(it, "content");
        if (content && content->type == J_ARR) {
            for (size_t k = 0; k < j_len(content); k++) {
                Json *p = j_arr_get(content, k);
                const char *t = p && p->type == J_OBJ ? j_get_str(p, "type") : NULL;
                if (t && (strcmp(t, "output_text") == 0 || strcmp(t, "text") == 0)) {
                    const char *s = j_get_str(p, "text");
                    if (s) out = s;
                }
            }
        }
    }
    return out;
}

/* ------------------------------------------------------------------ 同步 bash 辅助 */

static int rpc_shell_bash(const char *cwd, const char *cmd, long timeout_s,
                          char **out_text, int *exit_code) {
    if (out_text) *out_text = NULL;
    if (exit_code) *exit_code = -1;
    if (timeout_s < 1) timeout_s = 120;
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        setpgid(0, 0);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); if (dn > 2) close(dn); }
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]); close(pfd[1]);
        if (cwd && *cwd && chdir(cwd) != 0) _exit(127);
        execlp("bash", "bash", "-lc", cmd ? cmd : "", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    setpgid(pid, pid);
    StrBuf sb;
    sb_init(&sb);
    double deadline = mono_now() + (double)timeout_s;
    int status = 0, rc = -1, killed = 0;
    while (1) {
        struct pollfd p = {.fd = pfd[0], .events = POLLIN};
        int pr = poll(&p, 1, 10);
        if (pr > 0 && (p.revents & (POLLIN | POLLHUP))) {
            char buf[4096];
            ssize_t n = read(pfd[0], buf, sizeof(buf));
            if (n > 0) sb_addn(&sb, buf, (size_t)n);
            else if (n == 0) { /* EOF */ }
        }
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            rc = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
            break;
        }
        if (mono_now() >= deadline) {
            killed = 1;
            kill(-pid, SIGTERM);
            usleep(50000);
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            rc = -1;
            break;
        }
    }
    /* 读取剩余输出 */
    for (;;) {
        struct pollfd p = {.fd = pfd[0], .events = POLLIN};
        if (poll(&p, 1, 5) <= 0) break;
        char buf[4096];
        ssize_t n = read(pfd[0], buf, sizeof(buf));
        if (n > 0) sb_addn(&sb, buf, (size_t)n);
        else break;
    }
    close(pfd[0]);
    if (out_text) *out_text = sb_detach(&sb); else sb_free(&sb);
    if (exit_code) *exit_code = rc;
    return killed ? -2 : 0;
}

/* ------------------------------------------------------------------ 命令处理 */

static void rpc_cmd_prompt(Rpc *r, Json *id, const Json *cmd) {
    const char *text = j_get_str(cmd, "text");
    if (!text) text = j_get_str(cmd, "message");
    if (!text || !*text) { rpc_error(r, id, "prompt", "prompt needs a non-empty `text`"); return; }
    const char *behavior = j_get_str(cmd, "streamingBehavior");
    if (!behavior) behavior = j_get_str(cmd, "streaming_behavior");
    pthread_mutex_lock(&r->mu);
    int busy = r->running;
    pthread_mutex_unlock(&r->mu);
    if (busy) {
        if (behavior && strcmp(behavior, "steer") == 0) {
            agent_queue_user_text(r->a, text);
            rpc_ok(r, id, "prompt", NULL);
            rpc_emit_queue_update(r);
        } else if (behavior && (strcmp(behavior, "follow_up") == 0 || strcmp(behavior, "followUp") == 0)) {
            rpc_fu_add(r, text);
            rpc_ok(r, id, "prompt", NULL);
            rpc_emit_queue_update(r);
        } else {
            rpc_error(r, id, "prompt", "A prompt is already running (use steer/follow_up or abort).");
        }
        return;
    }
    Json *f = j_obj();
    j_obj_set_bool(f, "started", 1);
    rpc_ok(r, id, "prompt", f);
    rpc_start_worker(r, text);
}

static void rpc_cmd_steer(Rpc *r, Json *id, const Json *cmd) {
    const char *text = j_get_str(cmd, "text");
    if (!text || !*text) { rpc_error(r, id, "steer", "steer needs a non-empty `text`"); return; }
    pthread_mutex_lock(&r->mu);
    int busy = r->running;
    pthread_mutex_unlock(&r->mu);
    if (!busy) {
        /* 空闲时按普通 prompt 启动，与 cpi 的宽松行为一致 */
        Json *f = j_obj();
        j_obj_set_bool(f, "started", 1);
        rpc_ok(r, id, "steer", f);
        rpc_start_worker(r, text);
        return;
    }
    agent_queue_user_text(r->a, text);
    rpc_ok(r, id, "steer", NULL);
    rpc_emit_queue_update(r);
}

static void rpc_cmd_follow_up(Rpc *r, Json *id, const Json *cmd) {
    const char *text = j_get_str(cmd, "text");
    if (!text || !*text) { rpc_error(r, id, "follow_up", "follow_up needs a non-empty `text`"); return; }
    rpc_fu_add(r, text);
    rpc_ok(r, id, "follow_up", NULL);
    rpc_emit_queue_update(r);
}

static void rpc_cmd_clear_queue(Rpc *r, Json *id, const Json *cmd) {
    (void)cmd;
    Json *steer = agent_clear_steer_queue(r->a);
    pthread_mutex_lock(&r->mu);
    Json *fu = rpc_fu_json_locked(r);
    for (int i = 0; i < r->n_fu; i++) free(r->follow_ups[i]);
    free(r->follow_ups);
    r->follow_ups = NULL;
    r->n_fu = r->cap_fu = 0;
    pthread_mutex_unlock(&r->mu);
    Json *f = j_obj();
    j_obj_set(f, "steering", steer);
    j_obj_set(f, "followUp", fu);
    rpc_ok(r, id, "clear_queue", f);
    rpc_emit_queue_update(r);
}

static void rpc_cmd_get_state(Rpc *r, Json *id) {
    Json *st = rpc_state_fields(r);
    rpc_ok(r, id, "get_state", st);
}

static void rpc_cmd_set_model(Rpc *r, Json *id, const Json *cmd) {
    pthread_mutex_lock(&r->mu);
    int busy = r->running;
    pthread_mutex_unlock(&r->mu);
    if (busy) { rpc_error(r, id, "set_model", "Cannot change model while a prompt is running."); return; }
    const char *model = j_get_str(cmd, "model");
    if (!model || !*model) { rpc_error(r, id, "set_model", "set_model needs `model`"); return; }
    const char *provider = j_get_str(cmd, "provider");
    if (provider && *provider && !provider_valid_name(provider)) {
        rpc_error(r, id, "set_model", "Unknown provider.");
        return;
    }
    char *old = xstrdup(r->a->cfg.model ? r->a->cfg.model : "");
    if (provider && *provider) {
        free(r->a->cfg.provider);
        r->a->cfg.provider = xstrdup(provider);
        const char *base = j_get_str(cmd, "api_base");
        if (base && *base) { free(r->a->cfg.api_base); r->a->cfg.api_base = xstrdup(base); }
        const char *env = j_get_str(cmd, "api_key_env");
        if (env && *env) { free(r->a->cfg.api_key_env); r->a->cfg.api_key_env = xstrdup(env); }
    }
    free(r->a->cfg.model);
    r->a->cfg.model = xstrdup(model);
    config_apply_gateway_route(&r->a->cfg, model);
    if (strcmp(old, model) != 0) config_apply_model_switch(&r->a->cfg, model);
    char *note = xasprintf("[harness] the person switched the model from %s to %s.", old, model);
    agent_add_note(r->a, note);
    free(note);
    Json *jf = j_obj();
    j_obj_set_str(jf, "model", model);
    j_obj_set_str(jf, "before", old);
    j_obj_set_str(jf, "after", model);
    agent_journal(r->a, "api_switch", jf);
    free(old);
    agent_save_config(r->a);
    agent_save_transcript(r->a, 1);
    agent_save_meta(r->a);
    Json *f = j_obj();
    j_obj_set_str(f, "model", r->a->cfg.model);
    j_obj_set_str(f, "provider", r->a->cfg.provider ? r->a->cfg.provider : "");
    j_obj_set_num(f, "context_window", (double)r->a->cfg.context_window);
    rpc_ok(r, id, "set_model", f);
}

static int rpc_available_thinking_levels(const Agent *a, char ***levels_out) {
    int n = 0, cap = 8;
    char **out = xmalloc((size_t)cap * sizeof(char *));
    char *s = config_model_efforts(&a->cfg, a->cfg.model);
    if (s && *s) {
        char *copy = xstrdup(s), *save = NULL;
        for (char *tok = strtok_r(copy, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
            if (n == cap) { cap *= 2; out = xrealloc(out, (size_t)cap * sizeof(char *)); }
            out[n++] = xstrdup(tok);
        }
        free(copy);
    } else {
        const char *def[] = {"none", "low", "medium", "high", "xhigh", "max", NULL};
        for (int i = 0; def[i]; i++) {
            if (n == cap) { cap *= 2; out = xrealloc(out, (size_t)cap * sizeof(char *)); }
            out[n++] = xstrdup(def[i]);
        }
    }
    if (config_supports_persistent(&a->cfg, a->cfg.model)) {
        if (n == cap) { cap *= 2; out = xrealloc(out, (size_t)cap * sizeof(char *)); }
        out[n++] = xstrdup("persistent");
    }
    free(s);
    *levels_out = out;
    return n;
}

static void rpc_set_level(Rpc *r, Json *id, const char *command, const char *level) {
    if (!level || !*level) { rpc_error(r, id, command, "thinking level missing"); return; }
    if (strcmp(level, "persistent") == 0) {
        if (!config_supports_persistent(&r->a->cfg, r->a->cfg.model)) {
            rpc_error(r, id, command, "persistent requires gpt-6.3-astra on openai-responses with API key and no gateway");
            return;
        }
        free(r->a->cfg.reasoning_effort);
        r->a->cfg.reasoning_effort = xstrdup("persistent");
    } else {
        static const char *valid[] = {"none", "low", "medium", "high", "xhigh", "max", NULL};
        int ok = 0;
        for (int i = 0; valid[i]; i++) if (strcmp(valid[i], level) == 0) ok = 1;
        if (!ok) { rpc_error(r, id, command, "unknown thinking level"); return; }
        char *fit = config_fit_effort(&r->a->cfg, r->a->cfg.model, level);
        free(r->a->cfg.reasoning_effort);
        r->a->cfg.reasoning_effort = fit ? fit : xstrdup(level);
    }
    agent_save_config(r->a);
    Json *f = j_obj();
    j_obj_set_str(f, "thinking_level", r->a->cfg.reasoning_effort ? r->a->cfg.reasoning_effort : "");
    rpc_ok(r, id, command, f);
}

static void rpc_cmd_cycle_thinking(Rpc *r, Json *id, const Json *cmd) {
    (void)cmd;
    pthread_mutex_lock(&r->mu);
    int busy = r->running;
    pthread_mutex_unlock(&r->mu);
    if (busy) { rpc_error(r, id, "cycle_thinking_level", "busy"); return; }
    char **levels = NULL;
    int n = rpc_available_thinking_levels(r->a, &levels);
    int cur = 0;
    const char *now = r->a->cfg.reasoning_effort ? r->a->cfg.reasoning_effort : "";
    for (int i = 0; i < n; i++) if (strcmp(levels[i], now) == 0) { cur = i; break; }
    const char *next = n > 0 ? levels[(cur + 1) % n] : "high";
    char *next_copy = xstrdup(next);
    for (int i = 0; i < n; i++) free(levels[i]);
    free(levels);
    rpc_set_level(r, id, "cycle_thinking_level", next_copy);
    free(next_copy);
}

static void rpc_cmd_levels(Rpc *r, Json *id) {
    char **levels = NULL;
    int n = rpc_available_thinking_levels(r->a, &levels);
    Json *arr = j_arr();
    for (int i = 0; i < n; i++) {
        j_arr_push(arr, j_str(levels[i]));
        free(levels[i]);
    }
    free(levels);
    Json *f = j_obj();
    j_obj_set_str(f, "thinking_level", r->a->cfg.reasoning_effort ? r->a->cfg.reasoning_effort : "");
    j_obj_set(f, "levels", arr);
    rpc_ok(r, id, "get_available_thinking_levels", f);
}

static void rpc_cmd_available_models(Rpc *r, Json *id, const Json *cmd) {
    (void)cmd;
    Json *arr = j_arr();
    const char *seen = NULL;
    (void)seen;
    /* 内置价格表模型 + 当前模型 */
    size_t np = sizeof(SL_PRICES) / sizeof(SL_PRICES[0]);
    for (size_t i = 0; i < np; i++) {
        Json *m = j_obj();
        j_obj_set_str(m, "id", SL_PRICES[i].name);
        j_obj_set_str(m, "provider", r->a->cfg.provider ? r->a->cfg.provider : SL_PROVIDER_RESPONSES);
        long long cw = context_window_for_model(SL_PRICES[i].name);
        if (cw > 0) j_obj_set_num(m, "contextWindow", (double)cw);
        j_arr_push(arr, m);
    }
    if (r->a->cfg.model && *r->a->cfg.model) {
        int found = 0;
        for (size_t i = 0; i < j_len(arr); i++) {
            const char *idv = j_get_str(j_arr_get(arr, i), "id");
            if (idv && strcmp(idv, r->a->cfg.model) == 0) { found = 1; break; }
        }
        if (!found) {
            Json *m = j_obj();
            j_obj_set_str(m, "id", r->a->cfg.model);
            j_obj_set_str(m, "provider", r->a->cfg.provider ? r->a->cfg.provider : "");
            if (r->a->cfg.context_window > 0) j_obj_set_num(m, "contextWindow", (double)r->a->cfg.context_window);
            j_arr_push(arr, m);
        }
    }
    Json *f = j_obj();
    j_obj_set(f, "models", arr);
    rpc_ok(r, id, "get_available_models", f);
}

static void rpc_cmd_compact(Rpc *r, Json *id, const Json *cmd) {
    (void)cmd;
    pthread_mutex_lock(&r->mu);
    int busy = r->running;
    pthread_mutex_unlock(&r->mu);
    if (busy) { rpc_error(r, id, "compact", "Cannot compact while a prompt is running."); return; }
    char *err = NULL;
    int rc = agent_compact_now(r->a, &err);
    rpc_refresh_stats(r);
    if (!rc) {
        rpc_error(r, id, "compact", err ? err : "compaction failed");
        free(err);
        return;
    }
    free(err);
    Json *f = j_obj();
    j_obj_set_bool(f, "compacted", 1);
    j_obj_set_num(f, "context_tokens", (double)r->stats.last_context_tokens);
    rpc_ok(r, id, "compact", f);
}

static void rpc_cmd_export_html(Rpc *r, Json *id, const Json *cmd) {
    pthread_mutex_lock(&r->mu);
    int busy = r->running;
    pthread_mutex_unlock(&r->mu);
    if (busy) { rpc_error(r, id, "export_html", "busy"); return; }
    char *html = session_export_html(r->a->root);
    if (!html) { rpc_error(r, id, "export_html", "could not export session"); return; }
    const char *path = j_get_str(cmd, "path");
    Json *f = j_obj();
    if (path && *path) {
        if (write_file(path, html, strlen(html)) != 0) {
            free(html);
            rpc_error(r, id, "export_html", "could not write output file");
            return;
        }
        j_obj_set_str(f, "path", path);
    }
    j_obj_set_str(f, "html", html);
    free(html);
    rpc_ok(r, id, "export_html", f);
}

static void rpc_cmd_get_commands(Rpc *r, Json *id) {
    static const char *const cmds[] = {
        "prompt", "steer", "follow_up", "abort", "clear_queue", "bash", "abort_bash",
        "get_state", "get_messages", "get_last_assistant_text", "get_session_stats",
        "get_available_models", "set_model", "set_thinking_level", "cycle_thinking_level",
        "get_available_thinking_levels", "new_session", "switch_session", "fork_session",
        "clone_session", "set_session_name", "compact", "set_auto_compaction", "set_auto_retry",
        "export_html", "get_commands", NULL
    };
    Json *arr = j_arr();
    for (int i = 0; cmds[i]; i++) {
        Json *o = j_obj();
        j_obj_set_str(o, "name", cmds[i]);
        j_arr_push(arr, o);
    }
    Json *f = j_obj();
    j_obj_set(f, "commands", arr);
    rpc_ok(r, id, "get_commands", f);
}

static void rpc_dispatch(Rpc *r, Json *cmd, Json *id) {
    const char *type_act = j_get_str(cmd, "type");
    /* `type` 优先：允许 {"type":"bash","command":"ls"}；旧客户端可用 {"command":"bash",...} */
    const char *action = type_act ? type_act : j_get_str(cmd, "command");
    if (!action) { rpc_error(r, id, "", "missing `command` (or `type`)"); return; }

    if (strcmp(action, "prompt") == 0) { rpc_cmd_prompt(r, id, cmd); return; }
    if (strcmp(action, "steer") == 0) { rpc_cmd_steer(r, id, cmd); return; }
    if (strcmp(action, "follow_up") == 0 || strcmp(action, "followUp") == 0) { rpc_cmd_follow_up(r, id, cmd); return; }
    if (strcmp(action, "clear_queue") == 0) { rpc_cmd_clear_queue(r, id, cmd); return; }
    if (strcmp(action, "abort") == 0) {
        agent_request_cancel();
        rpc_ok(r, id, "abort", NULL);
        return;
    }
    if (strcmp(action, "abort_bash") == 0) { rpc_ok(r, id, "abort_bash", NULL); return; }
    if (strcmp(action, "bash") == 0) {
        const char *command = j_get_str(cmd, "command_text");
        if (!command) command = j_get_str(cmd, "cmd");
        if (!command && type_act) command = j_get_str(cmd, "command");
        if (!command) {
            /* 兼容旧写法：{"command":"bash","args":{"command":"..."}} 或 args 为字符串 */
            Json *a = j_get(cmd, "args");
            if (a && a->type == J_OBJ) command = j_get_str(a, "command");
            else if (a && a->type == J_STR) command = a->u.str;
        }
        if (!command || !*command) { rpc_error(r, id, "bash", "bash needs `command` (use {\"type\":\"bash\",\"command\":\"...\"})"); return; }
        long timeout = (long)j_get_num(cmd, "timeout_s", 120);
        char *out = NULL;
        int code = -1;
        int rc = rpc_shell_bash(r->a->cfg.workdir, command, timeout, &out, &code);
        Json *f = j_obj();
        j_obj_set_str(f, "output", out ? out : "");
        j_obj_set_num(f, "exit_code", (double)code);
        if (rc == -2) j_obj_set_bool(f, "timed_out", 1);
        free(out);
        rpc_ok(r, id, "bash", f);
        return;
    }
    if (strcmp(action, "get_state") == 0) { rpc_cmd_get_state(r, id); return; }
    if (strcmp(action, "get_available_models") == 0 || strcmp(action, "get_models") == 0) {
        rpc_cmd_available_models(r, id, cmd);
        return;
    }
    if (strcmp(action, "get_available_thinking_levels") == 0) { rpc_cmd_levels(r, id); return; }

    pthread_mutex_lock(&r->mu);
    int busy = r->running;
    pthread_mutex_unlock(&r->mu);

    if (strcmp(action, "get_messages") == 0) {
        if (busy) { rpc_error(r, id, action, "busy"); return; }
        Json *f = j_obj();
        j_obj_set(f, "messages", j_dup(r->a->items));
        rpc_ok(r, id, action, f);
        return;
    }
    if (strcmp(action, "get_last_assistant_text") == 0) {
        if (busy) { rpc_error(r, id, action, "busy"); return; }
        Json *f = j_obj();
        j_obj_set_str(f, "text", last_assistant_text(r->a));
        rpc_ok(r, id, action, f);
        return;
    }
    if (strcmp(action, "get_session_stats") == 0) {
        Json *f = j_obj();
        pthread_mutex_lock(&r->mu);
        RpcStats st = r->stats;
        pthread_mutex_unlock(&r->mu);
        j_obj_set_num(f, "turn", (double)st.turn);
        j_obj_set_num(f, "model_calls", (double)st.model_calls);
        j_obj_set_num(f, "tool_calls", (double)st.tool_calls);
        j_obj_set_num(f, "bash_calls", (double)st.bash_calls);
        j_obj_set_num(f, "input_tokens", (double)st.input_tokens);
        j_obj_set_num(f, "cached_tokens", (double)st.cached_tokens);
        j_obj_set_num(f, "cache_write_tokens", (double)st.cache_write_tokens);
        j_obj_set_num(f, "output_tokens", (double)st.output_tokens);
        j_obj_set_num(f, "reasoning_tokens", (double)st.reasoning_tokens);
        j_obj_set_num(f, "cost_usd", st.cost_usd);
        j_obj_set_bool(f, "cost_known", st.cost_known);
        rpc_ok(r, id, action, f);
        return;
    }
    if (strcmp(action, "set_model") == 0) { rpc_cmd_set_model(r, id, cmd); return; }
    if (strcmp(action, "set_thinking_level") == 0) {
        if (busy) { rpc_error(r, id, action, "busy"); return; }
        rpc_set_level(r, id, action, j_get_str(cmd, "level"));
        return;
    }
    if (strcmp(action, "cycle_thinking_level") == 0) { rpc_cmd_cycle_thinking(r, id, cmd); return; }
    if (strcmp(action, "compact") == 0) { rpc_cmd_compact(r, id, cmd); return; }
    if (strcmp(action, "export_html") == 0) { rpc_cmd_export_html(r, id, cmd); return; }
    if (strcmp(action, "get_commands") == 0) { rpc_cmd_get_commands(r, id); return; }

    if (strcmp(action, "new_session") == 0) {
        if (busy) { rpc_error(r, id, action, "busy"); return; }
        rpc_new_session(r, j_get_str(cmd, "cwd"), j_get_str(cmd, "name") ? j_get_str(cmd, "name") : j_get_str(cmd, "title"));
        rpc_session_event(r, 0);
        Json *f = rpc_state_fields(r);
        rpc_ok(r, id, action, f);
        return;
    }
    if (strcmp(action, "switch_session") == 0 || strcmp(action, "load_session") == 0) {
        if (busy) { rpc_error(r, id, action, "busy"); return; }
        const char *sid = j_get_str(cmd, "id");
        if (!sid) sid = j_get_str(cmd, "sessionId");
        if (!sid) sid = j_get_str(cmd, "path");
        if (!sid || !*sid) { rpc_error(r, id, action, "switch_session needs `id` or `sessionId`"); return; }
        char *dir = NULL;
        if (strchr(sid, '/')) dir = xstrdup(sid);
        else {
            int matches = 0;
            char *resolved = session_resolve(sid, &matches);
            if (!resolved) {
                rpc_error(r, id, action, matches > 1 ? "ambiguous session id" : "session not found");
                return;
            }
            dir = resolved;
        }
        if (rpc_open_existing(r, dir) != 0) {
            rpc_error(r, id, action, "session directory not found");
            free(dir);
            return;
        }
        free(dir);
        rpc_session_event(r, 1);
        Json *f = rpc_state_fields(r);
        rpc_ok(r, id, action, f);
        return;
    }
    if (strcmp(action, "fork_session") == 0 || strcmp(action, "clone_session") == 0 || strcmp(action, "clone") == 0) {
        if (busy) { rpc_error(r, id, action, "busy"); return; }
        char *dir = session_fork(r->a->root);
        if (!dir) { rpc_error(r, id, action, "could not fork session"); return; }
        rpc_open_existing(r, dir);
        free(dir);
        rpc_session_event(r, 1);
        Json *f = rpc_state_fields(r);
        rpc_ok(r, id, action, f);
        return;
    }
    if (strcmp(action, "set_session_name") == 0) {
        const char *name = j_get_str(cmd, "name");
        if (!name) name = j_get_str(cmd, "title");
        if (!name) { rpc_error(r, id, action, "set_session_name needs `name`"); return; }
        session_set_title(r->a->root, name);
        Json *f = j_obj();
        j_obj_set_str(f, "name", name);
        rpc_ok(r, id, action, f);
        return;
    }
    if (strcmp(action, "set_auto_compaction") == 0) {
        if (busy) { rpc_error(r, id, action, "busy"); return; }
        int enabled = j_get_bool(cmd, "enabled", 1);
        Json *raw = r->a->cfg.raw;
        Json *rc = raw && raw->type == J_OBJ ? j_get(raw, "compaction") : NULL;
        if (!rc || rc->type != J_OBJ) {
            rc = j_obj();
            if (raw && raw->type == J_OBJ) j_obj_set(raw, "compaction", rc);
            else { j_free(rc); rc = NULL; }
        }
        if (rc) j_obj_set_bool(rc, "enabled", enabled);
        if (r->a->cfg.compaction) j_free(r->a->cfg.compaction);
        r->a->cfg.compaction = rc ? j_dup(rc) : j_obj();
        if (r->a->cfg.compaction && r->a->cfg.compaction->type == J_OBJ && !j_get(r->a->cfg.compaction, "enabled"))
            j_obj_set_bool(r->a->cfg.compaction, "enabled", enabled);
        agent_save_config(r->a);
        Json *f = j_obj();
        j_obj_set_bool(f, "enabled", enabled);
        rpc_ok(r, id, action, f);
        return;
    }
    if (strcmp(action, "set_auto_retry") == 0) {
        if (busy) { rpc_error(r, id, action, "busy"); return; }
        int enabled = j_get_bool(cmd, "enabled", 1);
        r->a->cfg.request_max_retries = enabled ? 4 : 0;
        r->a->cfg.stream_max_retries = enabled ? 5 : 0;
        r->a->cfg.unbounded_connection_retries = enabled ? 1 : 0;
        agent_save_config(r->a);
        Json *f = j_obj();
        j_obj_set_bool(f, "enabled", enabled);
        rpc_ok(r, id, action, f);
        return;
    }
    rpc_error(r, id, action, "unknown command");
}

int rpc_run(const Json *overrides) {
    Rpc r;
    memset(&r, 0, sizeof(r));
    r.overrides = overrides;
    pthread_mutex_init(&r.mu, NULL);
    pthread_mutex_init(&r.out_mu, NULL);
    pthread_cond_init(&r.done_cond, NULL);
    r.a = rpc_build_agent(&r, overrides, &r.dir);
    if (!r.a) {
        pthread_cond_destroy(&r.done_cond);
        pthread_mutex_destroy(&r.out_mu);
        pthread_mutex_destroy(&r.mu);
        return 1;
    }
    rpc_attach_callbacks(&r);
    rpc_refresh_stats(&r);
    rpc_session_event(&r, 0);

    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n == 0) continue;
        if (n > 16 * 1024 * 1024) {
            Json *err = j_obj();
            j_obj_set_str(err, "type", "rpc_response");
            j_obj_set_null(err, "id");
            j_obj_set_str(err, "command", "");
            j_obj_set_bool(err, "success", 0);
            j_obj_set_str(err, "error", "RPC message exceeds 16 MiB");
            rpc_out_json(&r, err);
            break;
        }
        char *perr = NULL;
        Json *cmd = j_parse(line, (size_t)n, &perr);
        if (!cmd || cmd->type != J_OBJ) {
            Json *resp = j_obj();
            j_obj_set_str(resp, "type", "rpc_response");
            j_obj_set_null(resp, "id");
            j_obj_set_str(resp, "command", "");
            j_obj_set_bool(resp, "success", 0);
            char *msg = xasprintf("parse error%s%s%s", perr ? ": " : "", perr ? perr : "", perr ? "" : "");
            j_obj_set_str(resp, "error", msg);
            free(msg);
            free(perr);
            rpc_out_json(&r, resp);
            j_free(cmd);
            continue;
        }
        Json *id = j_get(cmd, "id");
        rpc_dispatch(&r, cmd, id);
        j_free(cmd);
    }
    free(line);
    pthread_mutex_lock(&r.mu);
    r.shutdown = 1;
    if (r.running) {
        agent_request_cancel();
        while (r.running) pthread_cond_wait(&r.done_cond, &r.mu);
    }
    pthread_mutex_unlock(&r.mu);
    pthread_mutex_lock(&r.mu);
    for (int i = 0; i < r.n_fu; i++) free(r.follow_ups[i]);
    free(r.follow_ups);
    r.n_fu = r.cap_fu = 0;
    pthread_mutex_unlock(&r.mu);
    agent_free(r.a);
    free(r.dir);
    pthread_cond_destroy(&r.done_cond);
    pthread_mutex_destroy(&r.out_mu);
    pthread_mutex_destroy(&r.mu);
    return 0;
}
