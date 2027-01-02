/* shellloom — 模型提供方：OpenAI Responses、Anthropic Messages、OpenAI Chat Completions。
 * transcript 统一保存为 Responses 风格的规范条目；向 Chat/Anthropic 发送时转换，收到回复后转换回规范条目。 */
#ifndef SHELLLOOM_PROVIDER_H
#define SHELLLOOM_PROVIDER_H

#include "config.h"
#include "json.h"

typedef struct {
    char *call_id;
    char *name;
    char *arguments;
    char *invalid;          /* 非 NULL：该调用不能执行的原因（如输出被截断） */
} ToolCall;

typedef struct {
    Json *append_items;     /* 要追加到 transcript 的规范条目数组 */
    ToolCall *calls;
    int ncalls;
    int cap_calls;
    char *reply;            /* 助手文本回复 */
    char *reasoning_text;   /* 思考文本（仅用于展示/记录） */
    Json *input_transformations; /* Responses: 服务端从输入中移除/转换的条目（用于裁剪旧 reasoning） */
    long input_tokens;
    long cached_tokens;
    long cache_write_tokens;
    long output_tokens;
    long reasoning_tokens;
    int has_reported_cost;
    double reported_cost;
    int byok;
    double byok_cost;
    char *status;           /* completed / incomplete */
    char *incomplete_reason;
    int refused;
    char *refusal_category;
    char *model;
    double latency_s;
    double first_token_s;   /* 流式响应首个内容事件/增量的耗时，-1 表示未记录（如非流式） */
} ModelReply;

typedef struct {
    int status;             /* HTTP 状态；0 表示传输失败；200 表示流内失败 */
    char *body;             /* 错误响应体（malloc） */
    char *code;             /* 解析出的错误码，可 NULL */
    double retry_after;     /* 秒，-1 表示未提供 */
    int network;            /* 传输层/连接失败 */
    int aborted;            /* 被用户取消 */
    int timed_out;
    int stream_failure;     /* HTTP 200 之后的流内错误 */
    int interrupted;        /* 流提前结束或响应无法解析（可重试） */
    char *message;          /* 可读的连接错误说明 */
} ProviderError;

/* kind: "text" 或 "reasoning" */
typedef void (*ProviderDeltaFn)(const char *kind, const char *delta, void *ud);

void model_reply_free(ModelReply *r);
void provider_error_free(ProviderError *e);

/* 构造规范条目 */
Json *item_user_text(const char *text);
Json *item_developer_text(const char *text);
Json *item_assistant_text(const char *text);
Json *item_tool_result(const char *call_id, const char *output);
Json *provider_tools_spec(const char *user, int interactive, int allow_questions);
const char *provider_image_part_for(const char *provider);

/* 一次模型调用。返回 0 成功；失败返回 -1 并填充 err。 */
int provider_send(Config *cfg, const char *prompt, const Json *items, const Json *tools,
                  const char *session_id, const char *token,
                  ProviderDeltaFn on_delta, void *delta_ud, ModelReply *out, ProviderError *err);

/* 未配对工具调用的修复与查询 */
int provider_pair_calls(Json *items, const char *text);
int provider_open_calls(const Json *items, Json *out_call_ids);
int provider_strip_reasoning(Json *items);
int provider_strip_images(Json *items);

/* 错误判定辅助 */
char *provider_error_detail(const char *body);
char *provider_error_code(const char *body);
int provider_non_retryable(const char *code);
int provider_rejects_transcript_edit(int status, const char *body, const char *code);
int provider_overflow(int status, const char *body, const char *code);
int provider_image_input_error(const char *body);
int provider_context_exhausted(const ModelReply *r);
const char *provider_transcript_image_part(const char *provider);
int provider_valid_name(const char *name);
int provider_responses_deepseek_compat(const Config *cfg);
char *provider_trace_dir(const char *session_dir);
void provider_trace_edit(const Config *cfg, const Json *fields);
/* Anthropic prompt cache keepalive：用上次请求体 + max_tokens=0 刷新缓存；成功返回 0。 */
int provider_anthropic_keepalive(Config *cfg, const char *token, long *input_tokens, long *cached_tokens,
                                 long *write_tokens, long *output_tokens, int *hit);

#endif
