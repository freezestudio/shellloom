#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "config.h"
#include "auth.h"
#include "tables.h"
#include "default_config_json.h"
#include "http.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static char *dup_or_null(const char *s) { return s ? xstrdup(s) : NULL; }

static void set_str(char **dst, const char *src) {
    free(*dst);
    *dst = dup_or_null(src);
}

void config_init_defaults(Config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    set_str(&cfg->model, "gpt-6-astra");
    set_str(&cfg->api_base, "https://api.openai.com/v1");
    set_str(&cfg->provider, SL_PROVIDER_RESPONSES);
    set_str(&cfg->api_key_env, "OPENAI_API_KEY");
    set_str(&cfg->auth, "auto");
    set_str(&cfg->reasoning_effort, "high");
    set_str(&cfg->workdir, "/app");
    set_str(&cfg->send_reasoning, "auto");
    cfg->stream = 1;
    cfg->prompt_cache_key = 1;
    cfg->parallel_tool_calls = 1;
    cfg->keep_reasoning_items = 1;
    cfg->progress_updates = 0;
    cfg->status_line = 1;
    cfg->unbounded_connection_retries = 1;
    cfg->max_output_tokens = 0;
    cfg->max_turns = 1000;
    cfg->tool_output_max_chars = 40000;
    cfg->image_max_bytes = 4000000;
    cfg->bash_timeout_s = 120;
    cfg->cache_keepalive_s = 240;
    cfg->stream_idle_timeout_ms = 300000;
    cfg->request_max_retries = 4;
    cfg->stream_max_retries = 5;
    cfg->context_window = 0;
    cfg->max_cost_usd = 0;
    cfg->has_max_cost = 0;
    cfg->retry_budget_s = 0;
    cfg->has_retry_budget = 0;
    cfg->raw = NULL;
}

void config_free(Config *cfg) {
    if (!cfg) return;
    free(cfg->model); free(cfg->api_base); free(cfg->provider); free(cfg->api_key_env);
    free(cfg->auth); free(cfg->reasoning_effort); free(cfg->reasoning_summary);
    free(cfg->service_tier); free(cfg->workdir); free(cfg->send_reasoning);
    free(cfg->remote_env);
    j_free(cfg->pricing_per_token); j_free(cfg->request_extra); j_free(cfg->accounts);
    j_free(cfg->compaction); j_free(cfg->shell_environment_policy); j_free(cfg->gateway);
    j_free(cfg->model_defaults); j_free(cfg->model_options);
    free(cfg->trace_dir);
    free(cfg->anthropic_wire);
    j_free(cfg->raw);
    memset(cfg, 0, sizeof(*cfg));
}

const char *provider_default_api_base(const char *provider) {
    if (!provider) return "https://api.openai.com/v1";
    if (strcmp(provider, SL_PROVIDER_ANTHROPIC) == 0) return "https://api.anthropic.com";
    if (strcmp(provider, SL_PROVIDER_CHAT) == 0) return "";
    return "https://api.openai.com/v1";
}

const char *provider_default_api_key_env(const char *provider) {
    if (provider && strcmp(provider, SL_PROVIDER_ANTHROPIC) == 0) return "ANTHROPIC_API_KEY";
    return "OPENAI_API_KEY";
}

const char *provider_default_model(const char *provider) {
    if (provider && strcmp(provider, SL_PROVIDER_ANTHROPIC) == 0) return "claude-opus-5-5";
    if (provider && strcmp(provider, SL_PROVIDER_CHAT) == 0) return NULL;
    return "gpt-6.1-sol";
}

const char *provider_image_part(const char *provider) {
    if (provider && strcmp(provider, SL_PROVIDER_ANTHROPIC) == 0) return "an image block";
    if (provider && strcmp(provider, SL_PROVIDER_CHAT) == 0) return "an image_url part";
    return "an input_image part";
}

const char *config_key_env(const Config *cfg) {
    if (cfg->api_key_env && *cfg->api_key_env) return cfg->api_key_env;
    const char *prov = cfg->provider ? cfg->provider : SL_PROVIDER_RESPONSES;
    const char *own = provider_default_api_base(prov);
    const char *base = (cfg->api_base && *cfg->api_base) ? cfg->api_base : own;
    if (!own || !*own) return NULL;
    size_t n = strlen(base);
    while (n > 0 && base[n - 1] == '/') n--;
    size_t m = strlen(own);
    while (m > 0 && own[m - 1] == '/') m--;
    if (n != m || strncmp(base, own, m) != 0) return NULL;
    return provider_default_api_key_env(prov);
}

Json *config_read_json(const char *path) {
    size_t len = 0;
    char *text = read_file(path, &len);
    if (!text) return NULL;
    Json *j = j_parse(text, len, NULL);
    free(text);
    return j;
}

int config_write_json(const char *path, const Json *obj) {
    char *text = j_stringify(obj, 1, NULL);
    StrBuf sb;
    sb_init(&sb);
    sb_add(&sb, text);
    sb_addch(&sb, '\n');
    free(text);
    int rc = write_file_atomic(path, sb.data, sb.len, 0644);
    sb_free(&sb);
    return rc;
}

static void apply_json(Config *cfg, const Json *data) {
    const char *s;
    if ((s = j_get_str(data, "model"))) set_str(&cfg->model, s);
    if ((s = j_get_str(data, "api_base"))) set_str(&cfg->api_base, s);
    if ((s = j_get_str(data, "provider"))) set_str(&cfg->provider, s);
    if ((s = j_get_str(data, "api_key_env"))) set_str(&cfg->api_key_env, s);
    if (j_get(data, "api_key_env") && j_is_null(j_get(data, "api_key_env"))) set_str(&cfg->api_key_env, NULL);
    if ((s = j_get_str(data, "auth"))) set_str(&cfg->auth, s);
    if ((s = j_get_str(data, "reasoning_effort"))) set_str(&cfg->reasoning_effort, s);
    if ((s = j_get_str(data, "reasoning_summary"))) set_str(&cfg->reasoning_summary, s);
    else if (j_get(data, "reasoning_summary") && j_is_null(j_get(data, "reasoning_summary"))) set_str(&cfg->reasoning_summary, NULL);
    if ((s = j_get_str(data, "service_tier"))) set_str(&cfg->service_tier, s);
    if ((s = j_get_str(data, "workdir"))) set_str(&cfg->workdir, s);
    if ((s = j_get_str(data, "send_reasoning"))) set_str(&cfg->send_reasoning, s);
    if ((s = j_get_str(data, "remote_env"))) set_str(&cfg->remote_env, s);
    else if (j_get(data, "remote_env") && j_is_null(j_get(data, "remote_env"))) set_str(&cfg->remote_env, NULL);
    if (j_get(data, "stream")) cfg->stream = j_get_bool(data, "stream", 1);
    if (j_get(data, "prompt_cache_key")) cfg->prompt_cache_key = j_get_bool(data, "prompt_cache_key", 1);
    if (j_get(data, "parallel_tool_calls")) cfg->parallel_tool_calls = j_get_bool(data, "parallel_tool_calls", 1);
    if (j_get(data, "keep_reasoning_items")) cfg->keep_reasoning_items = j_get_bool(data, "keep_reasoning_items", 1);
    if (j_get(data, "progress_updates")) cfg->progress_updates = j_get_bool(data, "progress_updates", 0);
    if (j_get(data, "status_line")) cfg->status_line = j_get_bool(data, "status_line", 1);
    if (j_get(data, "unbounded_connection_retries")) cfg->unbounded_connection_retries = j_get_bool(data, "unbounded_connection_retries", 1);

    Json *v;
    if ((v = j_get(data, "max_output_tokens")) && v->type == J_NUM) cfg->max_output_tokens = (long)v->u.num;
    if ((v = j_get(data, "max_turns"))) {
        if (v->type == J_NULL) cfg->max_turns = 0;
        else if (v->type == J_NUM) cfg->max_turns = (long)v->u.num;
    }
    if ((v = j_get(data, "tool_output_max_chars")) && v->type == J_NUM) cfg->tool_output_max_chars = (long)v->u.num;
    if ((v = j_get(data, "image_max_bytes")) && v->type == J_NUM) cfg->image_max_bytes = (long)v->u.num;
    if ((v = j_get(data, "bash_timeout_s")) && v->type == J_NUM) cfg->bash_timeout_s = (long)v->u.num;
    if ((v = j_get(data, "cache_keepalive_s")) && v->type == J_NUM) cfg->cache_keepalive_s = (long)v->u.num;
    if ((v = j_get(data, "cache_keepalive_max")) && v->type == J_NUM) cfg->cache_keepalive_max = (long)v->u.num;
    if ((v = j_get(data, "stream_idle_timeout_ms")) && v->type == J_NUM) cfg->stream_idle_timeout_ms = (long)v->u.num;
    if ((v = j_get(data, "request_max_retries")) && v->type == J_NUM) cfg->request_max_retries = (long)v->u.num;
    if ((v = j_get(data, "stream_max_retries")) && v->type == J_NUM) cfg->stream_max_retries = (long)v->u.num;
    if ((v = j_get(data, "context_window")) && v->type == J_NUM) cfg->context_window = (long)v->u.num;
    if ((v = j_get(data, "max_cost_usd")) && v->type == J_NUM) {
        cfg->max_cost_usd = v->u.num;
        cfg->has_max_cost = 1;
    }
    if ((v = j_get(data, "retry_budget_s")) && v->type == J_NUM) {
        cfg->retry_budget_s = v->u.num;
        cfg->has_retry_budget = 1;
    }

    j_free(cfg->pricing_per_token); cfg->pricing_per_token = j_dup(j_get(data, "pricing_per_token"));
    j_free(cfg->request_extra); cfg->request_extra = j_dup(j_get(data, "request_extra"));
    j_free(cfg->accounts); cfg->accounts = j_dup(j_get(data, "accounts"));
    j_free(cfg->compaction); cfg->compaction = j_dup(j_get(data, "compaction"));
    j_free(cfg->shell_environment_policy); cfg->shell_environment_policy = j_dup(j_get(data, "shell_environment_policy"));
    j_free(cfg->gateway); cfg->gateway = j_dup(j_get(data, "gateway"));
    j_free(cfg->model_defaults); cfg->model_defaults = j_dup(j_get(data, "model_defaults"));
    j_free(cfg->model_options); cfg->model_options = j_dup(j_get(data, "model_options"));
}

int config_load(Config *cfg, const char *session_dir, StrBuf *notes) {
    char *path = path_join(session_dir, "config.json");
    size_t len = 0;
    char *text = read_file(path, &len);
    if (!text) {
        /* 容器/独立会话目录没有 config.json 时写出一份默认配置。 */
        Json *def = j_parse(SL_DEFAULT_CONFIG_JSON, strlen(SL_DEFAULT_CONFIG_JSON), NULL);
        if (def) config_write_json(path, def);
        j_free(def);
        text = xstrdup(SL_DEFAULT_CONFIG_JSON);
        len = strlen(text);
    }
    Json *data = j_parse(text, len, NULL);
    free(text);
    if (!data || data->type != J_OBJ) {
        j_free(data);
        if (notes) sb_add(notes, "[harness] config.json is not valid JSON; the previous settings stay in effect.\n");
        free(path);
        return -1;
    }
    int explicit_api_key_env = j_get(data, "api_key_env") != NULL;
    /* 先恢复运行时默认值（不是完整默认配置：缺省 api_key_env 由地址决定）。 */
    config_free(cfg);
    config_init_defaults(cfg);
    apply_json(cfg, data);
    if (!explicit_api_key_env) set_str(&cfg->api_key_env, NULL);
    if (!cfg->api_base || !*cfg->api_base) {
        const char *prov = cfg->provider ? cfg->provider : SL_PROVIDER_RESPONSES;
        set_str(&cfg->api_base, provider_default_api_base(prov));
    }
    cfg->raw = data;
    free(path);
    return 0;
}

int config_save_session(const Config *cfg, const char *session_dir) {
    Json *raw = cfg->raw ? j_dup(cfg->raw) : j_obj();
    if (!raw || raw->type != J_OBJ) {
        j_free(raw);
        raw = j_obj();
    }
    j_obj_set_str(raw, "model", cfg->model ? cfg->model : "");
    j_obj_set_str(raw, "api_base", cfg->api_base ? cfg->api_base : "");
    j_obj_set_str(raw, "provider", cfg->provider ? cfg->provider : SL_PROVIDER_RESPONSES);
    if (cfg->api_key_env) j_obj_set_str(raw, "api_key_env", cfg->api_key_env);
    j_obj_set_str(raw, "auth", cfg->auth ? cfg->auth : "auto");
    j_obj_set_str(raw, "reasoning_effort", cfg->reasoning_effort ? cfg->reasoning_effort : "high");
    if (cfg->reasoning_summary) j_obj_set_str(raw, "reasoning_summary", cfg->reasoning_summary);
    else j_obj_set_null(raw, "reasoning_summary");
    if (cfg->service_tier) j_obj_set_str(raw, "service_tier", cfg->service_tier);
    else j_obj_set_null(raw, "service_tier");
    if (cfg->image_max_bytes > 0) j_obj_set_num(raw, "image_max_bytes", (double)cfg->image_max_bytes);
    if (cfg->request_extra) j_obj_set(raw, "request_extra", j_dup(cfg->request_extra));
    else j_obj_set_null(raw, "request_extra");
    if (cfg->gateway) j_obj_set(raw, "gateway", j_dup(cfg->gateway));
    else j_obj_set_null(raw, "gateway");
    if (cfg->accounts) j_obj_set(raw, "accounts", j_dup(cfg->accounts));
    else j_obj_set_null(raw, "accounts");
    if (cfg->model_options) j_obj_set(raw, "model_options", j_dup(cfg->model_options));
    else j_obj_set_null(raw, "model_options");
    if (cfg->model_defaults) j_obj_set(raw, "model_defaults", j_dup(cfg->model_defaults));
    else j_obj_set_null(raw, "model_defaults");
    if (cfg->pricing_per_token) j_obj_set(raw, "pricing_per_token", j_dup(cfg->pricing_per_token));
    else j_obj_set_null(raw, "pricing_per_token");
    if (cfg->compaction) j_obj_set(raw, "compaction", j_dup(cfg->compaction));
    else j_obj_set_null(raw, "compaction");
    if (cfg->shell_environment_policy) j_obj_set(raw, "shell_environment_policy", j_dup(cfg->shell_environment_policy));
    else j_obj_set_null(raw, "shell_environment_policy");
    j_obj_set_str(raw, "workdir", cfg->workdir ? cfg->workdir : "/app");
    j_obj_set_str(raw, "send_reasoning", cfg->send_reasoning ? cfg->send_reasoning : "auto");
    if (cfg->remote_env && *cfg->remote_env) j_obj_set_str(raw, "remote_env", cfg->remote_env);
    else j_obj_del(raw, "remote_env");
    j_obj_set_bool(raw, "stream", cfg->stream);
    j_obj_set_bool(raw, "prompt_cache_key", cfg->prompt_cache_key);
    j_obj_set_bool(raw, "parallel_tool_calls", cfg->parallel_tool_calls);
    j_obj_set_bool(raw, "keep_reasoning_items", cfg->keep_reasoning_items);
    j_obj_set_bool(raw, "progress_updates", cfg->progress_updates);
    j_obj_set_bool(raw, "status_line", cfg->status_line);
    j_obj_set_bool(raw, "unbounded_connection_retries", cfg->unbounded_connection_retries);
    j_obj_set_num(raw, "tool_output_max_chars", (double)cfg->tool_output_max_chars);
    j_obj_set_num(raw, "bash_timeout_s", (double)cfg->bash_timeout_s);
    if (cfg->max_output_tokens) j_obj_set_num(raw, "max_output_tokens", (double)cfg->max_output_tokens);
    else j_obj_set_null(raw, "max_output_tokens");
    if (cfg->context_window) j_obj_set_num(raw, "context_window", (double)cfg->context_window);
    else j_obj_set_null(raw, "context_window");
    if (cfg->max_turns) j_obj_set_num(raw, "max_turns", (double)cfg->max_turns);
    else j_obj_set_null(raw, "max_turns");
    char *path = path_join(session_dir, "config.json");
    int rc = config_write_json(path, raw);
    free(path);
    j_free(raw);
    return rc;
}

/* ------------------------------------------------------------------ 价格 */

/* 去掉 gateway/provider 前缀与 @account/version 后缀：gw-gpt-6-astra -> gpt-6-astra */
static char *model_slug_lower(const char *model) {
    const char *s = model ? model : "";
    const char *at = strchr(s, '@');
    size_t n = at ? (size_t)(at - s) : strlen(s);
    char *tmp = xstrndup(s, n);
    char *slash = strrchr(tmp, '/');
    char *start = slash ? slash + 1 : tmp;
    char *colon = strchr(start, ':');
    if (colon) *colon = '\0';
    char *low = str_lower_dup(start);
    free(tmp);
    return low;
}

static const PriceEntry *price_by_exact(const char *name) {
    for (size_t i = 0; i < sizeof(SL_PRICES) / sizeof(SL_PRICES[0]); i++) {
        if (strcmp(SL_PRICES[i].name, name) == 0) return &SL_PRICES[i];
    }
    return NULL;
}

/* 官方别名：DeepSeek 的 deepseek-flash 由 deepseek-v4.1-flash 提供服务；
 * OpenRouter 等网关使用带点的版本名 claude-opus-5.5，而价格表使用连字符。 */
static const char *model_price_alias(const char *name) {
    if (strcmp(name, "deepseek-flash") == 0) return "deepseek-v4.1-flash";
    if (strcmp(name, "claude-opus-5.5") == 0) return "claude-opus-5-5";
    return NULL;
}

static const char *base_model_name(const char *model, char *buf, size_t buflen) {
    char *low = model_slug_lower(model);
    const char *alias = model_price_alias(low);
    if (alias) {
        snprintf(buf, buflen, "%s", alias);
        free(low);
        return buf;
    }
    if (price_by_exact(low)) {
        snprintf(buf, buflen, "%s", low);
        free(low);
        return buf;
    }
    static const char *families[] = {"claude-", "gemini-", "deepseek-", "kimi-", "qwen", "glm-", "minimax-", "grok-", NULL};
    for (int i = 0; families[i]; i++) {
        const char *hit = strstr(low, families[i]);
        if (hit) {
            alias = model_price_alias(hit);
            snprintf(buf, buflen, "%s", alias ? alias : hit);
            free(low);
            return buf;
        }
    }
    const PriceEntry *best = NULL;
    size_t best_len = 0;
    for (size_t i = 0; i < sizeof(SL_PRICES) / sizeof(SL_PRICES[0]); i++) {
        size_t kl = strlen(SL_PRICES[i].name);
        size_t ll = strlen(low);
        if (ll > kl + 1 && low[ll - kl - 1] == '-' && strcmp(low + ll - kl, SL_PRICES[i].name) == 0 && kl > best_len) {
            best = &SL_PRICES[i];
            best_len = kl;
        }
    }
    if (best) snprintf(buf, buflen, "%s", best->name);
    else snprintf(buf, buflen, "%s", low);
    free(low);
    return buf;
}

static Json *g_catalog_doc = NULL;
static int g_catalog_loaded = 0;

static Json *catalog_models(void) {
    if (g_catalog_loaded) return g_catalog_doc ? j_get(g_catalog_doc, "models") : NULL;
    g_catalog_loaded = 1;
    char *home = sl_home();
    char *path = path_join(home, "models.json");
    free(home);
    g_catalog_doc = config_read_json(path);
    free(path);
    if (g_catalog_doc && g_catalog_doc->type != J_OBJ) {
        j_free(g_catalog_doc);
        g_catalog_doc = NULL;
    }
    return g_catalog_doc ? j_get(g_catalog_doc, "models") : NULL;
}

static Json *catalog_entry(const char *model) {
    Json *models = catalog_models();
    if (!models || models->type != J_OBJ || !model || !*model) return NULL;
    Json *e = j_get(models, model);
    if (e && e->type == J_OBJ) return e;
    char base[256];
    base_model_name(model, base, sizeof(base));
    e = j_get(models, base);
    if (e && e->type == J_OBJ) return e;
    char *low = str_lower_dup(base);
    e = j_get(models, low);
    free(low);
    return (e && e->type == J_OBJ) ? e : NULL;
}

const PriceEntry *pricing_lookup(const char *model) {
    char base[256];
    base_model_name(model ? model : "", base, sizeof(base));
    const PriceEntry *p = price_by_exact(base);
    if (p) return p;
    Json *e = catalog_entry(model ? model : "");
    if (!e) return NULL;
    static PriceEntry dyn;
    static char *dyn_name = NULL;
    double input = j_get_num(e, "input", 0);
    double output = j_get_num(e, "output", 0);
    if (input <= 0 && output <= 0) return NULL;
    free(dyn_name);
    dyn_name = xstrdup(base);
    memset(&dyn, 0, sizeof(dyn));
    dyn.name = dyn_name;
    dyn.input = input;
    dyn.cached_input = j_get_num(e, "cached_input", input);
    dyn.cache_write = j_get_num(e, "cache_write", input);
    dyn.output = output;
    return &dyn;
}

static long long context_exact(const char *name) {
    if (!name) return 0;
    for (size_t i = 0; i < sizeof(SL_CONTEXT_WINDOWS) / sizeof(SL_CONTEXT_WINDOWS[0]); i++) {
        if (strcmp(SL_CONTEXT_WINDOWS[i].name, name) == 0) return SL_CONTEXT_WINDOWS[i].window;
    }
    return 0;
}

long long context_window_for_model(const char *model) {
    if (!model) return 0;
    long long w = context_exact(model);
    if (w) return w;
    char base[256];
    base_model_name(model, base, sizeof(base));
    w = context_exact(base);
    if (w) return w;
    char *low = str_lower_dup(base);
    w = context_exact(low);
    free(low);
    if (w) return w;
    Json *e = catalog_entry(model);
    if (e) return (long long)j_get_num(e, "context_window", 0);
    return 0;
}

static const char *const EFFORT_ORDER[] = {"none", "low", "medium", "high", "xhigh", "max", NULL};

static int effort_level_index(const char *s) {
    if (!s) return -1;
    for (int i = 0; EFFORT_ORDER[i]; i++) if (strcmp(EFFORT_ORDER[i], s) == 0) return i;
    return -1;
}

static char *url_hostname_lower(const char *url) {
    if (!url || !*url) return NULL;
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *e = p;
    while (*e && *e != '/' && *e != ':' && *e != '?' && *e != '#') e++;
    if (e == p) return NULL;
    char *host = xstrndup(p, (size_t)(e - p));
    for (char *q = host; *q; q++) *q = (char)tolower((unsigned char)*q);
    return host;
}

static int host_matches_suffix(const char *host, const char *suffix) {
    size_t hl = strlen(host), sl = strlen(suffix);
    if (hl < sl || strcmp(host + hl - sl, suffix) != 0) return 0;
    return hl == sl || host[hl - sl - 1] == '.';
}

static int efforts_has_token(const char *csv, const char *tok) {
    if (!csv || !tok) return 0;
    const char *p = csv;
    size_t tl = strlen(tok);
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if ((size_t)(p - start) == tl && strncmp(start, tok, tl) == 0) return 1;
    }
    return 0;
}

/* 从模型的 reasoning_options 推导可用的 effort 级别；NULL=无信息，""=不可调节。 */
static char *effort_levels_from_options(const Json *opts) {
    if (!opts || opts->type != J_ARR) return NULL;
    if (j_len(opts) == 0) return xstrdup("");
    int known = 0, toggle = 0;
    int present[6] = {0};
    for (size_t i = 0; i < j_len(opts); i++) {
        Json *o = j_arr_get(opts, i);
        if (!o || o->type != J_OBJ) continue;
        const char *t = j_get_str(o, "type");
        if (t && strcmp(t, "effort") == 0) {
            Json *vals = j_get(o, "values");
            if (vals && vals->type == J_ARR) {
                known = 1;
                for (size_t k = 0; k < j_len(vals); k++) {
                    Json *v = j_arr_get(vals, k);
                    if (!v || v->type != J_STR) continue;
                    int idx = effort_level_index(v->u.str);
                    if (idx >= 0) present[idx] = 1;
                }
            }
        } else if (t && strcmp(t, "toggle") == 0) {
            known = 1;
            toggle = 1;
        }
    }
    if (!known) return NULL;
    if (toggle) {
        present[0] = 1;
        int any_other = 0;
        for (int i = 1; i < 6; i++) if (present[i]) any_other = 1;
        if (!any_other) present[3] = 1; /* 只有开关：none + 默认 high */
    }
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; EFFORT_ORDER[i]; i++) {
        if (!present[i]) continue;
        if (sb.len) sb_addch(&sb, ' ');
        sb_add(&sb, EFFORT_ORDER[i]);
    }
    return sb_detach(&sb);
}

static void efforts_merge(Json *efforts, const char *service, const char *model, const char *levels) {
    if (!efforts || !service || !*service || !model || !*model || !levels) return;
    Json *svc = j_get(efforts, service);
    if (!svc || svc->type != J_OBJ) {
        svc = j_obj();
        j_obj_set(efforts, service, svc);
    }
    Json *old = j_get(svc, model);
    if (old && old->type == J_STR) {
        StrBuf sb;
        sb_init(&sb);
        for (int i = 0; EFFORT_ORDER[i]; i++) {
            if (efforts_has_token(old->u.str, EFFORT_ORDER[i]) && efforts_has_token(levels, EFFORT_ORDER[i])) {
                if (sb.len) sb_addch(&sb, ' ');
                sb_add(&sb, EFFORT_ORDER[i]);
            }
        }
        char *merged = sb_detach(&sb);
        j_obj_set_str(svc, model, merged);
        free(merged);
    } else {
        j_obj_set_str(svc, model, levels);
    }
}

static Json *catalog_efforts(void) {
    catalog_models();
    if (!g_catalog_doc || g_catalog_doc->type != J_OBJ) return NULL;
    Json *e = j_get(g_catalog_doc, "efforts");
    return (e && e->type == J_OBJ) ? e : NULL;
}

static const char *const EFFORT_HOST_MAP[][2] = {
    {"api.openai.com", "openai"},
    {"chatgpt.com", "openai"},
    {"api.anthropic.com", "anthropic"},
    {"generativelanguage.googleapis.com", "google"},
    {"api.x.ai", "xai"},
    {"api.groq.com", "groq"},
    {"api.mistral.ai", "mistral"},
    {"amazonaws.com", "amazon-bedrock"},
    {"openai.azure.com", "azure"},
    {"services.ai.azure.com", "azure-cognitive-services"},
    {"aiplatform.googleapis.com", "google-vertex"},
    {NULL, NULL}
};

static char *efforts_lookup_for(const char *api_base, const char *model) {
    if (!api_base || !*api_base || !model || !*model) return NULL;
    Json *table = catalog_efforts();
    if (!table) return NULL;
    char *host = url_hostname_lower(api_base);
    if (!host) return NULL;
    const char *services[10];
    int ns = 0;
    for (int i = 0; EFFORT_HOST_MAP[i][0]; i++) {
        if (!host_matches_suffix(host, EFFORT_HOST_MAP[i][0])) continue;
        const char *name = EFFORT_HOST_MAP[i][1];
        int dup = 0;
        for (int k = 0; k < ns; k++) if (strcmp(services[k], name) == 0) dup = 1;
        if (!dup && ns < 9) services[ns++] = name;
    }
    int host_dup = 0;
    for (int k = 0; k < ns; k++) if (strcmp(services[k], host) == 0) host_dup = 1;
    if (!host_dup && ns < 9) services[ns++] = host;

    const char *at = strchr(model, '@');
    char *plain = at ? xstrndup(model, (size_t)(at - model)) : xstrdup(model);
    const char *slash = strrchr(plain, '/');
    char *at_default = xasprintf("%s@default", plain);
    const char *variants[4] = {model, plain, slash ? slash + 1 : plain, at_default};
    char *found = NULL;
    for (int s = 0; s < ns && !found; s++) {
        Json *svc = j_get(table, services[s]);
        if (!svc || svc->type != J_OBJ) continue;
        for (int v = 0; v < 4; v++) {
            Json *val = j_get(svc, variants[v]);
            if (val && val->type == J_STR) {
                found = xstrdup(val->u.str ? val->u.str : "");
                break;
            }
        }
    }
    free(plain);
    free(at_default);
    free(host);
    return found;
}

char *config_model_efforts(const Config *cfg, const char *model) {
    const char *m = (model && *model) ? model : (cfg ? cfg->model : NULL);
    return efforts_lookup_for(cfg ? cfg->api_base : NULL, m);
}

static char *fit_effort_value(const char *effort, const char *levels) {
    const char *wanted = effort && *effort ? effort : "high";
    if (!levels || !*levels) return xstrdup(wanted);
    if (efforts_has_token(levels, wanted)) return xstrdup(wanted);
    int at = effort_level_index(wanted);
    if (at < 0) at = effort_level_index("high");
    int best = -1, best_dist = 1000;
    for (int i = 0; EFFORT_ORDER[i]; i++) {
        const char *lvl = EFFORT_ORDER[i];
        if (strcmp(lvl, "none") == 0) continue;
        if (!efforts_has_token(levels, lvl)) continue;
        int dist = abs(i - at);
        if (dist < best_dist || (dist == best_dist && i > best)) {
            best = i;
            best_dist = dist;
        }
    }
    if (best >= 0) return xstrdup(EFFORT_ORDER[best]);
    if (efforts_has_token(levels, "none")) return xstrdup("none");
    return xstrdup(wanted);
}

static char *fit_effort_for_api(const char *api_base, const char *model, const char *effort) {
    char *levels = efforts_lookup_for(api_base, model);
    if (!levels) return xstrdup(effort && *effort ? effort : "high");
    char *fitted = fit_effort_value(effort, levels);
    free(levels);
    return fitted;
}

int config_supports_persistent(const Config *cfg, const char *model) {
    if (!cfg) return 0;
    const char *prov = cfg->provider ? cfg->provider : SL_PROVIDER_RESPONSES;
    if (strcmp(prov, SL_PROVIDER_RESPONSES) != 0) return 0;
    const char *m = (model && *model) ? model : (cfg->model ? cfg->model : "");
    const char *slash = strrchr(m, '/');
    if (slash) m = slash + 1;
    if (strcmp(m, "gpt-6.3-astra") != 0) return 0;
    if (cfg->gateway && cfg->gateway->type == J_OBJ) return 0;
    const char *auth = (cfg->auth && *cfg->auth) ? cfg->auth : "auto";
    if (strcmp(auth, "auto") != 0 && strcmp(auth, "api_key") != 0) return 0;
    if (strcmp(auth, "auto") == 0 && auth_has_chatgpt()) {
        const char *own = provider_default_api_base(SL_PROVIDER_RESPONSES);
        const char *base = (cfg->api_base && *cfg->api_base) ? cfg->api_base : own;
        size_t bl = strlen(base), ol = strlen(own);
        while (bl > 0 && base[bl - 1] == '/') bl--;
        while (ol > 0 && own[ol - 1] == '/') ol--;
        if (bl == ol && strncmp(base, own, ol) == 0) return 0;
    }
    return 1;
}

char *config_fit_effort(const Config *cfg, const char *model, const char *effort) {
    const char *m = (model && *model) ? model : (cfg ? cfg->model : NULL);
    if (effort && strcmp(effort, "persistent") == 0)
        return xstrdup(config_supports_persistent(cfg, m) ? "persistent" : "high");
    return fit_effort_for_api(cfg ? cfg->api_base : NULL, m, effort);
}

static void cfg_opt_str(char **dst, const Json *v) {
    if (!v) return;
    if (v->type == J_STR) {
        free(*dst);
        *dst = xstrdup(v->u.str);
    } else if (v->type == J_NULL) {
        free(*dst);
        *dst = NULL;
    }
}

void config_apply_model_switch(Config *cfg, const char *model) {
    if (!cfg || !model || !*model) return;
    Json *md = cfg->model_defaults;
    if (md && md->type == J_OBJ) {
        Json *v;
        if ((v = j_get(md, "reasoning_effort"))) cfg_opt_str(&cfg->reasoning_effort, v);
        if ((v = j_get(md, "context_window"))) cfg->context_window = v->type == J_NUM ? (long)v->u.num : 0;
        if ((v = j_get(md, "max_output_tokens"))) cfg->max_output_tokens = v->type == J_NUM ? (long)v->u.num : 0;
        if ((v = j_get(md, "image_max_bytes")) && v->type == J_NUM) cfg->image_max_bytes = (long)v->u.num;
        if ((v = j_get(md, "request_extra"))) {
            j_free(cfg->request_extra);
            cfg->request_extra = v->type == J_NULL ? NULL : j_dup(v);
        }
        if ((v = j_get(md, "service_tier"))) cfg_opt_str(&cfg->service_tier, v);
    }
    Json *opts = cfg->model_options;
    Json *ov = (opts && opts->type == J_OBJ) ? j_get(opts, model) : NULL;
    if (ov && ov->type == J_OBJ) {
        Json *v;
        if ((v = j_get(ov, "reasoning_effort"))) cfg_opt_str(&cfg->reasoning_effort, v);
        if ((v = j_get(ov, "context_window"))) cfg->context_window = v->type == J_NUM ? (long)v->u.num : 0;
        if ((v = j_get(ov, "max_output_tokens"))) cfg->max_output_tokens = v->type == J_NUM ? (long)v->u.num : 0;
        if ((v = j_get(ov, "image_max_bytes")) && v->type == J_NUM) cfg->image_max_bytes = (long)v->u.num;
        if ((v = j_get(ov, "request_extra"))) {
            j_free(cfg->request_extra);
            cfg->request_extra = v->type == J_NULL ? NULL : j_dup(v);
        }
        if ((v = j_get(ov, "service_tier"))) cfg_opt_str(&cfg->service_tier, v);
    }
    if (cfg->context_window <= 0) {
        long long w = context_window_for_model(model);
        if (w > 0) cfg->context_window = (long)w;
    }
    if (!cfg->reasoning_effort) {
        free(cfg->reasoning_effort);
        cfg->reasoning_effort = xstrdup("high");
    }
    char *fitted = config_fit_effort(cfg, model, cfg->reasoning_effort);
    if (fitted) {
        free(cfg->reasoning_effort);
        cfg->reasoning_effort = fitted;
    }
}

int config_models_sync(const char *url, int *count_out, char **err_out) {
    if (count_out) *count_out = 0;
    if (err_out) *err_out = NULL;
    const char *u = (url && *url) ? url : "https://models.dev/api.json";
    const char *headers[] = {"Accept: application/json", NULL};
    HttpResult hr;
    int rc = http_get(u, headers, "curl/8.0", 90, &hr);
    if (rc != 0) {
        if (err_out) *err_out = xasprintf("could not fetch %s: %s", u, hr.error[0] ? hr.error : "network error");
        http_result_free(&hr);
        return -1;
    }
    if (hr.status < 200 || hr.status >= 300) {
        if (err_out) *err_out = xasprintf("%s answered HTTP %d", u, hr.status);
        http_result_free(&hr);
        return -1;
    }
    Json *root = j_parse(hr.body ? hr.body : "", hr.body_len, NULL);
    http_result_free(&hr);
    if (!root || root->type != J_OBJ) {
        j_free(root);
        if (err_out) *err_out = xstrdup("model catalog is not a JSON object");
        return -1;
    }
    Json *models = j_obj();
    Json *efforts = j_obj();
    int count = 0;
    for (size_t i = 0; i < root->u.obj.len; i++) {
        const char *prov = root->u.obj.mem[i].key;
        Json *pv = root->u.obj.mem[i].val;
        if (!pv || pv->type != J_OBJ) continue;
        Json *pm = j_get(pv, "models");
        if (!pm || pm->type != J_OBJ) continue;
        char *service = url_hostname_lower(j_get_str(pv, "api"));
        if (!service || !*service) {
            free(service);
            service = xstrdup(prov ? prov : "");
        }
        for (size_t k = 0; k < pm->u.obj.len; k++) {
            const char *id = pm->u.obj.mem[k].key;
            Json *mv = pm->u.obj.mem[k].val;
            if (!id || !*id || !mv || mv->type != J_OBJ) continue;
            Json *entry = j_obj();
            Json *cost = j_get(mv, "cost");
            if (cost && cost->type == J_OBJ) {
                double in = j_get_num(cost, "input", 0);
                double out = j_get_num(cost, "output", 0);
                double cr = j_get_num(cost, "cache_read", 0);
                double cw = j_get_num(cost, "cache_write", 0);
                if (in > 0) j_obj_set_num(entry, "input", in / 1e6);
                if (out > 0) j_obj_set_num(entry, "output", out / 1e6);
                if (cr > 0) j_obj_set_num(entry, "cached_input", cr / 1e6);
                if (cw > 0) j_obj_set_num(entry, "cache_write", cw / 1e6);
            }
            Json *limit = j_get(mv, "limit");
            if (limit && limit->type == J_OBJ) {
                double ctx = j_get_num(limit, "context", 0);
                if (ctx > 0) j_obj_set_num(entry, "context_window", ctx);
                double outlim = j_get_num(limit, "output", 0);
                if (outlim > 0) j_obj_set_num(entry, "max_output_tokens", outlim);
            }
            char *levels = effort_levels_from_options(j_get(mv, "reasoning_options"));
            if (levels) {
                efforts_merge(efforts, service, id, levels);
                free(levels);
            }
            if (j_len(entry) == 0) { j_free(entry); continue; }
            Json *old = j_get(models, id);
            if (old && old->type == J_OBJ) {
                /* 合并重复条目：已存在的字段优先，缺失字段从后续 provider 补齐。 */
                for (size_t x = 0; x < entry->u.obj.len; x++) {
                    if (!j_get(old, entry->u.obj.mem[x].key))
                        j_obj_set(old, entry->u.obj.mem[x].key, j_dup(entry->u.obj.mem[x].val));
                }
                j_free(entry);
            } else {
                j_obj_set(models, id, entry);
                count++;
            }
        }
        free(service);
    }
    j_free(root);
    double now = now_ts();
    Json *cache = j_obj();
    j_obj_set_num(cache, "fetched", now);
    j_obj_set_num(cache, "catalog_synced", now);
    j_obj_set_str(cache, "source", u);
    j_obj_set(cache, "models", models);
    char *home = sl_home();
    char *path = path_join(home, "models.json");
    if (j_len(efforts) == 0) {
        Json *oldcache = config_read_json(path);
        Json *oldeff = oldcache ? j_get(oldcache, "efforts") : NULL;
        if (oldeff && oldeff->type == J_OBJ && j_len(oldeff) > 0) {
            j_free(efforts);
            efforts = j_dup(oldeff);
        }
        j_free(oldcache);
    }
    j_obj_set(cache, "efforts", efforts);
    int wrc = config_write_json(path, cache);
    free(path);
    free(home);
    j_free(cache);
    if (g_catalog_doc) { j_free(g_catalog_doc); g_catalog_doc = NULL; }
    g_catalog_loaded = 0;
    if (wrc != 0) {
        if (err_out) *err_out = xstrdup("could not write models.json");
        return -1;
    }
    if (count_out) *count_out = count;
    return 0;
}

static char *catalog_url_from_settings(const Json *settings, int *disabled) {
    if (disabled) *disabled = 0;
    Json *v = settings && settings->type == J_OBJ ? j_get(settings, "model_catalog_url") : NULL;
    if (v) {
        if (v->type == J_NULL) { if (disabled) *disabled = 1; return NULL; }
        if (v->type == J_BOOL && !v->u.b) { if (disabled) *disabled = 1; return NULL; }
        if (v->type == J_STR && v->u.str && *v->u.str) return xstrdup(v->u.str);
        if (v->type == J_STR && (!v->u.str || !*v->u.str)) { if (disabled) *disabled = 1; return NULL; }
    }
    return xstrdup("https://models.dev/api.json");
}

int config_catalog_due(void) {
    Json *settings = settings_read();
    int disabled = 0;
    char *url = catalog_url_from_settings(settings, &disabled);
    j_free(settings);
    free(url);
    if (disabled) return 0;
    char *home = sl_home();
    char *path = path_join(home, "models.json");
    Json *cache = config_read_json(path);
    free(path);
    free(home);
    double now = now_ts();
    double synced = cache ? j_get_num(cache, "catalog_synced", 0) : 0;
    double tried = cache ? j_get_num(cache, "catalog_tried", 0) : 0;
    j_free(cache);
    return (now - synced > 24.0 * 3600.0) && (now - tried > 3600.0);
}

static void catalog_mark_tried(void) {
    char *home = sl_home();
    char *path = path_join(home, "models.json");
    Json *cache = config_read_json(path);
    if (!cache || cache->type != J_OBJ) {
        j_free(cache);
        cache = j_obj();
    }
    j_obj_set_num(cache, "catalog_tried", now_ts());
    config_write_json(path, cache);
    j_free(cache);
    free(path);
    free(home);
}

void config_catalog_sync_later(void) {
    const char *off = getenv("SHELLLOOM_NO_CATALOG_SYNC");
    if (off && *off) return;
    if (!config_catalog_due()) return;
    /* 双 fork 让同步在后台独立运行，父进程无需等待网络。 */
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        pid_t pid2 = fork();
        if (pid2 != 0) _exit(0);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        Json *settings = settings_read();
        int disabled = 0;
        char *target = catalog_url_from_settings(settings, &disabled);
        j_free(settings);
        if (!disabled && target) {
            int count = 0;
            char *err = NULL;
            int rc = config_models_sync(target, &count, &err);
            free(err);
            if (rc != 0) catalog_mark_tried();
        }
        free(target);
        _exit(0);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

/* ------------------------------------------------------------------ 全局设置 */

static char *settings_path(void) {
    char *home = sl_home();
    char *p = path_join(home, "config.json");
    free(home);
    return p;
}

Json *settings_read(void) {
    char *path = settings_path();
    Json *j = config_read_json(path);
    free(path);
    if (!j || j->type != J_OBJ) {
        j_free(j);
        return j_obj();
    }
    return j;
}

int settings_write(const Json *settings) {
    char *path = settings_path();
    int rc = config_write_json(path, settings);
    free(path);
    return rc;
}

/* ------------------------------------------------------------------ 命名连接 profiles */

static const char *PROFILE_CONNECTION_KEYS[] = {
    "provider", "model", "api_base", "api_key_env", "auth", "reasoning_effort",
    "reasoning_summary", "service_tier", "gateway", "accounts", "request_extra",
    "pricing_per_token", "model_options", "context_window", "max_output_tokens",
    "image_max_bytes", "send_reasoning", "prompt_cache_key", "parallel_tool_calls",
    "keep_reasoning_items", "compaction", "shell_environment_policy", "max_cost_usd",
    "retry_budget_s", "request_max_retries", "stream_max_retries",
    "unbounded_connection_retries", "stream_idle_timeout_ms", "cache_keepalive_s",
    "cache_keepalive_max", NULL
};

static int profile_name_valid(const char *name) {
    if (!name || !*name || strlen(name) > 64) return 0;
    for (const char *p = name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) return 0;
    }
    return 1;
}

typedef struct {
    const char *name;
    const char *pattern;
    const char *what;
    const char *env1;
    const char *env2;
    const char *env3;
} PlaceSpec;

static const PlaceSpec PLACE_SPECS[] = {
    {"region", "^[a-z]{2}(-[a-z]+)+-[0-9]{1,2}$", "a region name like us-east-1",
     "AWS_REGION", "AWS_DEFAULT_REGION", NULL},
    {"resource", "^[a-z0-9]([a-z0-9-]{0,62}[a-z0-9])?$", "a resource name like my-resource",
     NULL, NULL, NULL},
    {"project", "^[a-z][a-z0-9-]{4,28}[a-z0-9]$", "a Google Cloud project ID like my-project",
     "GOOGLE_CLOUD_PROJECT", "CLOUDSDK_CORE_PROJECT", "GCLOUD_PROJECT"},
    {NULL, NULL, NULL, NULL, NULL, NULL}
};

static const PlaceSpec *place_spec(const char *name) {
    for (int i = 0; PLACE_SPECS[i].name; i++)
        if (strcmp(PLACE_SPECS[i].name, name) == 0) return &PLACE_SPECS[i];
    return NULL;
}

static int place_value_ok(const PlaceSpec *spec, const char *value) {
    if (!value || !*value) return 0;
    regex_t re;
    if (regcomp(&re, spec->pattern, REG_EXTENDED | REG_NOSUB) != 0) return 0;
    int ok = regexec(&re, value, 0, NULL, 0) == 0;
    regfree(&re);
    return ok;
}

static char *place_lookup(const PlaceSpec *spec, const Json *places) {
    char *v = NULL;
    if (places && places->type == J_OBJ) {
        const char *s = j_get_str(places, spec->name);
        if (s && *s) v = trim_dup(s);
    }
    if (!v || !*v) {
        free(v);
        v = NULL;
        const char *envs[] = {spec->env1, spec->env2, spec->env3, NULL};
        for (int i = 0; envs[i]; i++) {
            const char *e = getenv(envs[i]);
            if (!e || !*e) continue;
            char *t = trim_dup(e);
            if (place_value_ok(spec, t)) { v = t; break; }
            free(t);
        }
    }
    return v;
}

int config_resolve_api_base(const char *api_base, const Json *places, char **out, char **err_out) {
    if (out) *out = NULL;
    if (err_out) *err_out = NULL;
    if (!api_base) return -1;
    if (!strchr(api_base, '{')) {
        if (out) *out = xstrdup(api_base);
        return 0;
    }
    StrBuf sb;
    sb_init(&sb);
    const char *p = api_base;
    while (*p) {
        const char *open = strchr(p, '{');
        if (!open) {
            sb_add(&sb, p);
            break;
        }
        sb_addn(&sb, p, (size_t)(open - p));
        const char *close = strchr(open + 1, '}');
        if (!close) {
            if (err_out) *err_out = xasprintf("Invalid placeholder in api_base: %.200s", api_base);
            sb_free(&sb);
            return -1;
        }
        char *name = xstrndup(open + 1, (size_t)(close - open - 1));
        const PlaceSpec *spec = place_spec(name);
        if (!spec) {
            if (err_out) *err_out = xasprintf("Unknown placeholder {%s} in api_base.", name);
            free(name);
            sb_free(&sb);
            return -1;
        }
        char *value = place_lookup(spec, places);
        if (!value || !*value) {
            if (err_out) *err_out = xasprintf("Enter %s.", spec->what);
            free(value); free(name);
            sb_free(&sb);
            return -1;
        }
        if (!place_value_ok(spec, value)) {
            if (err_out) *err_out = xasprintf("\"%s\" is not %s.", value, spec->what);
            free(value); free(name);
            sb_free(&sb);
            return -1;
        }
        sb_add(&sb, value);
        free(value);
        free(name);
        p = close + 1;
    }
    if (out) *out = sb_detach(&sb);
    else sb_free(&sb);
    return 0;
}

static Json *profile_find(const Json *settings, const char *name) {
    if (!settings || settings->type != J_OBJ || !name || !*name) return NULL;
    Json *profiles = j_get(settings, "profiles");
    if (!profiles || profiles->type != J_OBJ) return NULL;
    Json *p = j_get(profiles, name);
    return p && p->type == J_OBJ ? p : NULL;
}

static char *profile_not_found_msg(const char *name) {
    return xasprintf("Profile \"%s\" was not found in ~/.shellloom/config.json profiles.", name ? name : "");
}

int config_profile_merge_settings(Json *settings, const char *name, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!settings || settings->type != J_OBJ || !profile_name_valid(name)) {
        if (err_out) *err_out = xasprintf("Invalid profile name \"%s\".", name ? name : "");
        return -1;
    }
    Json *prof = profile_find(settings, name);
    if (!prof) {
        if (err_out) *err_out = profile_not_found_msg(name);
        return -1;
    }
    char *resolved_base = NULL;
    const char *raw_base = j_get_str(prof, "api_base");
    if (raw_base && strchr(raw_base, '{')) {
        char *rerr = NULL;
        if (config_resolve_api_base(raw_base, prof, &resolved_base, &rerr) != 0) {
            if (err_out) *err_out = rerr;
            else free(rerr);
            return -1;
        }
    }
    for (int i = 0; PROFILE_CONNECTION_KEYS[i]; i++) j_obj_del(settings, PROFILE_CONNECTION_KEYS[i]);
    for (size_t i = 0; i < prof->u.obj.len; i++) {
        const char *k = prof->u.obj.mem[i].key;
        if (!k || !*k) continue;
        if (strcmp(k, "profiles") == 0 || strcmp(k, "active_profile") == 0 || strcmp(k, "_doc") == 0) continue;
        if (strcmp(k, "api_base") == 0 && resolved_base)
            j_obj_set_str(settings, k, resolved_base);
        else
            j_obj_set(settings, k, j_dup(prof->u.obj.mem[i].val));
    }
    free(resolved_base);
    return 0;
}

static int profile_name_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

char **config_profile_names(int *count) {
    if (count) *count = 0;
    Json *settings = settings_read();
    Json *profiles = j_get(settings, "profiles");
    char **names = NULL;
    int n = 0, cap = 0;
    if (profiles && profiles->type == J_OBJ) {
        for (size_t i = 0; i < profiles->u.obj.len; i++) {
            const char *k = profiles->u.obj.mem[i].key;
            Json *v = profiles->u.obj.mem[i].val;
            if (!k || !v || v->type != J_OBJ) continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 8;
                names = xrealloc(names, (size_t)cap * sizeof(char *));
            }
            names[n++] = xstrdup(k);
        }
    }
    j_free(settings);
    if (n > 1) qsort(names, (size_t)n, sizeof(char *), profile_name_cmp);
    if (count) *count = n;
    return names;
}

void config_profile_names_free(char **names, int count) {
    if (!names) return;
    for (int i = 0; i < count; i++) free(names[i]);
    free(names);
}

int config_set_active_profile(const char *name) {
    Json *settings = settings_read();
    if (name && *name) j_obj_set_str(settings, "active_profile", name);
    else j_obj_del(settings, "active_profile");
    int rc = settings_write(settings);
    j_free(settings);
    return rc;
}

static Json *profile_model_defaults(const Config *cfg) {
    Json *md = j_obj();
    const char *keys[] = {"reasoning_effort", "context_window", "max_output_tokens", "image_max_bytes",
                          "request_extra", "service_tier", NULL};
    for (int i = 0; keys[i]; i++) {
        Json *v = NULL;
        if (strcmp(keys[i], "reasoning_effort") == 0 && cfg->reasoning_effort)
            v = j_str(cfg->reasoning_effort);
        else if (strcmp(keys[i], "context_window") == 0 && cfg->context_window > 0)
            v = j_num((double)cfg->context_window);
        else if (strcmp(keys[i], "max_output_tokens") == 0 && cfg->max_output_tokens > 0)
            v = j_num((double)cfg->max_output_tokens);
        else if (strcmp(keys[i], "image_max_bytes") == 0 && cfg->image_max_bytes > 0)
            v = j_num((double)cfg->image_max_bytes);
        else if (strcmp(keys[i], "request_extra") == 0 && cfg->request_extra)
            v = j_dup(cfg->request_extra);
        else if (strcmp(keys[i], "service_tier") == 0 && cfg->service_tier)
            v = j_str(cfg->service_tier);
        j_obj_set(md, keys[i], v ? v : j_null());
    }
    return md;
}

int config_apply_profile(Config *cfg, const char *name, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!cfg) return -1;
    if (!profile_name_valid(name)) {
        if (err_out) *err_out = xasprintf("Invalid profile name \"%s\".", name ? name : "");
        return -1;
    }
    Json *settings = settings_read();
    Json *prof = profile_find(settings, name);
    if (!prof) {
        if (err_out) *err_out = profile_not_found_msg(name);
        j_free(settings);
        return -1;
    }
    char *resolved_base = NULL;
    const char *raw_base = j_get_str(prof, "api_base");
    if (raw_base && strchr(raw_base, '{')) {
        char *rerr = NULL;
        if (config_resolve_api_base(raw_base, prof, &resolved_base, &rerr) != 0) {
            if (err_out) *err_out = rerr;
            else free(rerr);
            j_free(settings);
            return -1;
        }
    }
    char *saved_workdir = cfg->workdir ? xstrdup(cfg->workdir) : NULL;
    /* 连接字段先复位到默认值，再叠加 profile 中显式给出的字段。 */
    set_str(&cfg->provider, SL_PROVIDER_RESPONSES);
    set_str(&cfg->api_base, provider_default_api_base(SL_PROVIDER_RESPONSES));
    set_str(&cfg->model, provider_default_model(SL_PROVIDER_RESPONSES));
    set_str(&cfg->api_key_env, NULL);
    set_str(&cfg->auth, "auto");
    set_str(&cfg->reasoning_effort, "high");
    set_str(&cfg->reasoning_summary, NULL);
    set_str(&cfg->service_tier, NULL);
    set_str(&cfg->send_reasoning, "auto");
    cfg->stream = 1;
    cfg->prompt_cache_key = 1;
    cfg->parallel_tool_calls = 1;
    cfg->keep_reasoning_items = 1;
    cfg->context_window = 0;
    cfg->max_output_tokens = 0;
    cfg->image_max_bytes = 4000000;
    cfg->max_cost_usd = 0;
    cfg->has_max_cost = 0;
    cfg->retry_budget_s = 0;
    cfg->has_retry_budget = 0;
    cfg->request_max_retries = 4;
    cfg->stream_max_retries = 5;
    cfg->unbounded_connection_retries = 1;
    cfg->stream_idle_timeout_ms = 300000;
    cfg->cache_keepalive_s = 240;
    cfg->cache_keepalive_max = 0;
    j_free(cfg->gateway);
    cfg->gateway = NULL;
    j_free(cfg->accounts);
    cfg->accounts = NULL;
    j_free(cfg->request_extra);
    cfg->request_extra = NULL;
    j_free(cfg->pricing_per_token);
    cfg->pricing_per_token = NULL;
    j_free(cfg->model_options);
    cfg->model_options = NULL;
    j_free(cfg->compaction);
    cfg->compaction = NULL;
    j_free(cfg->shell_environment_policy);
    cfg->shell_environment_policy = NULL;
    apply_json(cfg, prof);
    if (resolved_base) {
        set_str(&cfg->api_base, resolved_base);
        free(resolved_base);
        resolved_base = NULL;
    }
    /* workdir 等会话级字段不从 profile 改变 */
    if (saved_workdir) {
        set_str(&cfg->workdir, saved_workdir);
        free(saved_workdir);
    }
    if (!cfg->provider || !*cfg->provider) set_str(&cfg->provider, SL_PROVIDER_RESPONSES);
    if (!cfg->model || !*cfg->model) set_str(&cfg->model, provider_default_model(cfg->provider));
    if (!cfg->api_base || !*cfg->api_base) set_str(&cfg->api_base, provider_default_api_base(cfg->provider));
    if (cfg->gateway && cfg->gateway->type == J_OBJ && j_get_str(cfg->gateway, "api_base")) {
        config_apply_gateway_route(cfg, cfg->model ? cfg->model : "");
    }
    j_free(cfg->model_defaults);
    cfg->model_defaults = profile_model_defaults(cfg);
    if (cfg->context_window <= 0) {
        long long w = context_window_for_model(cfg->model ? cfg->model : "");
        if (w > 0) cfg->context_window = (long)w;
    }
    config_apply_model_switch(cfg, cfg->model ? cfg->model : "");
    free(cfg->anthropic_wire);
    cfg->anthropic_wire = NULL;
    cfg->anthropic_wire_t0 = 0;
    cfg->anthropic_cache_tokens = 0;
    cfg->anthropic_keepalive_off = 0;
    j_free(settings);
    return 0;
}

int config_save_profile(const Config *cfg, const char *name, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!cfg) return -1;
    if (!profile_name_valid(name)) {
        if (err_out) *err_out = xasprintf("Invalid profile name \"%s\".", name ? name : "");
        return -1;
    }
    Json *settings = settings_read();
    Json *profiles = j_get(settings, "profiles");
    if (!profiles || profiles->type != J_OBJ) {
        profiles = j_obj();
        j_obj_set(settings, "profiles", profiles);
    }
    Json *p = j_obj();
    if (cfg->provider) j_obj_set_str(p, "provider", cfg->provider);
    if (cfg->model) j_obj_set_str(p, "model", cfg->model);
    if (cfg->api_base) j_obj_set_str(p, "api_base", cfg->api_base);
    if (cfg->api_key_env && *cfg->api_key_env) j_obj_set_str(p, "api_key_env", cfg->api_key_env);
    if (cfg->auth) j_obj_set_str(p, "auth", cfg->auth);
    if (cfg->reasoning_effort) j_obj_set_str(p, "reasoning_effort", cfg->reasoning_effort);
    if (cfg->reasoning_summary) j_obj_set_str(p, "reasoning_summary", cfg->reasoning_summary);
    if (cfg->send_reasoning) j_obj_set_str(p, "send_reasoning", cfg->send_reasoning);
    if (cfg->service_tier) j_obj_set_str(p, "service_tier", cfg->service_tier);
    if (cfg->gateway) j_obj_set(p, "gateway", j_dup(cfg->gateway));
    if (cfg->accounts) j_obj_set(p, "accounts", j_dup(cfg->accounts));
    if (cfg->request_extra) j_obj_set(p, "request_extra", j_dup(cfg->request_extra));
    if (cfg->pricing_per_token) j_obj_set(p, "pricing_per_token", j_dup(cfg->pricing_per_token));
    if (cfg->model_options) j_obj_set(p, "model_options", j_dup(cfg->model_options));
    if (cfg->compaction) j_obj_set(p, "compaction", j_dup(cfg->compaction));
    if (cfg->shell_environment_policy) j_obj_set(p, "shell_environment_policy", j_dup(cfg->shell_environment_policy));
    if (cfg->context_window > 0) j_obj_set_num(p, "context_window", (double)cfg->context_window);
    if (cfg->max_output_tokens > 0) j_obj_set_num(p, "max_output_tokens", (double)cfg->max_output_tokens);
    if (cfg->image_max_bytes > 0) j_obj_set_num(p, "image_max_bytes", (double)cfg->image_max_bytes);
    j_obj_set_bool(p, "prompt_cache_key", cfg->prompt_cache_key);
    j_obj_set_bool(p, "parallel_tool_calls", cfg->parallel_tool_calls);
    j_obj_set_bool(p, "keep_reasoning_items", cfg->keep_reasoning_items);
    j_obj_set(profiles, name, p);
    j_obj_set_str(settings, "active_profile", name);
    int rc = settings_write(settings);
    if (rc != 0 && err_out) *err_out = xstrdup("Could not write ~/.shellloom/config.json.");
    j_free(settings);
    return rc;
}

static char *project_key(const char *cwd) {
    char *root = git_root(cwd);
    if (root) return root;
    char resolved[4096];
    if (realpath(cwd, resolved)) return xstrdup(resolved);
    return xstrdup(cwd);
}

int settings_trust(const char *cwd) {
    Json *s = settings_read();
    Json *projects = j_get(s, "projects");
    char *key = project_key(cwd);
    const char *level = (projects && projects->type == J_OBJ) ? j_get_str(projects, key) : NULL;
    int rc = -1;
    if (level && strcmp(level, "trusted") == 0) rc = 1;
    else if (level && strcmp(level, "untrusted") == 0) rc = 0;
    free(key);
    j_free(s);
    return rc;
}

int settings_is_trusted(int trust_value) { return trust_value == 1; }

int settings_set_trust(const char *cwd, int trusted) {
    Json *s = settings_read();
    Json *projects = j_get(s, "projects");
    if (!projects || projects->type != J_OBJ) {
        projects = j_obj();
        j_obj_set(s, "projects", projects);
    }
    char *key = project_key(cwd);
    j_obj_set_str(projects, key, trusted ? "trusted" : "untrusted");
    free(key);
    int rc = settings_write(s);
    j_free(s);
    return rc;
}

/* ------------------------------------------------------------------ 新会话配置 */

static const char *USER_SETTING_KEYS[] = {
    "model", "reasoning_effort", "reasoning_summary", "api_base", "auth", "api_key_env",
    "stream", "prompt_cache_key", "keep_reasoning_items", "bash_timeout_s", "tool_output_max_chars",
    "request_extra", "shell_environment_policy", "retry_budget_s", "request_max_retries",
    "stream_max_retries", "unbounded_connection_retries", "stream_idle_timeout_ms",
    "compaction", "progress_updates", "request_user_input", "next_question", "send_reasoning",
    "image_max_bytes", "context_window", "max_output_tokens", "max_turns", "max_cost_usd",
    "pricing_per_token", "status_line", "model_options", "service_tier", "cache_keepalive_s",
    "cache_keepalive_max", "snapshots", "remote_env", "parallel_tool_calls", NULL};

static const char *PROVIDER_SETTING_KEYS[] = {
    "model", "api_base", "auth", "api_key_env", "request_extra", "context_window", "max_output_tokens",
    "image_max_bytes", "model_options", "service_tier", NULL};

static int key_in_list(const char *key, const char **list) {
    for (int i = 0; list[i]; i++) if (strcmp(key, list[i]) == 0) return 1;
    return 0;
}

static int base_is_official(const char *provider, const char *api_base) {
    const char *own = provider_default_api_base(provider);
    if (!own || !*own) return 0;
    char *b = xstrdup(api_base ? api_base : "");
    size_t n = strlen(b);
    while (n > 0 && b[n - 1] == '/') b[--n] = '\0';
    char *o = xstrdup(own);
    size_t m = strlen(o);
    while (m > 0 && o[m - 1] == '/') o[--m] = '\0';
    int same = n == m && strcmp(b, o) == 0;
    free(b); free(o);
    return same;
}

static int gateway_family_match(const char *slug, const char *family) {
    size_t fl = strlen(family);
    for (const char *p = slug; (p = strstr(p, family)) != NULL; p++) {
        int before = (p == slug) || (p > slug && strchr("-._", p[-1]) != NULL);
        char after = p[fl];
        int aft = (after == '\0') || strchr("-._:", after) != NULL || isdigit((unsigned char)after);
        if (before && aft) return 1;
    }
    return 0;
}

static int gateway_chat_model(const char *slug) {
    static const char *const families[] = {"deepseek", "kimi", "moonshot", "qwen", "qwq", "glm", "chatglm", "minimax",
                                           "grok", "gpt-oss", "llama", "gemma", "phi", "mistral", "mixtral",
                                           "codestral", "devstral", "ministral", "pixtral", NULL};
    for (int i = 0; families[i]; i++) if (gateway_family_match(slug, families[i])) return 1;
    return 0;
}

static int gateway_provider_valid(const char *p) {
    return p && (strcmp(p, SL_PROVIDER_RESPONSES) == 0 || strcmp(p, SL_PROVIDER_ANTHROPIC) == 0 ||
                 strcmp(p, SL_PROVIDER_CHAT) == 0);
}

static const char *gateway_provider_for(const char *model, const Json *gw) {
    Json *rules = j_get(gw, "model_providers");
    if (rules && rules->type == J_OBJ) {
        Json *exact = j_get(rules, model);
        if (exact && exact->type == J_STR && gateway_provider_valid(exact->u.str)) return exact->u.str;
        const char *best = NULL;
        size_t best_len = 0;
        for (size_t i = 0; i < rules->u.obj.len; i++) {
            const char *pat = rules->u.obj.mem[i].key;
            Json *v = rules->u.obj.mem[i].val;
            if (!pat || !v || v->type != J_STR || !gateway_provider_valid(v->u.str)) continue;
            size_t pl = strlen(pat);
            if (pl < 2 || pat[pl - 1] != '*') continue;
            if (strncmp(model, pat, pl - 1) != 0) continue;
            if (pl > best_len) { best = v->u.str; best_len = pl; }
        }
        if (best) return best;
    }
    char *low = str_lower_dup(model ? model : "");
    int is_anth = strstr(low, "claude-") != NULL;
    free(low);
    if (is_anth) return SL_PROVIDER_ANTHROPIC;
    const char *at = strchr(model ? model : "", '@');
    size_t n = at ? (size_t)(at - model) : strlen(model ? model : "");
    char *tmp = xstrndup(model ? model : "", n);
    char *slash = strrchr(tmp, '/');
    const char *slug_src = slash ? slash + 1 : tmp;
    char *slug = str_lower_dup(slug_src);
    free(tmp);
    low = str_lower_dup(model ? model : "");
    int is_gemini = strstr(low, "gemini-") != NULL;
    free(low);
    int chat = is_gemini || gateway_chat_model(slug);
    free(slug);
    return chat ? SL_PROVIDER_CHAT : SL_PROVIDER_RESPONSES;
}

Json *config_gateway_route(const char *model, const Json *gw) {
    if (!gw || gw->type != J_OBJ) return NULL;
    const char *base = j_get_str(gw, "api_base");
    if (!base || !*base) return NULL;
    const char *prov = gateway_provider_for(model ? model : "", gw);
    size_t bl = strlen(base);
    char *trimmed = xstrndup(base, bl);
    while (bl > 0 && trimmed[bl - 1] == '/') trimmed[--bl] = '\0';
    char *route_base;
    if (strcmp(prov, SL_PROVIDER_ANTHROPIC) == 0) {
        const char *ab = j_get_str(gw, "anthropic_api_base");
        if (ab && *ab) {
            route_base = xstrdup(ab);
            size_t al = strlen(route_base);
            while (al > 0 && route_base[al - 1] == '/') route_base[--al] = '\0';
        } else if (bl > 3 && strcmp(trimmed + bl - 3, "/v1") == 0) {
            route_base = xstrndup(trimmed, bl - 3);
        } else route_base = xstrdup(trimmed);
    } else route_base = xstrdup(trimmed);
    free(trimmed);
    Json *r = j_obj();
    j_obj_set_str(r, "provider", prov);
    j_obj_set_str(r, "api_base", route_base);
    free(route_base);
    const char *env = j_get_str(gw, "api_key_env");
    if (env && *env) j_obj_set_str(r, "api_key_env", env);
    else j_obj_set_null(r, "api_key_env");
    j_obj_set_str(r, "auth", "api_key");
    Json *acct = j_get(gw, "accounts");
    j_obj_set(r, "accounts", acct ? j_dup(acct) : j_null());
    return r;
}

int config_apply_gateway_route(Config *cfg, const char *model) {
    if (!cfg || !cfg->gateway || cfg->gateway->type != J_OBJ) return 0;
    Json *route = config_gateway_route(model ? model : (cfg->model ? cfg->model : ""), cfg->gateway);
    if (!route) return 0;
    const char *prov = j_get_str(route, "provider");
    const char *base = j_get_str(route, "api_base");
    const char *env = j_get_str(route, "api_key_env");
    const char *auth = j_get_str(route, "auth");
    if (prov) { free(cfg->provider); cfg->provider = xstrdup(prov); }
    if (base) { free(cfg->api_base); cfg->api_base = xstrdup(base); }
    free(cfg->api_key_env); cfg->api_key_env = env ? xstrdup(env) : NULL;
    if (auth) { free(cfg->auth); cfg->auth = xstrdup(auth); }
    j_free(cfg->accounts);
    Json *acct = j_get(route, "accounts");
    cfg->accounts = j_is_null(acct) ? NULL : j_dup(acct);
    j_free(route);
    return 1;
}

Json *config_new_session_json(const char *cwd, int interactive, const Json *settings, const Json *overrides) {
    Json *cfg = j_parse(SL_DEFAULT_CONFIG_JSON, strlen(SL_DEFAULT_CONFIG_JSON), NULL);
    if (!cfg) cfg = j_obj();
    if (!settings || settings->type != J_OBJ) settings = j_obj();
    if (!overrides || overrides->type != J_OBJ) overrides = j_obj();
    Json *gw = j_get(settings, "gateway");
    if (!gw || gw->type != J_OBJ || !j_get_str(gw, "api_base") || j_get_str(overrides, "provider")) gw = NULL;
    Json *gw_route = NULL;
    const char *prov = NULL;
    if (gw) {
        const char *gm = j_get_str(overrides, "model");
        if (!gm || !*gm) gm = j_get_str(settings, "model");
        if (!gm || !*gm) gm = provider_default_model(SL_PROVIDER_RESPONSES);
        gw_route = config_gateway_route(gm, gw);
        if (gw_route) prov = j_get_str(gw_route, "provider");
        else gw = NULL;
    }
    if (!prov || !*prov) {
        prov = j_get_str(overrides, "provider");
        if (!prov || !*prov) prov = j_get_str(settings, "provider");
        if (!prov || !*prov) prov = SL_PROVIDER_RESPONSES;
    }
    const char *settings_prov = j_get_str(settings, "provider");
    if (!settings_prov) settings_prov = SL_PROVIDER_RESPONSES;
    int same_provider = gw ? 1 : (strcmp(settings_prov, prov) == 0 || j_get_str(overrides, "provider") == NULL);
    /* 覆盖项里的 provider 明确不同而设置里没有对应地址时，只沿用通用设置 */
    if (!gw && j_get_str(overrides, "provider") && strcmp(settings_prov, prov) != 0) same_provider = 0;

    for (int i = 0; USER_SETTING_KEYS[i]; i++) {
        const char *k = USER_SETTING_KEYS[i];
        Json *v = j_get(settings, k);
        if (!v) continue;
        if (!same_provider && key_in_list(k, PROVIDER_SETTING_KEYS)) continue;
        j_obj_set(cfg, k, j_dup(v));
    }
    const char *model = j_get_str(overrides, "model");
    if (!model || !*model) model = same_provider ? j_get_str(settings, "model") : NULL;
    if (!model || !*model) model = provider_default_model(prov);
    if (model && *model) j_obj_set_str(cfg, "model", model);
    else j_obj_set_null(cfg, "model");
    model = j_get_str(cfg, "model");
    if (j_get_str(overrides, "effort")) j_obj_set_str(cfg, "reasoning_effort", j_get_str(overrides, "effort"));
    else if (same_provider && j_get_str(settings, "reasoning_effort")) j_obj_set_str(cfg, "reasoning_effort", j_get_str(settings, "reasoning_effort"));
    j_obj_set_str(cfg, "provider", prov);
    const char *api_base = j_get_str(overrides, "api_base");
    if (!api_base && gw_route) api_base = j_get_str(gw_route, "api_base");
    if (!api_base && same_provider) api_base = j_get_str(settings, "api_base");
    if (!api_base || !*api_base) api_base = provider_default_api_base(prov);
    char *resolved_base = NULL;
    Json *places = j_obj();
    {
        const char *pkeys[] = {"region", "resource", "project", NULL};
        for (int i = 0; pkeys[i]; i++) {
            Json *v = j_get(overrides, pkeys[i]);
            if (!v) v = j_get(settings, pkeys[i]);
            if (v && v->type == J_STR) j_obj_set(places, pkeys[i], j_dup(v));
        }
        Json *sp = j_get(settings, "service_places");
        if (sp && sp->type == J_OBJ) {
            for (size_t i = 0; i < sp->u.obj.len; i++) {
                if (!j_get(places, sp->u.obj.mem[i].key))
                    j_obj_set(places, sp->u.obj.mem[i].key, j_dup(sp->u.obj.mem[i].val));
            }
        }
    }
    if (api_base && strchr(api_base, '{')) {
        char *base_err = NULL;
        if (config_resolve_api_base(api_base, places, &resolved_base, &base_err) == 0) {
            api_base = resolved_base;
        } else {
            j_obj_set_str(cfg, "api_base_error", base_err ? base_err : "Invalid api_base placeholder.");
            free(base_err);
        }
    }
    if (api_base && *api_base) j_obj_set_str(cfg, "api_base", api_base);
    else j_obj_set_str(cfg, "api_base", "");
    free(resolved_base);
    j_free(places);
    if (!j_get_str(cfg, "reasoning_effort")) j_obj_set_str(cfg, "reasoning_effort", "high");
    j_obj_set_str(cfg, "workdir", cwd);
    if (j_get_str(overrides, "remote_env")) j_obj_set_str(cfg, "remote_env", j_get_str(overrides, "remote_env"));
    if (j_get_str(overrides, "auth")) j_obj_set_str(cfg, "auth", j_get_str(overrides, "auth"));
    else if (gw_route && j_get_str(gw_route, "auth")) j_obj_set_str(cfg, "auth", j_get_str(gw_route, "auth"));
    else if (!j_get_str(cfg, "auth")) j_obj_set_str(cfg, "auth", "auto");
    if (gw) {
        j_obj_set(cfg, "gateway", j_dup(gw));
        Json *racc = j_get(gw_route, "accounts");
        j_obj_set(cfg, "accounts", racc ? j_dup(racc) : j_null());
    } else {
        j_obj_set_null(cfg, "gateway");
    }
    j_obj_set_str(cfg, "connection_id", "current");
    if (interactive) {
        j_obj_set_null(cfg, "max_turns");
        if (!j_get_str(cfg, "reasoning_summary")) j_obj_set_str(cfg, "reasoning_summary", "auto");
        if (!j_get(settings, "progress_updates")) j_obj_set_bool(cfg, "progress_updates", 1);
        if (!j_get(cfg, "request_user_input")) j_obj_set_bool(cfg, "request_user_input", 1);
    }
    if (!j_get(settings, "progress_updates") && !interactive) j_obj_set_bool(cfg, "progress_updates", 0);
    if (!j_get(cfg, "request_user_input")) j_obj_set_bool(cfg, "request_user_input", 0);
    if (!j_get(cfg, "stream")) j_obj_set_bool(cfg, "stream", 1);
    if (!j_get(cfg, "prompt_cache_key")) j_obj_set_bool(cfg, "prompt_cache_key", 1);
    if (!j_get(cfg, "parallel_tool_calls")) j_obj_set_bool(cfg, "parallel_tool_calls", 1);
    if (!j_get(cfg, "keep_reasoning_items")) j_obj_set_bool(cfg, "keep_reasoning_items", 1);
    if (!j_get(cfg, "status_line")) j_obj_set_bool(cfg, "status_line", 1);
    if (!j_get(cfg, "bash_timeout_s")) j_obj_set_num(cfg, "bash_timeout_s", 120);
    if (!j_get(cfg, "tool_output_max_chars")) j_obj_set_num(cfg, "tool_output_max_chars", 40000);
    if (!j_get(cfg, "image_max_bytes")) j_obj_set_num(cfg, "image_max_bytes", 4000000);
    if (!j_get(cfg, "send_reasoning")) j_obj_set_str(cfg, "send_reasoning", "auto");
    if (!j_get(cfg, "request_max_retries")) j_obj_set_num(cfg, "request_max_retries", 4);
    if (!j_get(cfg, "stream_max_retries")) j_obj_set_num(cfg, "stream_max_retries", 5);
    if (!j_get(cfg, "unbounded_connection_retries")) j_obj_set_bool(cfg, "unbounded_connection_retries", 1);
    if (!j_get(cfg, "stream_idle_timeout_ms")) j_obj_set_num(cfg, "stream_idle_timeout_ms", 300000);
    if (!j_get(cfg, "cache_keepalive_s")) j_obj_set_num(cfg, "cache_keepalive_s", 240);
    if (!j_get(cfg, "max_output_tokens")) j_obj_set_null(cfg, "max_output_tokens");

    /* model_defaults 记录连接层的默认值（在应用 model_options 之前） */
    Json *md = j_obj();
    const char *md_keys[] = {"reasoning_effort", "context_window", "max_output_tokens", "image_max_bytes",
                             "request_extra", "service_tier", NULL};
    for (int i = 0; md_keys[i]; i++) {
        Json *v = j_get(cfg, md_keys[i]);
        j_obj_set(md, md_keys[i], v ? j_dup(v) : j_null());
    }
    j_obj_set(cfg, "model_defaults", md);

    /* model_options[model] 覆盖连接默认值（只覆盖非 null 字段） */
    Json *model_options = j_get(cfg, "model_options");
    Json *model_ov = (model_options && model_options->type == J_OBJ)
                         ? j_get(model_options, model ? model : "") : NULL;
    if (model_ov && model_ov->type == J_OBJ) {
        const char *ov_keys[] = {"reasoning_effort", "context_window", "max_output_tokens", "image_max_bytes",
                                 "request_extra", "service_tier", NULL};
        for (int i = 0; ov_keys[i]; i++) {
            Json *v = j_get(model_ov, ov_keys[i]);
            if (v && v->type != J_NULL) j_obj_set(cfg, ov_keys[i], j_dup(v));
        }
    }

    /* context_window 未显式配置时按模型表取值 */
    Json *cw = j_get(cfg, "context_window");
    if (!cw || cw->type == J_NULL) {
        long long w = model ? context_window_for_model(model) : 0;
        if (w > 0) j_obj_set_num(cfg, "context_window", (double)w);
        else j_obj_set_null(cfg, "context_window");
    }
    const char *eff_final = j_get_str(cfg, "reasoning_effort");
    if (!eff_final) {
        j_obj_set_str(cfg, "reasoning_effort", "high");
        eff_final = "high";
    }
    /* 显式 persistent 保持原值（不支持的连接会在回合开始时给出明确错误）；其余 effort 按目录拟合。 */
    if (strcmp(eff_final, "persistent") != 0) {
        char *fitted_eff = fit_effort_for_api(j_get_str(cfg, "api_base"), model, eff_final);
        if (fitted_eff) {
            j_obj_set_str(cfg, "reasoning_effort", fitted_eff);
            free(fitted_eff);
        }
    }
    /* api_key_env：显式覆盖 > 网关配置 > 设置里的同名提供方 > 官方地址的默认变量 */
    const char *key_env = j_get_str(overrides, "api_key_env");
    if ((!key_env || !*key_env) && gw) key_env = j_get_str(gw, "api_key_env");
    if (!key_env || !*key_env) key_env = (!gw && same_provider) ? j_get_str(settings, "api_key_env") : NULL;
    const char *base_now = j_get_str(cfg, "api_base");
    if (!key_env || !*key_env) key_env = (!gw && base_is_official(prov, base_now)) ? provider_default_api_key_env(prov) : NULL;
    if (key_env && *key_env) j_obj_set_str(cfg, "api_key_env", key_env);
    else j_obj_set_null(cfg, "api_key_env");
    if (gw_route) j_free(gw_route);
    return cfg;
}
