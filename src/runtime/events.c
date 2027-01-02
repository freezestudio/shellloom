#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "events.h"
#include "session.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct EventStream {
    Agent *a;
};

static void emit(Json *obj) {
    char *line = j_stringify_compact(obj);
    j_free(obj);
    if (!line) return;
    fputs(line, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    free(line);
}


static void on_session_start(int resumed, void *ud) {
    EventStream *ev = ud;
    const Agent *a = ev->a;
    SessionInfo info;
    session_read_info(a->root, &info);
    Json *o = j_obj();
    j_obj_set_str(o, "type", "session");
    j_obj_set_num(o, "schema", 1);
    j_obj_set_str(o, "id", info.id ? info.id : "");
    j_obj_set_str(o, "path", a->root);
    j_obj_set_str(o, "version", SL_VERSION);
    j_obj_set_bool(o, "resumed", resumed ? 1 : 0);
    j_obj_set_str(o, "cwd", (a->cfg.workdir && *a->cfg.workdir) ? a->cfg.workdir : (info.cwd ? info.cwd : ""));
    j_obj_set_str(o, "created", info.created ? info.created : "");
    j_obj_set_str(o, "model", a->cfg.model ? a->cfg.model : "");
    j_obj_set_str(o, "provider", a->cfg.provider ? a->cfg.provider : "");
    j_obj_set_str(o, "api_base", a->cfg.api_base ? a->cfg.api_base : "");
    j_obj_set_bool(o, "interactive", 0);
    session_info_free(&info);
    emit(o);
}

static void on_model_call(long turn, void *ud) {
    (void)ud;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "model_call");
    j_obj_set_num(o, "turn", (double)turn);
    emit(o);
}

static void on_delta(const char *kind, const char *text, void *ud) {
    (void)ud;
    if (!text) return;
    const char *type = "text";
    if (kind && strcmp(kind, "reasoning") == 0) type = "reasoning";
    else if (kind && *kind && strcmp(kind, "text") != 0) return;
    if (!*text) return;
    Json *o = j_obj();
    j_obj_set_str(o, "type", type);
    j_obj_set_str(o, "delta", text);
    emit(o);
}

static void on_tool_start(const char *name, const Json *args, const char *output_path, void *ud) {
    EventStream *ev = ud;
    (void)ev;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "tool_start");
    j_obj_set_str(o, "name", name ? name : "");
    j_obj_set(o, "args", args ? j_dup(args) : j_obj());
    if (output_path && *output_path) j_obj_set_str(o, "output_path", output_path);
    emit(o);
}

static void on_tool_end(const char *name, const Json *args, const char *result, void *ud) {
    (void)args;
    EventStream *ev = ud;
    (void)ev;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "tool_end");
    j_obj_set_str(o, "name", name ? name : "");
    j_obj_set_str(o, "result", result ? result : "");
    emit(o);
}

static void on_tool_output(const char *name, const char *chunk, size_t len, void *ud) {
    (void)ud;
    if (!chunk || len == 0) return;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "tool_output");
    j_obj_set_str(o, "name", name ? name : "bash");
    char *text = xstrndup(chunk, len);
    j_obj_set_str(o, "delta", text);
    free(text);
    emit(o);
}

static void on_retry(const char *reason, double wait_s, int attempt, int max_attempts, void *ud) {
    EventStream *ev = ud;
    (void)ev;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "retry");
    j_obj_set_str(o, "reason", reason ? reason : "");
    j_obj_set_num(o, "wait_s", wait_s);
    j_obj_set_num(o, "attempt", (double)attempt);
    j_obj_set_num(o, "max_attempts", (double)max_attempts);
    if (max_attempts <= 0) j_obj_set_bool(o, "unbounded", 1);
    emit(o);
}

static void add_usage_fields(Json *o, const Json *meta) {
    j_obj_set_num(o, "context_tokens", j_get_num(meta, "last_context_tokens", 0));
    j_obj_set_num(o, "input_tokens", j_get_num(meta, "input_tokens", 0));
    j_obj_set_num(o, "cached_tokens", j_get_num(meta, "cached_tokens", 0));
    j_obj_set_num(o, "cache_write_tokens", j_get_num(meta, "cache_write_tokens", 0));
    j_obj_set_num(o, "output_tokens", j_get_num(meta, "output_tokens", 0));
    j_obj_set_num(o, "reasoning_tokens", j_get_num(meta, "reasoning_tokens", 0));
    j_obj_set_num(o, "cost_usd", j_get_num(meta, "cost_usd", 0));
    j_obj_set_bool(o, "cost_known", j_get_bool(meta, "cost_known", 1));
    j_obj_set_num(o, "model_latency_s", j_get_num(meta, "model_latency_s", 0));
    j_obj_set_num(o, "last_model_latency_s", j_get_num(meta, "last_model_latency_s", 0));
    j_obj_set_num(o, "last_first_token_s", j_get_num(meta, "last_first_token_s", -1));
    j_obj_set_num(o, "tool_time_s", j_get_num(meta, "tool_time_s", 0));
    j_obj_set_num(o, "tool_failures", j_get_num(meta, "tool_failures", 0));
    j_obj_set_num(o, "compactions", j_get_num(meta, "compactions", 0));
}

static void on_usage(long turn, const Json *meta, void *ud) {
    EventStream *ev = ud;
    (void)ev;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "usage");
    j_obj_set_num(o, "turn", (double)turn);
    add_usage_fields(o, meta);
    emit(o);
}

static void on_compaction(const char *kind, const Json *fields, void *ud) {
    EventStream *ev = ud;
    (void)ev;
    Json *o = j_obj();
    j_obj_set_str(o, "type", kind ? kind : "compaction");
    if (fields && fields->type == J_OBJ) {
        for (size_t i = 0; i < fields->u.obj.len; i++) {
            j_obj_set(o, fields->u.obj.mem[i].key, j_dup(fields->u.obj.mem[i].val));
        }
    }
    emit(o);
}

static void on_context_edit(const Json *fields, void *ud) {
    EventStream *ev = ud;
    (void)ev;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "context_edit");
    if (fields && fields->type == J_OBJ) {
        for (size_t i = 0; i < fields->u.obj.len; i++) {
            j_obj_set(o, fields->u.obj.mem[i].key, j_dup(fields->u.obj.mem[i].val));
        }
    }
    emit(o);
}

EventStream *events_attach(Agent *a) {
    EventStream *ev = xcalloc(1, sizeof(*ev));
    ev->a = a;
    memset(&a->cb, 0, sizeof(a->cb));
    a->cb.ud = ev;
    a->cb.session_start = on_session_start;
    a->cb.model_call = on_model_call;
    a->cb.delta = on_delta;
    a->cb.tool_start = on_tool_start;
    a->cb.tool_end = on_tool_end;
    a->cb.tool_output = on_tool_output;
    a->cb.retry = on_retry;
    a->cb.usage = on_usage;
    a->cb.context_edit = on_context_edit;
    a->cb.compaction = on_compaction;
    a->quiet_stderr = 1;
    return ev;
}

void events_free(EventStream *ev) {
    free(ev);
}

void events_result(const Agent *a, const char *status, const char *summary, int exit_code) {
    (void)exit_code;
    Json *o = j_obj();
    j_obj_set_str(o, "type", "result");
    j_obj_set_str(o, "status", status ? status : "error");
    j_obj_set_str(o, "summary", summary ? summary : "");
    if (a) {
        const Json *meta = a->meta;
        j_obj_set_str(o, "session", a->root);
        j_obj_set_str(o, "model", a->cfg.model ? a->cfg.model : "");
        Json *u = j_obj();
        j_obj_set_num(u, "model_calls", j_get_num(meta, "model_calls", 0));
        j_obj_set_num(u, "tool_calls", j_get_num(meta, "tool_calls", 0));
        j_obj_set_num(u, "input_tokens", j_get_num(meta, "input_tokens", 0));
        j_obj_set_num(u, "cached_tokens", j_get_num(meta, "cached_tokens", 0));
        j_obj_set_num(u, "cache_write_tokens", j_get_num(meta, "cache_write_tokens", 0));
        j_obj_set_num(u, "output_tokens", j_get_num(meta, "output_tokens", 0));
        j_obj_set_num(u, "cost_usd", j_get_num(meta, "cost_usd", 0));
        j_obj_set(o, "usage", u);
    }
    emit(o);
}

void events_result_error(const char *summary, const char *error_code) {
    Json *o = j_obj();
    j_obj_set_str(o, "type", "result");
    j_obj_set_str(o, "status", "error");
    j_obj_set_str(o, "summary", summary ? summary : "");
    if (error_code && *error_code) j_obj_set_str(o, "error_code", error_code);
    emit(o);
}
