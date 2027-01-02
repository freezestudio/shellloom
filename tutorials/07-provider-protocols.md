# 07 三种模型协议

本章目标：理解 ShellLoom 如何在统一 transcript 与三种模型 API 之间转换，流式响应如何被解析，以及出错时哪些会重试、哪些会触发恢复动作。

## 1. 统一抽象：规范条目进，规范条目出

```text
transcript 的规范 items + prompt.md（已展开占位符） + 工具 schema
                         │
                  provider_send()
       ┌─────────────────┼─────────────────┐
       ▼                 ▼                 ▼
 responses_send     chat_send        anth_send
  {base}/responses   {base}/chat/completions  {base}/v1/messages
       └─────────────────┬─────────────────┘
                         ▼
             HTTP（core/http.c，SSE 流式或 JSON）
                         ▼
     各协议解析器 → ModelReply{append_items, calls, reply, usage, ...}
                         ▼
        run_turn 追加规范条目、执行工具、落盘
```

`ModelReply`（见 `src/provider/provider.h`）的关键字段：

| 字段 | 含义 |
|---|---|
| `append_items` | 要追加到 transcript 的规范条目：助手文本、推理块、工具调用 |
| `calls` / `ncalls` | 本次要执行的工具调用（`call_id`、`name`、`arguments`、`invalid`） |
| `reply` | 助手最终文本 |
| `input_tokens` / `cached_tokens` / `cache_write_tokens` / `output_tokens` / `reasoning_tokens` | 归一化后的 usage |
| `status` / `incomplete_reason` | `completed` 或 `incomplete`（如被 max_tokens 截断） |
| `refused` / `refusal_category` | 安全分类器拒绝信息 |
| `reported_cost` / `has_reported_cost` | 服务商直接上报的费用（如 OpenRouter） |

失败时填充 `ProviderError`：`status`（HTTP 状态，0 表示传输失败，200 表示流内失败）、`body`、`code`、`retry_after`、`network`、`stream_failure`、`interrupted`、`aborted`、`timed_out`、`message`。

## 2. 启动时展开的占位符

`agent_reload_prompt()` 在加载 `prompt.md` 时替换：

- `{transcript_path}` → 当前会话的 `transcript.json` 绝对路径（系统提示词告诉模型可以编辑这个文件）；
- `{image_part}` → 当前协议插入图片时使用的 part 名称（Responses：`an input_image part`；Anthropic：`an image block`；Chat：`an image_url part`）。

## 3. OpenAI Responses（`openai-responses`）

请求：`POST {api_base}/responses`，头包含 `Authorization: Bearer <token>`；开启 `prompt_cache_key` 时还会带 `session_id: <uuid>` 头（DeepSeek 兼容模式不发这个头）。交互式会话启用 `request_user_input` 时，`tools` 还会包含对应的函数工具。

请求体由 `responses_body()` 构造：

| 字段 | 来源 / 说明 |
|---|---|
| `model` | 配置的模型名（经过 `deployment_name()` 处理账户前缀） |
| `instructions` | 展开占位符后的 `prompt.md` |
| `input` | 规范条目经 `responses_wire_items()`：去掉 `id` 与 `reasoning_content`；`reasoning` 条目在 OpenAI 下只有带 `encrypted_content` 才发送，在 DeepSeek 下发送纯文本 `content`（`reasoning_text` 块）；都去掉 `anthropic_thinking` |
| `tools` | `provider_tools_spec()` 生成的 bash 工具（函数名、描述、JSON Schema） |
| `parallel_tool_calls` | 配置开关，默认 true（DeepSeek 省略） |
| `reasoning` | OpenAI：`{"effort": <reasoning_effort>, "summary": <reasoning_summary>}`；DeepSeek：只发送 `effort`；`persistent` 回退为 `high` |
| `store` | 固定 `false`（DeepSeek 省略） |
| `include` | `["reasoning.encrypted_content"]`（DeepSeek 省略） |
| `stream` | 配置项，默认 true |
| `prompt_cache_key` | 开启时等于会话 id（DeepSeek 省略） |
| `max_output_tokens` | 大于 0 时发送 |
| `service_tier` | 配置了才发送（DeepSeek 省略） |

响应解析（`responses_sse_event` / `responses_consume`）：

- 流式事件中 `response.output_item.done` 收集输出条目，`response.completed` / `response.incomplete` 给出完整 response（含 usage），`response.failed` 设置 `failed`；不依赖 `data: [DONE]`；
- 流式文本 `response.output_text.delta` 与思考文本 `response.reasoning_text.delta` / `response.reasoning_summary_text.delta`（以及无 delta 时的 `.done` 文本）会被聚合与转发；
- `output` 中的 `message`、`function_call`、`reasoning` 转成规范条目；`reasoning` 在 `keep_reasoning_items` 为真且带 `encrypted_content` 或纯文本 `content` 时保留；
- 助手消息里的 `refusal` 标记为拒绝；文本聚合为 `reply`；
- usage：`input_tokens`、`input_tokens_details.cached_tokens`、`cache_write_tokens`、`output_tokens`、`output_tokens_details.reasoning_tokens` 等归一化。

**DeepSeek Responses 兼容**：当 `api_base` 主机是 `deepseek.com`（含子域），或模型名（去掉 `provider/` 前缀后）以 `deepseek-` 开头时，`responses_body()` 按 DeepSeek 官方兼容表省略 `include`、`store`、`parallel_tool_calls`、`service_tier`、`prompt_cache_key`、`reasoning.summary`，也不发送 `session_id` 头。DeepSeek 的 `reasoning` 条目使用纯文本 `content`（`reasoning_text` 块）而不是 `summary`/`encrypted_content`；回传前会把消息里的 `phase` 与 `output_text` 的 `annotations`/`logprobs` 去掉，只保留 `type`/`text` 文本块。官方地址是 `https://api.deepseek.com`（`POST /responses`，不带 `/v1`），支持 `deepseek-flash` 与 `deepseek-v4-pro`；API 无状态，ShellLoom 每次发送完整 `input` 历史，正好匹配。

## 4. OpenAI Chat Completions（`openai-chat`）

请求：`POST {api_base}/chat/completions`，`Authorization: Bearer <token>`；API 地址以 OpenRouter 域名结尾时还会带上 `x-session-id`。

请求体由 `chat_build_body()` 构造：

- `messages`：`chat_messages_from_canonical()` 生成。系统提示词作为第一条 `system` 消息；`function_call` 规范条目变成助手消息上的 `tool_calls`；`function_call_output` 变成 `role: "tool"` 且带 `tool_call_id`；相邻条目会按需要合并；
- `tools`：转换成 `{"type":"function","function":{...}}` 形状；
- `stream`：默认 true；流式时带 `stream_options: {"include_usage": true}`。如果服务返回 400 且错误提到 `stream_options`，会**自动去掉它重试一次**；
- `parallel_tool_calls`：配置为 `false` 时发送 `parallel_tool_calls: false`（默认 `true` 时省略，避免对不支持该字段的第三方网关造成兼容问题）；
- effort：`chat_effort_fields()` 按 API 主机与模型 slug 映射到各家字段（如 `reasoning_effort`、`thinking`、`enable_thinking` 等）；
- `max_tokens` 或 `max_completion_tokens`：按模型族选择（o1/o3/o4/gpt-5/gpt-6 用后者）；
- `request_extra`：对象里的字段会直接合并进请求体，可用来传厂商特有参数。

推理内容的回传：`chat_expects_reasoning_back()` / `chat_fill_empty_reasoning()` 根据主机与模型判断是否需要回传 `reasoning_content`（DeepSeek、Kimi 等要求思考内容随助手消息回传）；助手条目的 `reasoning_content` 保存在规范 transcript 中。

响应解析（`chat_sse_event` / `chat_consume_json`）：

- 流式：累积 `choices[0].delta.content`、`delta.reasoning_content`、`delta.tool_calls`（按 index 拼接 arguments、补 `call_id`）；等待 `finish_reason` 与最后的 usage 块；
- 非流式：解析 `choices[0].message` 与 `finish_reason`；
- usage：`prompt_tokens`、`completion_tokens`、`prompt_tokens_details.cached_tokens`（或 `prompt_cache_hit_tokens`）、`completion_tokens_details.reasoning_tokens`；若带 `cost` 字段（OpenRouter 风格）则记入 `reported_cost`。

## 5. Anthropic Messages（`anthropic`）

请求：`POST {api_base}/v1/messages`，头为 `x-api-key: <token>` 与 `anthropic-version: 2023-06-01`。没有 key 时在发请求前就返回 401 认证错误。

请求体由 `anth_build_body()` 构造：

- `model`；
- `max_tokens`：`max_output_tokens`（大于 0）否则旧模型 64000、新模型 128000；
- `system`：展开后的系统提示词；
- `messages`：规范条目转成用户/助手消息；工具调用变成 `tool_use` 块，工具结果变成 `tool_result` 块，图片变成 Anthropic 的 image block；
- `tools`：用 `input_schema` 包装参数；
- `parallel_tool_calls`：配置为 `false` 时发送 `tool_choice: {"type": "auto", "disable_parallel_tool_use": true}`；默认 `true` 时省略；
- `cache_control`：顶层发送 `{"type":"ephemeral"}`（工具自动缓存），并在最近最多 3 条 user/assistant 消息的最后一个内容块上加显式断点；工具带 `eager_input_streaming: true`；
- thinking/effort：非旧模型（如 Claude Opus 5.5 / Sonnet 5 / Haiku 5.5）发送 `thinking: {"type":"adaptive"}`（有 `reasoning_summary` 时加 `display: "summarized"`）与 `output_config: {"effort": <reasoning_effort>}`；`effort: none/off` 发送 `thinking: {"type":"disabled"}`，`persistent` 回退为 `high`；旧 4.x 模型不发送 adaptive thinking/output_config；
- `stream`：默认 true。

模型返回的 thinking / redacted_thinking 块保存在规范条目的 `anthropic_thinking` 字段里，并在后续请求中回传。若上次响应含工具调用且命中缓存，长命令运行期间会按 `cache_keepalive_s`（需 0 < s < 300，默认 240）发送相同请求体 + `max_tokens: 0` 刷新缓存，次数受 `cache_keepalive_max`（默认 200）限制；刷新用量计入 token/费用并记录 `cache_keepalive` journal，缓存未命中或刷新失败后停止当前命令的刷新。

响应解析（`anth_sse_event` / `anth_consume`）：

- 事件：`message_start`（usage）、`content_block_start`、`content_block_delta`（`text_delta`、`thinking_delta`、`input_json_delta`、`signature_delta`）、`content_block_stop`、`message_delta`（stop_reason 与 usage）、`message_stop`；流缺少 stop_reason 视为中断；
- 块按 index 排序后复用同一套解析，工具调用得到规范化 ID（`anth_id_valid` / `IdMap`），并转回规范的 `function_call` 条目；
- 思考文本保存在 `reasoning_text`，同时生成带 `anthropic_thinking` 的规范 `reasoning` 条目；
- usage：`input_tokens`、`cache_read_input_tokens`、`cache_creation_input_tokens`、`output_tokens`。

## 6. 流式与非流式

- 新建会话固定把 `stream` 设为 true；会话 `config.json` 中可改成 false 使用一次性 JSON 响应（假服务与测试覆盖了两种路径，真实服务建议保持流式）。
- 含本地路径的用户图片会在发送前冻结到会话 `image-blobs/`（校验 PNG/JPEG/GIF/WebP、路径范围与 `image_max_bytes`），transcript 保存短引用 `shellloom-image:<sha256>`，实际请求时再展开为 data URL；fork 会连同 blob 复制。
- 流式请求的空闲超时由 `stream_idle_timeout_ms` 控制（默认 300000ms）；HTTP 层把每个数据块交给 SSE 解析器，解析器缓冲不完整的行并逐行分发 `event:` / `data:`。
- 流提前结束、没有终止标记或流内 `error` 事件会被标记为 `interrupted` / `stream_failure`，交给上层决定是否重试。

## 7. 重试与错误分类（`run_turn` + `call_model`）

重试上限：`request_max_retries`（默认 4）与 `stream_max_retries`（默认 5）；网络/流中断类错误使用两者中的较大值，HTTP 5xx 使用 `request_max_retries`。

| 情况 | 是否重试 |
|---|---|
| 连接失败/网络错误/流提前中断/流内失败（非致命码） | 是；网络错误默认无界重试（`unbounded_connection_retries`），其余直到上限 |
| 408、409 | 是，直到上限 |
| 429 | 仅当错误码是限流类（如 `rate_limit_exceeded`/`rate_limit_error`）或带 `Retry-After` 时重试 |
| 5xx | 是，直到 `request_max_retries` |
| 400/401/403/404 等、不可重试错误码（`invalid_api_key`、`insufficient_quota`、`usage_limit_reached`、`model_not_found` 等） | 否（例外：可由上层做编辑回退/配对修复/剥离后重试） |
| 上下文溢出、413、图片输入错误 | 不重试；可能触发对应恢复动作或结束 |
| 分类器拒绝（`refused`） | 整轮丢弃，不重试 |

等待时间：优先 `Retry-After`；否则指数退避 `0.2s × 2^attempt`，带 0.9–1.1 抖动（上限指数 6）。测试用 `SHELLLOOM_RETRY_BASE_MS=2` 把基数降到 2ms。可选 `retry_budget_s` 限制单次模型调用累计等待时间。

网络错误（连接失败、超时、空响应等）在 `unbounded_connection_retries` 为 true（默认）时不受重试次数上限约束，会一直退避重试直到取消；设为 false 时与其它可重试错误一样受上述上限约束。`retry_budget_s` 仍然是对累计等待时间（不含请求耗时）的额外上限。无界重试在 journal 中记录 `"unbounded": true` 与 `"max_attempts": 0`。

## 8. 恢复动作（在 `run_turn` 中）

| 触发 | 动作 |
|---|---|
| 带编辑的请求被 API 判为非法 | 回退 `.state/transcript.last_good.json`，追加说明，`journal` 记 `transcript_revert`，重试 |
| 400 提示缺少/不匹配工具结果 | `agent_repair_tool_pairs()` 补齐 `NO_RESULT` 结果后重试 |
| 400/422/流内错误提到图片 | `provider_strip_images()` 移除所有图片并替换为说明文本，重试 |
| 400 提到 reasoning/thinking/signature | `provider_strip_reasoning()` 移除推理条目，重试 |
| 空回复且无工具调用（三次） | 前两次等待重试，第三次报错 `error` |
| 回复被截断（`incomplete`） | 不加最终结论，继续下一回合并写入截断提示 |

## 9. 离线观察与练习

1. 运行 `make test`，在 `tests/e2e/fake_server.c` 的 `handle()` 中找到 `basic` 场景，对照 `tests/e2e/run_tests.sh` 的请求断言（如 `POST /v1/responses`、`stream_options`、`session_id:` 头）。
2. 用第 2 章的离线命令分别跑 Chat 与 Anthropic，查看各自的请求日志：

```bash
grep '^POST' /tmp/sl-chat.log
grep '^POST' /tmp/sl-anth.log
grep -o '"stream_options":{[^}]*}' /tmp/sl-chat.log | head -1
```

3. 把一次会话的 `config.json` 里的 `"stream": true` 改成 `false`，并把 `api_base` 指向用 `--json` 启动的假服务（先运行 `./build/tests/fake_server 18774 final_only /tmp/sl-json.log --json &`），再用 `--resume <ID> -p "..."` 续跑，验证非流式 JSON 路径也能完成对话。

练习：在 `chat_effort_fields()` 中找到 DeepSeek 与 OpenAI 模型分别发送哪些推理字段；把 `reasoning_effort` 改成 `low` 后对比请求日志。

下一章：[08 测试与假模型服务](08-testing-with-fake-server.md)
