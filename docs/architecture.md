# ShellLoom 架构说明

> 面向想读懂或修改 ShellLoom 的读者。教程见 [tutorials/README.md](../tutorials/README.md)；本文是速查式参考。

## 1. 设计约束

- **纯 C11**：运行时只依赖 libc/POSIX（含 pthread）与 libcurl；JSON、SHA-256、行编辑、全屏 TUI、SSE 解析、HTTP/JSON-RPC 都在仓库内实现；不引入 Python/Node 运行期依赖。
- **单进程、主循环单线程**：模型流式输出、工具执行、重试都在主线程里完成；取消靠 `SIGINT` 设置全局标志 `sl_cancel`。真实终端运行中插话使用一个临时 stdin 读取线程把文本排入 `Agent` 的线程安全 `inbox`；`web` 为单端口顺序处理请求；`acp` 同步处理请求。
- **唯一基础工具 `bash`**：没有文件编辑、搜索等内置工具，所有操作都由模型通过 `bash -lc` 完成；交互式会话可按 `request_user_input` 配置额外提供结构化提问工具。
- **可编辑的上下文**：`transcript.json` 是唯一的上下文来源，模型或人可以随时改写它，框架在下一次请求前采纳。
- **会话落盘**：每个会话一个目录，包含配置、提示词、transcript、日志与计量状态，进程崩溃后可恢复。

## 2. 目录与依赖方向

```
src/
├── cli/          main.c             命令行入口、子命令、会话选择
├── ui/           repl.c lineedit.c tui.c web.c
│                                    交互循环、管道模式行编辑、全屏 TUI、本机 Web 服务
├── integrations/ acp.c mcp.c        ACP v1 stdio 服务、MCP stdio/HTTP 客户端
├── runtime/      agent.c session.c events.c snapshot.c worktree.c
│                                    智能体循环、工具执行、会话目录与上下文块、JSON 事件流、文件快照、worktree
├── provider/     provider.c         三种模型协议的请求构造、响应解析与格式转换
├── config/       config.c auth.c    会话/全局配置、模型目录、profiles、服务预设占位符、API key/ChatGPT OAuth/Google ADC
├── core/         util.c json.c sha256.c http.c   通用工具、JSON、哈希、HTTP POST（保留响应头）
└── generated/    prompt_text.h default_config_json.h tables.h   内置提示词、默认配置、价格/窗口表（随源码提交）
assets/
└── web/index.html                   Web UI 页面模板
tools/
└── embed.sh                         POSIX sh/awk：把文本资源嵌入 C 头文件
tests/
├── unit/test_unit.c                 单元测试源码
├── e2e/{fake_server.c,run_tests.sh,test_pty.py}
├── fixtures/mcp_stub.sh             端到端夹具
└── README.md
build/                               所有构建产物（.gitignore 忽略）：bin/ obj/ generated/ tests/
```

依赖方向（自上而下，不存在反向依赖）：

```
cli ──► ui ──► runtime ──► provider ──► config ──► core
 │       │       │
 │       └───────┴──► core/util · config · provider
 └──► integrations (acp ──► runtime/config/core；mcp ──► config/core)
```

`session.c` 依赖 `core` 与 `generated`，不依赖 `integrations/`（MCP 服务器列表在会话上下文里直接读取 settings）；`provider.c` 依赖 `config`、`core`（JSON/HTTP）；`agent.c` 依赖 `provider`、`config`、`core`；`ui/tui.c` 依赖 `runtime`/`config`/`repl`/`core`；`ui/web.c` 依赖 `runtime`、`config`、`core`；`integrations/acp.c` 依赖 `runtime`、`config`、`core`；`integrations/mcp.c` 只依赖 `config/core`。Makefile 通过 `-I` 目录把各模块头文件加入包含路径，并用 `tools/embed.sh` 在 `build/generated/` 生成 Web 页面头文件。

### 构建产物管理

- 所有 `.o`/`.d` 在 `build/obj/<模块>/`，主程序在 `build/bin/shellloom`，测试二进制在 `build/tests/`，生成头文件在 `build/generated/`；`make clean` 删除整个 `build/`（并清理旧布局遗留的根目录产物）。
- `assets/web/index.html` 是唯一需要编辑的 Web 页面源文件；`build/generated/web_assets.h` 不提交、每次构建按需生成。
- `src/generated/` 保存随源码提交的、来自上游数据的静态头文件（提示词、默认配置、价格/窗口表）。
- 测试源码与测试运行产物分离：`tests/unit`、`tests/e2e`、`tests/fixtures` 只放源码/脚本，执行 `make test` 后产物只出现在 `build/tests/`。

## 3. 模块职责速查

| 模块 | 关键文件 | 职责 |
|---|---|---|
| CLI | `src/cli/main.c` | 解析参数、`login/logout/status/sessions`（含 `show`）`/worktree`/`mcp`/`acp`/`web`/`update`/`export/trace/skills/stats/gc/models/check/doctor/version` 子命令（`trace --timeline` 时间线、`stats` 延迟/可靠性汇总）；`-p` 无界面、交互、`-c`/`--resume`/`--fork`/`--fork-session`、`--worktree[=BRANCH]`、`--profile`、`--auth`、`--region/--resource/--project`、容器式 `SHELLLOOM_SESSION` |
| TUI | `src/ui/tui.c`、`repl.c`、`lineedit.c` | TTY 下由 `repl_run` 分派到全屏 TUI：差分行渲染、标题栏、可滚动对话区、多行输入、底部状态栏；交替屏幕/raw-mode/SIGWINCH/挂起恢复/Kitty 键盘/SGR 鼠标/OSC 11 背景探测；工作线程执行回合（主线程持续渲染与处理键，回调加锁更新块与统计），`AgentCallbacks.user_input` 把结构化提问转成问题卡片，`tool_output` 实时追加 bash 输出；Markdown 表格/行内样式/语法高亮；模糊过滤的选择器、`/settings`、`keybindings.json` 动作重映射、历史搜索、`Ctrl-F` 搜索面板、gitignore 感知 `@` 补全、steer + follow-up 队列、会话切换（`/resume` `/new` `/fork` `/tree` `/compact` `/reload`）；`repl.c` 保留管道模式、斜杠命令/`!command` 与截图辅助函数供 TUI 复用，`lineedit.c` 用于非 TTY 管道兼容 |
| 运行时 | `src/runtime/agent.c` | 回合循环、transcript 采纳与回退、本地图片冻结、图片/队列消息提交、bash 工具与环境策略（工具输出实时回调 `tool_output`；`remote_env` 时走远程环境客户端）、hooks、进度提醒、预算/停止条件、重试与退避、会话锁、计量与轻量计时（模型/首 token/工具/重试/压缩/回合耗时写入 journal 与 meta）、Persistent reasoning 处理、`next_question` 建议请求、`agent_reopen` 会话切换、`agent_dequeue_steer`、手动压缩 `agent_compact_now` |
| 会话 | `src/runtime/session.c` | 会话 ID/目录、按 cwd/项目目录/前缀查找、分叉与回收站、`session.json` 的 `project`/`worktree` 元数据、上下文块（环境/指令/技能/MCP 服务器说明）、用户/项目命令与内联技能展开、Markdown/HTML 导出 |
| 文件快照 | `src/runtime/snapshot.c` | 会话私有影子 git 仓库 `.state/snapshots.git`、每回合前/后检查点、`snapshots.json`（记录 transcript 条目数、`after` 提交）；`/undo` 恢复并检测回合后外部修改冲突（`--force` 覆盖），`/rewind` 同时裁剪 transcript（依赖系统 git，`snapshots: false` 可关闭） |
| Git worktree | `src/runtime/worktree.c` | 在 `~/.shellloom/worktrees/<repo>/` 创建链接工作树与新分支、校验、合并回主目录（脏工作区拒绝、冲突自动 `merge --abort`）、移除工作树（保留分支） |
| MCP | `src/integrations/mcp.c`、`mcp_oauth.c` | stdio 子进程与 Streamable HTTP 的 JSON-RPC 客户端；`initialize` 握手、`tools/list` 分页、`tools/call`、`resources/list`、`resources/templates/list`、`resources/read`、`prompts/list`、`prompts/get`；HTTP OAuth 元数据发现、动态客户端注册、PKCE loopback 登录、令牌刷新与 `mcp login/logout`；MCP 服务器配置读取与 `mcp` 子命令（会话上下文中的服务器列表由 `session.c` 从 settings 读取注入） |
| 远程环境 | `src/integrations/env.c` | stdio 帧协议客户端与 `shellloom env serve` daemon；`--remote-env CMD` 时 bash 工具在远程环境执行并流式回传输出；支持 exec/stat/read_file/write_file/mkdir/remove/rename |
| ACP | `src/integrations/acp.c` | stdio 换行 JSON-RPC 的 ACP v1 服务：`initialize`、`session/new`/`load`（历史回放）、`session/prompt` 事件流、`session/cancel` 路由、图片/资源块 |
| RPC | `src/integrations/rpc.c` | stdio JSONL RPC 服务：工作线程执行 prompt，主线程处理 `steer`/`follow_up`/`abort`/`clear_queue`/`bash`/状态与模型/会话命令；流式输出 `session`/`agent_start`/`text`/`tool_*`/`usage`/`result`/`agent_end`/`queue_update` 事件，响应带 `rpc_response` 与可选 `id` |
| 评测 | `src/cli/eval.c` | `shellloom eval`：cases × variants × runs 子进程运行 `-p`，支持 expected/contains/not_contains/regex 评分、超时与 JSON 报告 |
| Schema | `src/core/schema.c`、`src/config/validate.c` | JSON Schema 常用关键字校验与 JSON Pointer 错误路径；内置 ShellLoom 设置/会话配置 Schema，`doctor` 报告错误 |
| Web | `src/ui/web.c`、`assets/web/index.html` | 绑定 `127.0.0.1` 的 HTTP 服务与单页 UI：会话列表/新建/详情/删除、SSE 流式提示、`/undo`、profile 保存/切换、模型/effort 切换、`next_question` 建议缓存；页面模板构建时经 `tools/embed.sh` 生成 `build/generated/web_assets.h` |
| 事件流 | `src/runtime/events.c` | `--json` 无界面 JSON Lines 事件（`schema: 1`） |
| 提供方 | `src/provider/provider.c` | 规范条目与 Responses/Anthropic/Chat 之间互转；SSE/JSON 解析；工具 schema、调用、推理块、usage、首 token 耗时、`input_transformations`；Persistent 请求/Vertex Claude 端点；错误分类；call trace |
| 配置 | `src/config/config.c`、`validate.c` | 默认值、settings 与会话配置、信任决定、价格/窗口/effort 查询、gateway 路由、`models.json` 目录缓存与后台自动同步、`model_defaults`/`model_options`、命名 profiles、服务预设占位符 `config_resolve_api_base`；`validate.c` 内置设置/会话配置 JSON Schema |
| 凭据 | `src/config/auth.c` | API key 存储（`0600`）、ChatGPT OAuth PKCE 登录/本地回调/JWT claims 校验/refresh token 轮换、Google ADC `authorized_user` token 刷新、隐藏输入 |
| 核心 | `src/core/*` | 动态字符串、路径/文件/进程工具、UTF-8 安全截断；JSON DOM；SHA-256（hex/raw）；libcurl 封装的 POST/流式回调/取消与响应头保留；`fuzzy.c` 模糊匹配与过滤；`schema.c` JSON Schema 校验 |
| 生成物 | `src/generated/*` | 内置系统提示词、默认配置及 `_doc`、模型价格与上下文窗口表 |

## 4. 一次无界面运行的调用链

```
main()
 ├─ 解析 CLI 参数与覆盖项（--model/--effort/--provider/--api-base/--api-key-env）
 ├─ 读取 ~/.shellloom/config.json（settings_read）
 ├─ config_new_session_json()：合并设置与覆盖项，生成会话 config
 ├─ run_headless_new()
 │   ├─ session_create()：写 prompt.md / config.json / session.json
 │   ├─ agent_credentials_problem()：检查凭据（除非 auth=none 或自定义地址）
 │   ├─ session_context_block()：<environment>、用户/项目 AGENTS.md、技能列表
 │   ├─ 写 task.md（<context> 块 + 任务文本）
 │   └─ agent_run_headless()
 │       └─ 回合循环：
 │           1. agent_load_transcript_if_edited()  采纳外部编辑
 │           2. 预算/停止条件检查（max_turns、max_cost_usd）
 │           3. provider_send()  → 流式/非流式请求 → ModelReply
 │           4. 追加助手文本、推理块、工具调用到 transcript
 │           5. 逐个执行 bash 工具调用（超时、进程组、输出截断）
 │           6. 追加 function_call_output 与状态行，保存 transcript/meta
 │           7. 无工具调用的回复 → done；否则继续下一回合
 └─ 写 log/result.md，打印最终回复（stdout）与过程（stderr）
```

交互模式走 `run_interactive()` → `repl_run()`：TTY 下分派到 `tui_run()`（工作线程调用 `agent_submit_with_images()`，主线程负责渲染/输入/滚动/弹窗/问题卡片；结构化提问经 `AgentCallbacks.user_input` 回调；bash 输出经 `tool_output` 增量推送）；非 TTY 管道模式仍走内置行编辑循环。两者底层复用同一套 `agent_submit()` 循环。TUI 的 `/resume`、`/new`、`/fork` 通过 `agent_reopen()` 在同一 `Agent` 对象上切换会话目录；`/compact` 调用 `agent_compact_now()`。无界面模式加 `--json` 时，`events.c` 通过 `AgentCallbacks`（`session_start`/`model_call`/`delta`/`usage`/`tool_start`/`tool_end`/`context_edit`/`retry`）把同一循环翻译成 stdout 上的 JSON Lines 事件（`schema: 1`），并关闭 stderr 日志。续跑与容器模式在 `agent_start()` 之前挂接事件流，因此 `session` 事件带有 `resumed` 标记和最终生效的模型；无界面运行中的错误（缺少模型、无效 `SHELLLOOM_SESSION`、续跑找不到会话等）也只输出 `result` 事件而不写 stderr（CLI 参数用法错误仍返回 2 并打印到 stderr），启动错误的 `result` 带 `error_code`。

## 5. Transcript 的规范格式

`transcript.json` 统一保存为 OpenAI Responses 风格的规范条目（`{"items": [...]}`），与上游各自保存原生格式的做法不同：

| 条目类型 | 作用 |
|---|---|
| `message`（`user`/`developer`/`assistant`） | 用户消息、harness 状态行/提示、助手文本；内容为 `input_text`/`output_text` 等 part 数组 |
| `function_call` | 工具调用：`call_id`、`name`、`arguments` |
| `function_call_output` | 工具结果：`call_id`、`output` |
| `reasoning` | Responses 推理（OpenAI 为 `summary`/`encrypted_content`，DeepSeek 为纯文本 `content` / `reasoning_text`）；Anthropic 思考块保存在同一类型条目的 `anthropic_thinking` 字段 |
| assistant 的 `reasoning_content` | Chat Completions 推理模型的思考文本（供 DeepSeek/Kimi 等回传） |

发送给 DeepSeek、Anthropic 或 Chat Completions 时，`provider.c` 实时转换（DeepSeek Responses 省略不兼容字段、纯文本 reasoning 回传、工具 ID 规范化、消息合并、thinking 签名回填、`reasoning_content` 回传等），收到回复后再转回规范条目。

## 6. 上下文编辑协议

- 每次模型调用前 `agent_load_transcript_if_edited()` 读取文件并与内存中的 SHA-256 比较；变化即解析 `{"items": [...]}`；本地图片引用经 `image_max_bytes`/路径范围/格式校验后冻结到 `image-blobs/`。随后按 `compaction` 配置检查是否达到阈值，必要时调用当前模型生成摘要并归档原始 transcript。
- 解析失败：保留旧 transcript，并在下一条消息里告诉模型“编辑无法加载”；请求仍可继续。
- 回合中途编辑：当前回合已经产生的尾部条目会被保留（避免丢掉工具调用/结果），若编辑只是在末尾追加图片消息则按“查看图片”处理。
- 每次被 API 接受的 transcript 会保存到 `.state/transcript.last_good.json`。若 API 拒绝带编辑的请求（例如引用了不存在的工具调用），框架回退到这份快照并在上下文中说明原因。
- 编辑采纳、条目数量变化、回退都记录在 `log/journal.jsonl`（`transcript_edit` 等）与 `.state/meta.json` 的计数里。

## 7. 工具执行与计量

- 工具 schema 由 `provider_tools_spec()` 生成，只有一个 `bash`：`command`（必填）、`timeout_s`（1–86400，默认取会话 `bash_timeout_s`，默认 120）。
- 子进程在 `workdir`（新会话默认创建时的当前目录）中执行 `bash -lc <command>`；stdin 为 `/dev/null`，stdout/stderr 合并写入 `log/outputs/tNNN_cK.txt`。
- 超时先 `SIGTERM` 再 `SIGKILL` 整个进程组；`SIGINT` 取消时同样终止模型流与子进程组。
- 返回给模型的输出按字节上限从中间截断到 `tool_output_max_chars`（默认 40000），并附上完整输出文件路径；截断会回退到 UTF-8 字符边界，不会切断多字节字符。完整文件大于 4MB 时保留头尾各 2MB，边界同样对齐 UTF-8。
- 每次模型回复后追加一条 developer 状态行：`[harness] turn N | context X tokens | total in A (cached B) out C | $cost | M min elapsed`（未知价格省略成本）。

## 8. 配置与状态来源

1. 代码内默认值（`config_init_defaults`）；
2. 用户全局设置 `~/.shellloom/config.json`（新建会话时合并）；
3. 会话自己的 `config.json`（交互里 `/model`、`/provider`、`/effort` 会写回）；
4. 命令行覆盖项（新建会话时写入；续跑已有会话时只有 `--model`/`--effort` 立即生效并保存，`--provider`/`--api-base`/`--api-key-env` 不覆盖已有会话配置，沿用 `config.json` 中的值）。

会话状态在 `.state/meta.json`（回合数、token、费用、transcript 哈希、状态，以及 `model_latency_s`/`last_first_token_s`/`tool_time_s`/`tool_failures`/`compactions`/`last_turn_duration_s` 等轻量计时计数），运行过程在 `log/journal.jsonl` 与 `log/harness.log`。`journal.jsonl` 的计时字段只记录元数据（`model_call` 的 `latency_s` 与 `first_token_s`、`model_retry` 的尝试/等待、`tool_result` 的耗时/退出码/字符数、`compaction*` 的耗时、`turn_end`/`finish` 的回合耗时与计数），不采集 prompt 或命令正文到新字段。请求/响应原文与哈希记录在会话目录之外的 `~/.shellloom/trace/<session-id>/`（`requests.jsonl`、`req-NNNN.json`、`resp-NNNN.txt`），上下文编辑也会写入同目录的 `requests.jsonl`；`shellloom trace` 读取这些文件，`trace --timeline` 读取 `journal.jsonl` 渲染只含元数据的可读时间线，`shellloom stats` 聚合模型/工具延迟、重试、工具失败与压缩次数；模型不会把它们当作上下文。

## 9. 扩展点

| 想改什么 | 从哪里入手 |
|---|---|
| 新增子命令/参数 | `src/cli/main.c`（`print_help`、`main` 参数解析），必要时在 `src/config/config.c` 增加配置字段 |
| 新增交互斜杠命令 | 管道模式：`src/ui/repl.c` 的 `repl_slash`；TUI：`src/ui/tui.c` 的 `tui_handle_slash`（内置命令表 `TUI_COMMANDS` 与补全提示同步更新） |
| 调整工具描述或循环 | `src/provider/provider.c` 的 `provider_tools_spec`，`src/runtime/agent.c` |
| 新协议适配 | `src/provider/provider.c` 新增 `*_send` 及请求/响应转换，在 `provider_send` 分派，并更新 `provider_valid_name` 与配置默认值 |
| MCP / ACP 集成 | `src/integrations/mcp.c`、`src/integrations/acp.c`；Makefile 会自动发现 `src/*/*.c`，必要时更新测试排除列表 |
| Web UI | 编辑 `assets/web/index.html`；构建时由 `tools/embed.sh` 生成 `build/generated/web_assets.h` |
| 价格/上下文窗口 | 重新生成 `src/generated/tables.h`，或会话 config 的 `pricing_per_token` 覆盖 |
| 测试场景 | `tests/e2e/fake_server.c` 增加 scenario，`tests/e2e/run_tests.sh` 增加断言；夹具放 `tests/fixtures/` |

## 10. 已知边界

ShellLoom **没有沙箱**：模型执行的命令拥有当前用户的全部权限。当前开发重点是终端 TUI；Web/桌面、Copilot provider、Google ADC 及其关联能力放到以后开发，现有实现保留但不再扩展。其他已知差异（WebSocket 实时 steer、原生 Windows、MCP 持久守护、MCP OAuth 持久守护等）见根 [README.md](../README.md)。
