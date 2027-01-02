/* shellloom — ShellLoom 配置/设置的 JSON Schema 描述与校验辅助。 */
#include "config.h"
#include "schema.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

static void prop_types(Json *props, const char *key, const char *const *types, int nt) {
    Json *s = j_obj();
    if (nt == 1) j_obj_set_str(s, "type", types[0]);
    else {
        Json *arr = j_arr();
        for (int i = 0; i < nt; i++) j_arr_push(arr, j_str(types[i]));
        j_obj_set(s, "type", arr);
    }
    j_obj_set(props, key, s);
}

static void prop_type(Json *props, const char *key, const char *type) {
    const char *t[1] = {type};
    prop_types(props, key, t, 1);
}

static void prop_nullable(Json *props, const char *key, const char *type) {
    const char *t[2] = {type, "null"};
    prop_types(props, key, t, 2);
}

static void prop_enum(Json *props, const char *key, const char *const *vals) {
    Json *s = j_obj();
    j_obj_set_str(s, "type", "string");
    Json *arr = j_arr();
    for (int i = 0; vals[i]; i++) j_arr_push(arr, j_str(vals[i]));
    j_obj_set(s, "enum", arr);
    j_obj_set(props, key, s);
}

static void prop_int(Json *props, const char *key, int nullable, long min, long max) {
    Json *s = j_obj();
    Json *types = j_arr();
    j_arr_push(types, j_str("integer"));
    if (nullable) j_arr_push(types, j_str("null"));
    j_obj_set(s, "type", types);
    if (min >= 0) j_obj_set_num(s, "minimum", (double)min);
    if (max >= 0) j_obj_set_num(s, "maximum", (double)max);
    j_obj_set(props, key, s);
}

static void prop_number(Json *props, const char *key, int nullable, double min) {
    Json *s = j_obj();
    Json *types = j_arr();
    j_arr_push(types, j_str("number"));
    if (nullable) j_arr_push(types, j_str("null"));
    j_obj_set(s, "type", types);
    if (min >= 0) j_obj_set_num(s, "minimum", min);
    j_obj_set(props, key, s);
}

Json *config_schema_build(void) {
    Json *props = j_obj();
    prop_type(props, "model", "string");
    prop_type(props, "api_base", "string");
    {
        const char *v[] = {"openai-responses", "anthropic", "openai-chat", NULL};
        prop_enum(props, "provider", v);
    }
    prop_type(props, "api_key_env", "string");
    {
        const char *v[] = {"auto", "chatgpt", "api_key", "google", "none", NULL};
        prop_enum(props, "auth", v);
    }
    prop_type(props, "stream", "boolean");
    prop_type(props, "prompt_cache_key", "boolean");
    prop_type(props, "reasoning_effort", "string");
    prop_nullable(props, "reasoning_summary", "string");
    prop_nullable(props, "service_tier", "string");
    prop_type(props, "progress_updates", "boolean");
    prop_nullable(props, "max_output_tokens", "integer");
    prop_type(props, "parallel_tool_calls", "boolean");
    prop_type(props, "keep_reasoning_items", "boolean");
    prop_nullable(props, "compaction", "object");
    prop_type(props, "workdir", "string");
    prop_int(props, "bash_timeout_s", 0, 1, 86400);
    prop_int(props, "cache_keepalive_s", 1, 0, -1);
    prop_int(props, "cache_keepalive_max", 1, 0, -1);
    prop_int(props, "tool_output_max_chars", 0, 1, -1);
    prop_int(props, "image_max_bytes", 0, 1, -1);
    prop_type(props, "status_line", "boolean");
    prop_int(props, "max_turns", 1, 0, -1);
    prop_number(props, "max_cost_usd", 1, 0);
    prop_nullable(props, "pricing_per_token", "object");
    prop_int(props, "context_window", 1, 0, -1);
    prop_nullable(props, "shell_environment_policy", "object");
    {
        const char *t[] = {"string", "boolean"};
        prop_types(props, "send_reasoning", t, 2);
    }
    prop_nullable(props, "request_extra", "object");
    prop_nullable(props, "accounts", "object");
    prop_number(props, "retry_budget_s", 1, 0);
    prop_int(props, "request_max_retries", 0, 0, 100);
    prop_int(props, "stream_max_retries", 0, 0, 100);
    prop_type(props, "unbounded_connection_retries", "boolean");
    prop_int(props, "stream_idle_timeout_ms", 0, 1, -1);
    prop_nullable(props, "model_catalog_url", "string");
    prop_type(props, "projects", "object");
    prop_type(props, "profiles", "object");
    prop_type(props, "active_profile", "string");
    prop_type(props, "connections", "object");
    prop_type(props, "mcp_servers", "object");
    prop_type(props, "hooks", "object");
    prop_nullable(props, "gateway", "object");
    prop_nullable(props, "model_defaults", "object");
    prop_nullable(props, "model_options", "object");
    {
        const char *v[] = {"dark", "light", "auto", "system", NULL};
        prop_enum(props, "theme", v);
    }
    {
        const char *v[] = {"titles", "full", "off", NULL};
        prop_enum(props, "show_thinking", v);
    }
    prop_type(props, "mouse", "boolean");
    prop_int(props, "tui_wheel_lines", 0, 1, 50);
    prop_type(props, "tui_expanded_outputs", "boolean");
    prop_type(props, "_doc", "object");
    prop_type(props, "project_instructions", "boolean");
    prop_type(props, "snapshots", "boolean");
    prop_nullable(props, "remote_env", "string");

    Json *schema = j_obj();
    j_obj_set_str(schema, "$schema", "https://json-schema.org/draft/2020-12/schema");
    j_obj_set_str(schema, "title", "ShellLoom configuration");
    j_obj_set_str(schema, "type", "object");
    j_obj_set(schema, "properties", props);
    j_obj_set_bool(schema, "additionalProperties", 1);
    return schema;
}

int config_validate_settings(const Json *obj, SchemaErrors *errors) {
    Json *schema = config_schema_build();
    int ok = schema_validate(schema, obj, errors);
    j_free(schema);
    return ok;
}
