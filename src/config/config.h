/* shellloom — 会话配置、全局设置、凭据与价格/上下文窗口表。 */
#ifndef SHELLLOOM_CONFIG_H
#define SHELLLOOM_CONFIG_H

#include "json.h"
#include "schema.h"
#include "tables.h"
#include "util.h"

#define SL_PROVIDER_RESPONSES "openai-responses"
#define SL_PROVIDER_ANTHROPIC "anthropic"
#define SL_PROVIDER_CHAT "openai-chat"

typedef struct {
    char *model;
    char *api_base;
    char *provider;
    char *api_key_env;      /* 配置中显式指定的变量名，可为 NULL */
    char *auth;
    char *reasoning_effort;
    char *reasoning_summary;
    char *service_tier;
    char *workdir;
    char *send_reasoning;
    char *remote_env;            /* 远程执行环境命令（如 shellloom env serve 或 ssh host ...）；NULL 表示本地 */
    int stream;
    int prompt_cache_key;
    int parallel_tool_calls;
    int keep_reasoning_items;
    int progress_updates;
    int status_line;
    int unbounded_connection_retries;
    long max_output_tokens;      /* 0 = 不限制 */
    long max_turns;              /* 0 = 不限制 */
    long tool_output_max_chars;
    long image_max_bytes;
    long bash_timeout_s;
    long cache_keepalive_s;
    long cache_keepalive_max;
    long stream_idle_timeout_ms;
    long request_max_retries;
    long stream_max_retries;
    long context_window;         /* 0 = 未设置 */
    double max_cost_usd;
    int has_max_cost;
    double retry_budget_s;
    int has_retry_budget;
    Json *pricing_per_token;
    Json *request_extra;
    Json *accounts;
    Json *compaction;
    Json *shell_environment_policy;
    Json *gateway;
    Json *model_defaults;
    Json *model_options;
    Json *raw;                   /* 完整会话 config.json 对象 */
    char *trace_dir;             /* 运行时：该会话的 call trace 目录，不写入 config.json */
    long trace_turn;             /* 运行时：当前回合号，供 trace 记录 */
    char *anthropic_wire;        /* 运行时：最近一次带工具调用的 Anthropic 请求体 */
    double anthropic_wire_t0;    /* 该请求开始时间（mono_now） */
    long anthropic_cache_tokens; /* 上次响应缓存读+写 token */
    int anthropic_keepalive_off; /* 保持连接失败后停止刷新 */
} Config;

/* 运行时默认值（容器模式） */
void config_init_defaults(Config *cfg);
/* 从会话目录读取 config.json；缺失时写出默认配置。note 非空时追加说明。 */
int config_load(Config *cfg, const char *session_dir, StrBuf *notes);
void config_free(Config *cfg);
/* 把当前配置字段写回 cfg->raw 并保存到会话目录 */
int config_save_session(const Config *cfg, const char *session_dir);
/* 构造 ShellLoom 设置/会话配置的 JSON Schema，并校验对象（错误写入 errors）。 */
Json *config_schema_build(void);
int config_validate_settings(const Json *obj, SchemaErrors *errors);
/* 读取/写入完整会话 config.json 对象（CLI 新建会话时用） */
int config_write_json(const char *path, const Json *obj);
Json *config_read_json(const char *path);
/* 新建会话的 config.json 对象：全局设置 + 运行覆盖项（model/effort/provider/api_base/api_key_env）。 */
Json *config_new_session_json(const char *cwd, int interactive, const Json *settings, const Json *overrides);

const char *provider_default_api_base(const char *provider);
const char *provider_default_api_key_env(const char *provider);
const char *provider_default_model(const char *provider);
const char *provider_image_part(const char *provider);
/* 有效密钥环境变量名：配置显式指定；否则仅当 api_base 为官方地址时使用提供方默认变量 */
const char *config_key_env(const Config *cfg);
/* 网关：按模型名选择 provider/api_base/api_key_env/accounts，并应用到 Config。 */
Json *config_gateway_route(const char *model, const Json *gateway);
int config_apply_gateway_route(Config *cfg, const char *model);
/* 同步模型目录（models.dev 兼容 JSON）到 ~/.shellloom/models.json；返回 0 成功。 */
int config_models_sync(const char *url, int *count_out, char **err_out);
/* 模型目录是否到了自动同步时间（每天一次，失败后一小时再试；model_catalog_url 为 null 时禁用）。 */
int config_catalog_due(void);
/* 如到期，在后台子进程中静默同步模型目录（不阻塞启动；供交互会话调用）。 */
void config_catalog_sync_later(void);

/* 价格与上下文窗口 */
const PriceEntry *pricing_lookup(const char *model);
long long context_window_for_model(const char *model);
/* 模型目录中的可用 effort 级别（空格分隔；"" 表示不可调节；NULL 表示未知）。调用者 free。 */
char *config_model_efforts(const Config *cfg, const char *model);
/* 把 effort 拟合到模型目录公布的级别；未知时保持原值。调用者 free。 */
char *config_fit_effort(const Config *cfg, const char *model, const char *effort);
/* 该连接/模型是否支持 Persistent reasoning（Responses + gpt-6.3-astra，无 gateway，API key 认证）。 */
int config_supports_persistent(const Config *cfg, const char *model);
/* 切换模型时应用 model_defaults 与 model_options[model]，并拟合 effort。 */
void config_apply_model_switch(Config *cfg, const char *model);

/* 全局设置 ~/.shellloom/config.json */
Json *settings_read(void);
int settings_write(const Json *settings);
int settings_trust(const char *cwd);      /* 1 信任，0 不信任，-1 未决定 */
int settings_set_trust(const char *cwd, int trusted);
int settings_is_trusted(int trust_value);

/* 校验并展开 api_base 中的 {region}/{resource}/{project} 占位符。
 * places 可为 NULL；先查 places 对象同名字段，再查环境变量（region/project）。
 * 成功返回 0 并把结果写入 *out（malloc）；失败返回 -1 并写 err_out（malloc）。 */
int config_resolve_api_base(const char *api_base, const Json *places, char **out, char **err_out);

/* 命名连接 profiles（保存在全局 settings 的 profiles 对象中） */
int config_profile_merge_settings(Json *settings, const char *name, char **err_out);
char **config_profile_names(int *count);
void config_profile_names_free(char **names, int count);
int config_apply_profile(Config *cfg, const char *name, char **err_out);
int config_save_profile(const Config *cfg, const char *name, char **err_out);
int config_set_active_profile(const char *name);

#endif
