# ShellLoom

> **用一个 shell、一份可编辑的记忆和一块计量表，把其余决定留给模型。**
>
> ShellLoom 是 [microsoft/FreeHand](https://github.com/microsoft/FreeHand) 核心智能体运行框架的**纯 C11 重写**：只保留一个 `bash` 工具、约 200 词的系统提示词、由模型自行编辑的 `transcript.json`、严格的状态行计量，以及完整的流式模型协议支持。运行时不需要 Python、Node 或任何解释器。

**推荐项目名称：`ShellLoom`（命令 `shellloom`）**。完整的命名评估、候选对比与查重记录见 [docs/naming.md](docs/naming.md)。

## 教程

仓库自带一套从入门到实现剖析的中文教程，所有示例都可以用本地假模型服务离线运行：

- [教程导览](tutorials/README.md) — 10 章：构建与首次运行、提供方、交互、会话与 transcript、bash 工具与上下文、架构走读、三种协议、测试、扩展练习、安全与排障
- [离线快速开始示例](tutorials/examples/01-offline-quickstart.sh) — 不需要真实 API key 即可跑通完整工具循环
- [架构说明](docs/architecture.md) · [测试与假模型服务](docs/testing.md)

```bash
make tutorial-check   # 运行教程中的两个离线示例
```

---

## 特性速览

- **纯 C11 实现**：约 10,000 行 C；运行期只依赖 libc/POSIX 与 libcurl（HTTPS + SSE）。JSON 解析/序列化、SHA-256、行编辑器、SSE 解析均为自带实现。
- **和上游一致的核心哲学**：
  - 唯一基础工具 `bash`：`bash -lc` 在 `workdir` 中运行，模型按调用传 `timeout_s`，超时杀整个进程组；交互式会话可按 `request_user_input` 开关额外提供结构化提问工具；
  - 系统提示词与上游 `prompt.md` 一致（含 `{transcript_path}` / `{image_part}` 展开）；
  - 每轮后追加状态行：`[harness] turn N | context X tokens | total in A (cached B) out C | $cost | M min elapsed`；
  - 模型可以直接编辑 `$SESSION/transcript.json`（删除、缩写、重排、追加内容）；框架用 SHA-256 检测文件变化，在下一次请求前采纳，并在 API 拒绝该编辑时自动回退到上次被接受的 transcript。
- **三家模型协议**：`openai-responses`（含 DeepSeek Responses API 兼容）、`anthropic`（Messages API）、`openai-chat`（Chat Completions，兼容 Kimi / GLM / MiniMax / Qwen / OpenRouter / Groq / Mistral 等，也保留 DeepSeek Chat 兼容）。支持 SSE 流式与非流式 JSON、工具调用、推理/思考块往返、provider 专属字段映射与重试。
- **计量表**：内置 53 个模型的价格表（含长上下文阶梯价）与 62 个模型的上下文窗口表；统计输入/缓存/缓存写/输出/推理 token 与费用，支持 `max_turns`、`max_cost_usd`。
- **健壮性**：
  - 429 / 408 / 409 / 5xx / 流中断 / 网络失败 / 空回复 / 流内 `error` 事件的重试与退避；
  - 崩溃恢复：未配对的 `function_call` 自动补 `NO_RESULT` 结果；
  - 分类器拒绝：整轮丢弃且不重试；
  - 图片被拒 / 推理块被拒：自动剥离后继续；
  - 本地图片冻结到会话 `image-blobs/`，校验 PNG/JPEG/GIF/WebP、路径范围与 `image_max_bytes`；
  - `shell_environment_policy` 子进程环境过滤（inherit/exclude/include_only/set）；
  - 可选 `compaction` 滚动摘要（threshold/reserve/keep_recent/model_overrides），以及关闭时接近窗口/overflow 的兜底摘要与归档；
  - 用户级生命周期 hooks（`on_session_start` / `on_session_end` / `pre_bash` / `post_bash` / `post_turn`）；
  - `progress_updates` 提示词与静默提醒；
  - 同一会话的跨进程锁（`flock`）；
  - `SIGINT` 终止模型流与子进程组，收尾 transcript 并返回 130。
- **调用追踪与轻量计时**：模型请求体与响应体记录在 `~/.shellloom/trace/<session-id>/`（会话目录之外，模型不可见），支持 `shellloom trace [ID] [--request N] [-o FILE] [--verify] [--timeline]`；`--timeline` 从 `log/journal.jsonl` 渲染可读时间线。`journal.jsonl` 记录 `model_call`（总耗时 `latency_s`、首 token `first_token_s`、token/状态）、`model_retry`（尝试次数、等待时间、原因/状态码）、`tool_result`（耗时、退出码、超时、字符数）、`compaction*`（耗时与 token 变化）、`turn_end`/`finish`（回合耗时与计数）等元数据，不含命令正文或 prompt 内容；`.state/meta.json` 累计 `model_latency_s`/`last_first_token_s`/`tool_time_s`/`tool_failures`/`compactions` 等字段。
- **会话与导出**：完整保留上游布局（`prompt.md`、`config.json`、`task.md`、`transcript.json`、`log/journal.jsonl`、`log/harness.log`、`log/outputs/`、`log/result.md`、`.state/meta.json`、`.state/transcript.last_good.json`），支持 `sessions` 列表/导出 Markdown 或 HTML/删除、`-c` 续跑、`--resume`、`--fork`。
- **Git worktree 会话**：`--worktree[=BRANCH]` 在新的交互或无界面会话中创建 `~/.shellloom/worktrees/<repo>/` 下的链接工作树与新分支（缺省分支名 `shellloom-<时间>-<随机>`），会话记录 `project` 与 `worktree` 元数据并按项目目录查找；`shellloom worktree merge [ID]` 或交互 `/worktree merge` 把已提交分支合并回主目录（脏工作区拒绝、冲突自动 abort），`worktree remove [ID] [--force]` 移除工作树并保留分支。
- **Web UI（仅本机）**：`shellloom web [--port N] [--no-open] [--json]` 在 `127.0.0.1` 提供单页浏览器界面：会话列表/新建、流式文本与工具卡片（SSE）、文件 `/undo`、删除会话、连接 profile 保存/切换、`next_question` 后续问题建议；复用同一套 Agent 与会话目录，不引入 Node/Electron。
- **MCP 与 ACP**：`shellloom mcp` 管理 `~/.shellloom/config.json` 中的 `mcp_servers`（stdio 子进程与 Streamable HTTP），提供 `list/add/remove/tools/call/resources/read-resource/prompts/get-prompt` 并将服务器列表注入上下文，模型通过 bash 调用 `shellloom mcp tools/call`；HTTP MCP 服务器支持 OAuth：`mcp login NAME [--no-browser]` 自动完成 RFC 9728 资源元数据发现、RFC 8414 授权服务器元数据、RFC 7591 动态客户端注册、授权码 + PKCE + loopback 回调与令牌刷新（`mcp-oauth.json` 权限 0600），`mcp logout NAME` 清除令牌，遇到 401 时自动用保存的/刷新的令牌重试，未登录且未关闭 `SHELLLOOM_MCP_AUTOLOGIN` 时会自动发起登录；`mcp add` 支持 `--scope`/`--client-id`/`--client-secret`。`shellloom acp` 提供 stdio 换行分隔 JSON-RPC 的 ACP v1（`initialize`/`session/new`/`session/load`/`session/prompt`/`session/cancel`，支持文本、资源链接与图片块）。
- **远程执行环境**：`shellloom env serve` 通过 stdio 帧协议（magic `SLEV`，请求/响应/事件/hello，支持 exec 流式输出与 stat/read_file/write_file/mkdir/remove/rename）提供远程执行 daemon；配置/CLI `--remote-env "CMD"`（例如 `shellloom env serve` 或 `ssh host shellloom env serve`）后，`bash` 工具命令在远程环境执行并流式回传输出，会话与日志仍保存在本地。
- **RPC JSONL 模式**：`shellloom rpc` 在 stdio 上按行收发 JSON 命令与事件流。命令覆盖 `prompt`（运行中支持 `streamingBehavior: steer|follow_up`）、`steer`、`follow_up`、`abort`、`clear_queue`、`bash`、`get_state`、`get_messages`、`get_last_assistant_text`、`get_session_stats`、`get_available_models`、`set_model`、`set_thinking_level`、`cycle_thinking_level`、`get_available_thinking_levels`、`new_session`、`switch_session`、`fork_session`/`clone_session`、`set_session_name`、`compact`、`set_auto_compaction`、`set_auto_retry`、`export_html`、`get_commands`；事件类型包括 `session`/`agent_start`/`user`/`model_call`/`text`/`reasoning`/`tool_start`/`tool_end`/`tool_output`/`usage`/`retry`/`context_edit`/`compaction_*`/`result`/`agent_end`/`queue_update`。响应统一为 `{"type":"rpc_response","id":...,"command":"...","success":bool,...}`。
- **配置校验、诊断与服务命令**：`doctor` 使用内置 JSON Schema（draft-7/2020-12 常用关键字、JSON Pointer 错误路径）校验全局设置并报告出错路径；`auth check [--provider P] [--json] [--credentials]`（ready/not_ready/invalid 与退出码 0/1/2）、`auth print-api-key`、`auth print-bearer-token`；`models [SEARCH] [--json]` 支持模糊筛选与 JSON 目录输出（价格、长上下文阶梯价、上下文窗口）；`eval --suite FILE [--runs N] [--out FILE] [--cwd DIR] [--case NAME]` 运行 cases × variants × runs 评测套件，支持 `expected`、`expect_contains`、`expect_not_contains`、`expect_regex` 评分并输出 JSON 报告。
- **登录方式**：ChatGPT OAuth（浏览器 PKCE + 本地回调 + token 刷新，`shellloom login chatgpt`）、Google Cloud ADC `authorized_user` 凭证（`shellloom login vertex` / `vertex-claude` 与 `auth: "google"`；Vertex Chat 与 Claude 端点）、Bedrock/Azure 服务预设与 `{region}`/`{resource}`/`{project}` 占位符展开、API key 服务预设。
- **运行中插话（steer）**：真实终端在回合运行期间键入新消息，会排队并在下一个模型步骤前作为用户消息插入当前对话（`[steer] queued` 提示）；Web UI 后续问题建议使用独立的 `next_question` 请求并缓存于会话 `.state/suggestion.json`（不计入主对话统计）。
- **Persistent reasoning**：`--effort persistent` / `/effort persistent`（`gpt-6.3-astra` + Responses）发送 `reasoning.experimental.persistent`、托管 `clock` 工具并保留 `reasoning_deadline`/`clock_*` timing 条目，过期或拒绝时不重试；需无 gateway 的 Responses 连接。
- **无界面 JSON 事件流**：`shellloom --json -p ...`（或配合 `SHELLLOOM_SESSION`）在 stdout 逐行输出与上游对齐的 JSON 事件（`schema: 1`；`session`、`model_call`、`text` / `reasoning`、`tool_start`、`tool_end`、`context_edit`、`usage`、`retry`、`result`），适合脚本与外部 UI 消费；该模式下 stderr 不输出人类可读日志，无界面运行失败也会以 `result` 事件结束（启动错误带 `error_code`）。
- **上下文块**：环境信息、用户级 `~/.shellloom/AGENTS.md`、项目级 `AGENTS.md`/`CLAUDE.md`（带信任机制）、技能列表（`~/.agents/skills`、`~/.shellloom/skills`、项目技能目录）。
- **全屏 TUI 交互界面**：真实终端下提供标题栏、可滚动对话区、多行输入区与底部状态栏（模型、provider、effort、上下文、费用、回合、运行阶段/计时与排队计数）。支持差分屏幕刷新（只重写变化的行）、流式文本/推理、Markdown 表格/行内样式/代码块与语法高亮、工具输出折叠与 `Ctrl-O` 展开、bash 运行中输出实时显示、运行中排队插话（steer）与 follow-up 队列（Alt-Enter 排队、Alt-Up 取回输入框）、`/` 命令与 gitignore 感知的 `@` 文件补全（支持 `@"带空格路径"` 与目录继续补全）、模糊过滤的模型/effort/profile/会话选择器、结构化提问卡片、历史持久化、`Ctrl-R` 历史搜索、`Ctrl-F` 搜索面板（匹配计数/预览/上/下一个/高亮）、`PgUp/PgDn` 滚动、`Alt-↑/↓` 消息跳转、`Ctrl-G` 外部编辑器、`Ctrl-Z` 挂起、`Ctrl-L` 重绘、Kitty 键盘协议（Shift+Enter 等）、SGR 鼠标滚轮/点击、OSC 11 背景色自动主题、`/settings` 设置菜单、`~/.shellloom/keybindings.json` 自定义快捷键、窗口缩放重排；斜杠命令含 `/help` `/keys` `/model` `/effort` `/profile` `/provider` `/resume` `/new` `/fork` `/clone` `/tree` `/compact` `/reload` `/settings` `/theme` `/thinking` `/context` `/undo` `/rewind` `/diff` `/copy` `/rename` `/skills` `/mcp` `/worktree` `/export` `/cost` `/status` `/quit`。非 TTY 管道模式仍使用行编辑器流程。

---

## 构建

依赖：C11 编译器、`make`、libcurl 开发头文件（macOS 使用系统 SDK；Debian/Ubuntu 为 `libcurl4-openssl-dev`）、`pkg-config`（可选）。

```bash
make                    # 构建 build/bin/shellloom（所有产物都在 build/ 下）
make test               # 单元测试 + 使用假模型服务的端到端测试
make test-unit          # 只跑单元测试（build/tests/test_unit）
make test-e2e           # 只跑端到端测试（tests/e2e/run_tests.sh）
make tutorial-check     # 运行教程里的离线示例
make install            # 可选：安装到 $(PREFIX)/bin/shellloom（默认 /usr/local/bin）
make clean              # 删除 build/、build-asan/ 及旧布局遗留产物
make asan               # 使用 AddressSanitizer + UBSan 构建并运行测试（独立 build-asan/ 目录）
```

构建产物布局（全部在 `build/` 下，已被 `.gitignore` 忽略，不会写入 `src/` 或 `tests/`）：

```text
build/
  bin/shellloom             主程序
  obj/<模块>/*.o, *.d       目标文件与依赖
  generated/web_assets.h    由 assets/web/index.html + tools/embed.sh 生成的嵌入式页面
  tests/fake_server         假模型服务
  tests/test_unit           单元测试
```

默认使用 `cc` 与 `pkg-config --cflags --libs libcurl`。也可以显式指定：

```bash
make CC=clang
make CC=gcc
```

目标平台：macOS 与 Linux（POSIX）。本实现未针对原生 Windows 构建（依赖 `fork`/`flock`/`termios`/POSIX 信号与 pthread）。

---

## 快速开始

### 1. 保存 API key

> 未执行 `make install` 时，用 `./build/bin/shellloom` 代替下文示例中的 `shellloom`。

```bash
shellloom login openai --default      # 或 anthropic / deepseek / kimi / openrouter / gemini ...
# 也可以只设环境变量：OPENAI_API_KEY / ANTHROPIC_API_KEY / ...
```

密钥保存在 `~/.shellloom/auth.json`（权限 `0600`），不会写入日志或 transcript。内置 `deepseek` 预设使用官方 Responses API（`https://api.deepseek.com`，`deepseek-flash` / `deepseek-v4-pro`）。也支持自定义服务：

```bash
# 仍想走 Chat Completions 的 DeepSeek：
shellloom --provider openai-chat --api-base https://api.deepseek.com/v1 \
  --api-key-env DEEPSEEK_API_KEY --model deepseek-v4-pro
```

### 2. 无界面运行

```bash
shellloom -p "fix the failing test"      # 过程输出到 stderr，最终总结输出到 stdout
shellloom --json -p "fix the failing test"  # stdout 输出 JSON Lines 事件流
shellloom -p - < task.txt                # 从标准输入读取任务
shellloom -c -p "now add a test"         # 继续当前目录的最近会话
```

### JSON 事件流

在无界面模式（`-p` 或 `SHELLLOOM_SESSION`）加 `--json` 时，stdout 每一行是一个完整的 JSON 对象，事件形状与上游 `schema: 1` 对齐，涵盖会话信息、回合开始、流式文本/推理、上下文编辑、用量、工具调用/结果、重试以及最终结果。常见事件形状：

```json
{"type":"session","schema":1,"id":"20270101-073000-abc123","path":"...","version":"0.1.0","resumed":false,"model":"...","provider":"openai-responses","interactive":false}
{"type":"model_call","turn":1}
{"type":"text","delta":"I will create the file."}
{"type":"reasoning","delta":"..."}
{"type":"usage","turn":1,"context_tokens":100,"input_tokens":100,"cached_tokens":20,"cache_write_tokens":0,"output_tokens":15,"reasoning_tokens":0,"cost_usd":0,"cost_known":false}
{"type":"tool_start","name":"bash","args":{"command":"echo hello"},"output_path":".../log/outputs/t001_c1.txt"}
{"type":"tool_end","name":"bash","result":"hello\n[exit 0, 0.0s]"}
{"type":"context_edit","when":"mid-turn","items_before":3,"items_after":4}
{"type":"retry","reason":"...","wait_s":0.2,"attempt":1,"max_attempts":4}
{"type":"result","status":"done","summary":"All done.","session":"...","model":"...","usage":{"model_calls":2,"tool_calls":1,"input_tokens":250,"cached_tokens":50,"cache_write_tokens":0,"output_tokens":35,"cost_usd":0}}
```

`result` 始终是最后一条事件（包括失败与提前退出的情况），其中 `status` / `summary` 与进程退出码对应；启动失败时还会带 `error_code`（如 `empty_task`、`credentials`、`missing_model`、`invalid_session`、`session_not_found`、`session_not_unique`）。无界面运行中的错误（认证失败、缺少模型、无效 `SHELLLOOM_SESSION`、续跑找不到会话等）同样只输出 `result` 事件，stderr 保持为空；命令行参数用法错误与在交互模式下使用 `--json` 仍按普通 CLI 错误打印到 stderr 并返回 2，不产生 JSON 事件。交互模式不接受 `--json`。

续跑已有会话（`-c` / `--resume` / `--fork` 选中会话时）会沿用会话 `config.json` 中保存的 `provider`、`api_base` 与 `api_key_env`；命令行只有 `--model` 和 `--effort` 会在续跑时覆盖并写回会话配置。需要切换协议或地址时，请在交互里用 `/provider`，或直接编辑该会话的 `config.json`。

### 3. 交互运行

```bash
cd your/project
shellloom                                # 新会话；首次遇到 AGENTS.md 会询问是否信任
shellloom "first message"                # 带首条消息启动
shellloom -c                             # 继续当前目录最近的交互会话
shellloom --resume 20270101-0730         # 按会话 ID 前缀恢复
shellloom --resume --fork                # 在会话副本里继续
shellloom --worktree=feature-search      # 在独立 git worktree 与新分支中启动新会话（需要 git）
shellloom --worktree -p "run the tests"  # 缺省自动生成分支名的无界面会话
shellloom --effort persistent --model gpt-6.3-astra   # Persistent reasoning（Responses）
shellloom web                             # 在 127.0.0.1 启动浏览器界面（--port N / --no-open / --json）
shellloom acp                             # 为编辑器提供 ACP v1 stdio 服务
```

登录、MCP 与更新：

```bash
shellloom login chatgpt                   # 浏览器 OAuth 登录 ChatGPT（--no-browser / --port N）
shellloom login vertex --project my-proj --default   # Google ADC（gcloud auth application-default login）
shellloom login bedrock --region us-west-2
shellloom mcp add files -- npx -y @modelcontextprotocol/server-filesystem .
shellloom mcp list && shellloom mcp tools files
shellloom mcp login docs              # HTTP MCP 服务器 OAuth 登录
shellloom env serve                   # 远程执行环境 daemon（配合 --remote-env 使用）
shellloom update                          # 在源码检出目录 git pull --ff-only 后 make
```

worktree 会话的 `session.json` 会记录原项目目录（`project`）与分支（`worktree.branch`），主目录用 `-c`/`sessions` 也能找到；把提交后的分支合并回主目录：

```bash
shellloom worktree merge <ID>            # 或交互会话中的 /worktree merge
shellloom worktree remove <ID> [--force] # 移除工作树，保留分支
```

### 4. 其他命令

```bash
shellloom status
shellloom sessions [--all]
shellloom sessions export <ID> [--html] [-o FILE]
shellloom sessions delete <ID>            # 移入 ~/.shellloom/sessions/.trash
shellloom worktree merge [ID]             # 把会话的 worktree 分支合并回主目录当前分支
shellloom worktree remove [ID] [--force]  # 移除链接工作树（保留分支）
shellloom mcp [list]                      # MCP 服务器：add/remove/tools/call/resources/read-resource/prompts/get-prompt
shellloom acp                             # ACP v1 编辑器集成
shellloom web [--port N] [--no-open] [--json]  # 本机浏览器界面
shellloom trace [ID] [--request N]        # 查看请求摘要或导出第 N 个请求；--verify 校验请求体哈希；--timeline 渲染时间线
shellloom skills                          # 列出当前目录可见的技能及来源
shellloom stats [--days N] [--by-model]   # 汇总 token / 费用、模型/工具延迟、重试/失败/压缩指标
shellloom gc [--days N] [--dry-run]       # 清理旧 trash 与无主 trace
shellloom models [SEARCH] [--provider NAME] [--json]  # 默认模型、内置目录、搜索与缓存状态
shellloom models --sync [--catalog-url URL]  # 拉取 models.dev 目录到 ~/.shellloom/models.json
shellloom check [--provider P] --api-base URL --api-key-env VAR --model M  # 真实小回合自检
shellloom auth check [--provider P] [--json] [--credentials]  # 凭据就绪检查
shellloom auth print-api-key --provider P
shellloom eval --suite suite.json [--runs N] [--out report.json]
shellloom rpc                      # JSON Lines RPC over stdio
shellloom env serve                # remote execution daemon
shellloom doctor
shellloom version
```

### 容器式会话目录（无 CLI 会话管理）

设置 `SHELLLOOM_SESSION=/path/to/session` 且不带任务参数运行 `shellloom` 时，它直接使用该目录下的 `prompt.md`、`config.json`、`task.md` 运行一次无界面回合，适合复制进任务容器：

```bash
SHELLLOOM_SESSION=/freehand shellloom
```

目标目录必须已经存在，且至少包含 `config.json` 与 `task.md`（`prompt.md` 缺失时会写入默认提示词）。若目录或必需文件缺失，ShellLoom 会立即报错退出，不会创建新目录或发起网络请求；加 `--json` 时错误通过 `result` 事件返回且 stderr 保持为空。

---

## 会话目录布局

```
~/.shellloom/sessions/<YYYYMMDD-HHMMSS>-<6hex>/
  prompt.md                     系统提示词（保留 {transcript_path} / {image_part} 占位符）
  config.json                   会话配置（含 _doc 说明；可手工编辑）
  task.md                       无界面模式的任务（上下文块 + 用户文本）
  transcript.json               {"items": [...]} —— 模型可以编辑
  image-blobs/<sha256>          冻结的本地图片（transcript 用 shellloom-image:<hex> 引用）
  session.json                  id / cwd / created / interactive / title
  log/
    journal.jsonl               每次调用、用户消息、助手文本、工具、编辑、拒绝、中断、结束
    harness.log                 人类可读的日志
    outputs/tNNN_cK.txt         每次 bash 调用的完整输出
    result.md                   无界面回合的结果
  .state/
    meta.json                   计数器、token、费用、transcript 哈希、状态
    transcript.last_good.json   最近一次被 API 接受的 transcript
    lock                        跨进程会话锁
```

### `transcript.json` 的规范格式（与上游的差异）

上游按 provider 保存 **各自原生格式** 的 transcript；ShellLoom 为了在纯 C 中保持一条可靠的代码路径，把 `transcript.json` 统一保存为 **OpenAI Responses 风格的规范条目**：

| 规范条目 | 作用 |
|---|---|
| `{"type":"message","role":"user","content":[{"type":"input_text","text":"..."}]}` | 用户消息（可含 `input_image`） |
| `{"type":"message","role":"developer","content":[{"type":"input_text","text":"..."}]}` | harness 提示 / 状态行 / 中断说明 |
| `{"type":"message","role":"assistant","id":...,"content":[{"type":"output_text","text":"..."}]}` | 助手文本 |
| `{"type":"function_call","id":...,"call_id":"...","name":"bash","arguments":"{...}"}` | 工具调用 |
| `{"type":"function_call_output","call_id":"...","output":"..."}` | 工具结果 |
| `{"type":"reasoning","id":...,"summary":[...],"encrypted_content":"..."}` | Responses 推理：OpenAI 使用 `summary`/`encrypted_content`，DeepSeek 使用纯文本 `content`（`reasoning_text` 块）；Anthropic 的思考块保存在同一类型条目的 `anthropic_thinking` 字段中 |
| assistant 消息的 `reasoning_content` 字段 | Chat Completions 推理模型的思考内容（可回传给 DeepSeek/Kimi 等要求的服务） |

发送给 DeepSeek、Anthropic 或 Chat 时实时转换（省略 DeepSeek Responses 不支持的字段、工具 ID 规范化、消息合并、thinking 签名回填、`reasoning_content` 回传等），收到回复后再转换回规范条目。这意味着：**`transcript.json` 始终是唯一可编辑的上下文来源**，模型删改任何条目都会在下次请求中生效；但手工构造非 Responses 原生的条目时，需要遵循以上规范形状。上游的 `freehand` 会话目录**不能**直接当作 ShellLoom 会话读取。

---

## 与上游 FreeHand 的对照

> **当前开发计划**：优先完善终端 TUI；Web/桌面（Electron、完整工作台）、Copilot provider、Google ADC 及与它们相关的功能放到以后再开发，本版本保持现有实现，不再继续扩展。

### 已实现

| 模块 | 说明 |
|---|---|
| 单 bash 工具 | 工具描述（交互/非交互两种 schema）、`bash -lc`、`workdir`、`timeout_s` 校验（1–86400）、进程组终止、stdout+stderr 合并、`$ cmd` 输出文件前缀、结果尾部 `[exit N, X.Xs]` / `[killed after Ns timeout]` |
| 上下文管理 | SHA-256 检测编辑；中途编辑时保留当前回合尾部；拒绝编辑时回退 `transcript.last_good.json` 并说明原因；token 估算；本地图片冻结与 `image_max_bytes`；图片/推理块被拒后的剥离恢复 |
| 循环与停止条件 | `max_turns`、`max_cost_usd`、`stopped_refusal`、`context_full`、`stopped_usage_limit`、空回复最多重试 3 次、不完整输出（`length`/`max_tokens`）继续 |
| 上下文压缩 | 可选滚动摘要 `compaction`（阈值、reserve、keep_recent、model_overrides）；关闭时在窗口边缘或 overflow 错误时做一次兜底摘要，原始 transcript 归档到 `log/outputs/compaction-*.json` |
| 计量 | 53 个模型价格 + 长上下文阶梯价、`pricing_per_token` 覆盖、缓存读/写 token、推理 token、provider 上报费用、状态行格式化 |
| 重试 | 429（含 rate limit code / Retry-After）、408/409、5xx（`request_max_retries`）、流内失败与断流（`stream_max_retries`）、网络失败（默认 `unbounded_connection_retries` 持续重试直到取消）、`retry_budget_s`、可取消退避 |
| 协议 | `openai-responses`、`anthropic`、`openai-chat`；SSE 流式与 JSON 非流式；usage 归一化；加密推理往返与 DeepSeek 纯文本 reasoning 往返；Responses 按 `input_transformations` 裁剪被服务端移除的推理条目；Anthropic adaptive thinking/`output_config.effort`/signature 往返/`cache_control`、最近消息断点与长命令 `cache_keepalive`；Chat `reasoning_content` 互操作与各厂商 effort 字段；Anthropic 工具 ID 归一化；本地图片冻结并在请求时展开 |
| 会话 | 创建/续跑/分叉/ID 前缀匹配/按目录查找/回收站；Markdown 与 HTML 导出；会话锁；崩溃后未配对调用修复；`journal.jsonl` / `meta.json` / `result.md` |
| 调用追踪与计时 | `~/.shellloom/trace/<id>/` 保存每个请求/响应体与哈希、上下文编辑记录；`trace [ID] [--request N] [-o FILE] [--verify] [--timeline]`；journal/meta 记录模型/首 token/工具/重试/压缩/回合耗时与失败计数（仅元数据） |
| 其他子命令 | `sessions show` 查看单个会话详情与计数；`skills` 列出当前目录可见技能；`stats` 汇总最近会话 token/费用、模型/工具延迟、重试、工具失败与压缩次数；`gc` 清理旧 trash 与无主 trace（支持 `--dry-run`）；`models` 列出内置目录并支持 `--sync` 同步 models.dev 的价格、上下文窗口、输出上限与 reasoning effort 元数据；`check` 运行真实小回合自检 |
| 模型选项与拟合 | 新增会话、`--model` 与 `/model` 切换时应用 `model_defaults` 与 `model_options[model]`（上下文窗口、输出上限、图片上限、effort、request_extra、service_tier），并按 `models.json` 中按服务记录的 effort 级别拟合到最近可用档位 |
| 上下文块 | 环境信息、用户级与项目级指令、信任决定、技能目录扫描；无界面模式下未信任项目的提示 |
| CLI 与凭据 | `login`（ChatGPT OAuth / Google ADC / Bedrock/Azure/API-key 预设）/`logout`/`status`/`sessions`/`worktree`/`mcp`/`acp`/`web`/`update`/`export`/`doctor`/`version`/`help`；API key 环境变量 + `auth.json`（`0600`，含 ChatGPT 账号与 refresh token）；`--model/--effort/--provider/--api-base/--api-key-env/--auth/--region/--resource/--project/--profile/--worktree[=BRANCH]`；`--effort persistent` |
| 交互式界面（TUI） | 全屏 Alternate Screen 界面 + 差分行渲染：标题栏、可滚动对话区（流式文本/推理、Markdown 表格/链接/行内样式、代码块语法高亮、`Ctrl-O` 展开工具输出、bash 实时输出）、多行输入区（UTF-8 编辑、Alt-Enter/Ctrl-J/Shift+Enter 换行、bracketed paste、`Ctrl-G`/`Ctrl-X Ctrl-E` 外部编辑器）、底部状态栏（模型/provider/effort/上下文/费用/回合、运行阶段与计时、steer/follow-up 排队计数）。命令/`@` 文件补全（gitignore 感知、引号路径、目录续补全、模糊匹配）、模糊过滤的模型/effort/profile/会话选择器、`/settings` 菜单、`keybindings.json` 动作重映射、`?` 快捷键弹窗、历史持久化 `~/.shellloom/tui_history`、`Ctrl-R` 历史搜索、`Ctrl-F` 搜索面板（计数/预览/上下跳转/高亮）、`PgUp/PgDn` 滚动、`Alt-↑/↓` 排队消息取回/消息跳转、Alt-P 模型、Ctrl-V 剪贴板图片、Ctrl-Z 挂起、Ctrl-L 重绘、Kitty 键盘协议、SGR 鼠标滚轮/点击、OSC 11 背景色自动主题、窗口缩放重排；`/theme` 与 `/thinking` 写入全局设置；结构化提问卡片；steer + follow-up 队列（PTY 验证）；`/resume` `/new` `/fork` `/clone` `/tree` `/compact` `/reload` 等会话管理；Ctrl-C/Esc 中断回合 |
| 提问卡片与运行中插话 | TUI 内 `request_user_input` 以对话区问题卡片呈现：数字键/↑↓/Enter 选择选项、直接输入自由文本、Esc 跳过、Ctrl-C 跳过并中断；回答回传模型并记录在对话区。回合运行期间输入文本会排队到下一模型步骤（`[steer] queued`）；Web UI 暂不支持运行中插话 |
| Web UI | `shellloom web`：仅 `127.0.0.1` 的单页应用（会话列表/新建、SSE 流式回复与工具卡片、文件撤销、删除会话、profile 保存/切换、`next_question` 建议）；无 Node/Electron 依赖 |
| MCP 客户端 | `~/.shellloom/config.json` 的 `mcp_servers`；`mcp list/add/remove/tools/call`；stdio 子进程与 Streamable HTTP（JSON 或 SSE 响应、`Mcp-Session-Id`）；`${VAR}` 环境/header 展开；服务器列表注入首次上下文 |
| ACP 服务 | `shellloom acp` 在 stdio 上提供 ACP v1：`initialize`、`session/new`、`session/load`（回放历史）、`session/prompt`（文本/资源/图片 SSE 事件流）、`session/cancel` 路由；stdout 仅协议、stderr 诊断 |
| Persistent reasoning | `reasoning_effort: "persistent"`（`gpt-6.3-astra`、无 gateway Responses）：`reasoning.experimental.persistent`、`{type:"clock"}` 工具、timing 条目保留与重放、incomplete/HTTP 过期不重试；`/effort persistent` 与 `--effort persistent` |
| 后续问题建议 | `next_question: true` 时 Web UI 可在回合结束后请求一次独立建议（低 effort、无 tools、15s 超时，不计入主对话统计），按回合缓存于 `.state/suggestion.json`；点击建议填入输入框 |
| 连接 Profiles | `~/.shellloom/config.json` 的 `profiles` 对象与 `active_profile`；`--profile NAME` 用于新会话/续跑；交互 `/profile` 列表、`/profile NAME`/`use NAME` 切换、`/profile save NAME` 保存；Web UI 可保存/切换 profile；列表支持 Tab 补全；profile 中的 `api_base` 支持 `{region}/{resource}/{project}` 占位符 |
| 文件快照与回退 | 每回合前用会话私有影子 git 仓库（`.state/snapshots.git`）记录工作目录检查点，回合结束再记录“之后”状态；`snapshots.json` 保存最多 100 个检查点（含 transcript 条目数与 after 提交）；`/undo` 恢复增/改/删文件，检测回合后的外部修改冲突并拒绝覆盖，`--force` 可覆盖；`/rewind` 同时回退文件与 transcript（`snapshots: false` 可关闭；依赖系统 `git`） |
| 模型目录 | `models --sync` 与后台每日自动同步（失败 1 小时后重试；`model_catalog_url: null` 关闭；`SHELLLOOM_NO_CATALOG_SYNC` 测试关闭）把 models.dev 价格/上下文/输出/effort 元数据缓存到 `models.json`；`update` 在源码检出中执行 `git pull --ff-only` 与 `make` |
| 服务预设 | `login` 支持 OpenAI、Anthropic、OpenRouter、DeepSeek、Kimi、Qwen、GLM、MiniMax、xAI、Groq、Mistral、Bedrock（`{region}`）、Azure OpenAI / Foundry Claude（`{resource}`，`--deployment`）与 Vertex / Vertex Claude（`{project}` + Google ADC）；占位符按环境变量与 `--region/--resource/--project` 校验并展开 |
| Git worktree | `--worktree[=BRANCH]` 为新的交互/无界面会话创建 `~/.shellloom/worktrees/<repo>/` 下的链接工作树与新分支；`session.json` 记录 `project`/`worktree.branch`/`worktree.base`，`sessions`/`-c` 按项目目录匹配；`worktree merge [ID]`（脏工作区拒绝，冲突自动 abort）与 `/worktree [merge]`；`worktree remove [ID] [--force]`；需要系统 `git`，不能与 `--resume`/`-c`/`--fork` 同用 |
| 用户命令与快捷上下文 | 交互 `!command` / `!!command`；`~/.shellloom/commands` 与项目 `.shellloom/commands` 的 Markdown 命令、按技能名调用、内置 `/init` `/review`、消息内联 `/skill` 展开（交互与 `-p` 均生效） |
| 结构化提问 | 交互式会话按 `request_user_input`（默认开启）向模型提供 `request_user_input` 工具：最多 3 个问题、选项或自由文本、空行跳过；`--json`/无界面模式不暴露该工具 |
| 扩展与策略 | `shell_environment_policy`、用户级 hooks（`on_session_start`/`on_session_end`/`pre_bash`/`post_bash`/`post_turn`）、`progress_updates` 提示词与静默提醒、`--json` `schema: 1` 事件流 |
| 存储与统计 | 输出文件 >4MB 保留头尾各 2MB；transcript 中间截断并保留完整文件（截断按 UTF-8 字符边界，不产生乱码）；`meta.json` 计数器与上游字段命名一致 |
| 网关路由 | `gateway` 支持统一 `api_base`/`api_key_env`/`accounts`，按模型名自动选择 Responses/Chat/Anthropic，支持 `model_providers` 精确/最长前缀规则；`/model` 切换时同步切换协议与地址 |

### 未实现或有意简化

| 上游能力 | 状态 | 说明 |
|---|---|---|
| ChatGPT OAuth / Google Vertex / GitHub Copilot 登录 | 以后开发 | ChatGPT OAuth（PKCE 浏览器登录、本地回调、token 刷新、`auth: "chatgpt"`）与 Google Cloud ADC `authorized_user`（`auth: "google"`，Vertex Chat/Claude）现有实现保留；Copilot provider、Google ADC 后续扩展（service account 等）及关联图形化配置放到以后开发 |
| Web UI / 桌面 Electron 应用 | 以后开发 | 现有 `shellloom web` 本地单页 Web UI 保留（会话、流式聊天、工具卡片、撤销、删除、profiles、后续问题建议）；桌面 Electron 包装、完整工作台与回复中的 Markdown 图片渲染约定暂缓，当前不继续扩展 |
| ACP、MCP 客户端 | 部分 | MCP 支持 stdio 与 Streamable HTTP、`list/add/remove/tools/call/resources/read-resource/prompts/get-prompt` 与上下文注入，HTTP OAuth 登录/刷新/登出已实现；ACP 支持 stdio v1 的 `initialize`/`session/new`/`session/load`/`session/prompt`/`session/cancel`；MCP 持久守护进程、ACP 并发多会话/运行中取消读取与客户端注入 MCP 未实现 |
| worktree、冲突检查 | 部分 | `--worktree[=BRANCH]`、会话元数据、`worktree merge`/`remove`、`/worktree` 与 `/undo`/`/rewind` 外部修改冲突检测（`--force` 覆盖）已实现；Web Git 工作台的分支选择器/文件面板未实现 |
| 模型目录自动同步 | 完成 | `models --sync` 与后台每日自动同步（失败后 1 小时重试、可关闭）已实现；`update` 在源码检出中执行 `git pull --ff-only` 与 `make`（不包含 PyPI 每日版本检查与回滚） |
| 连接 profile UI、服务预设的 `{region}` 等占位符 | 部分 | 命名 profiles、`--profile`、`/profile`、Web UI 保存/切换与 Bedrock/Azure/Vertex 预设及 `{region}/{resource}/{project}` 校验展开已实现；完整图形化高级连接编辑器（模型列表加载、图标等）未实现 |
| Prompt 缓存细节 | 部分 | Responses 在非 DeepSeek 兼容模式发送 `prompt_cache_key` 与 `session_id`；Anthropic 支持 `cache_control`/最近消息断点与长命令 `cache_keepalive`（`max_tokens: 0` 刷新）；Responses WebSocket 传输与高级缓存前缀处理未实现 |
| WebSocket 传输、steer 中途插话 | 部分 | 仅 HTTP SSE/JSON；真实终端在运行中键入的文本会排队并在下一模型步骤前插入当前对话（PTY 已验证，Web UI 暂不支持运行中插话）；WebSocket 实时 `response.steer` 未实现 |
| 交互输入图片（剪贴板二进制粘贴） | 部分 | 输入框中写/粘贴本地图片路径（支持引号、反斜杠转义与拖入路径）会自动冻结到 `image-blobs/` 并按 `image_max_bytes` 校验；`Ctrl-V` 通过系统工具（macOS `pngpaste`/`osascript`、Linux `wl-paste`/`xclip`）读取剪贴板图片，缺少工具时会提示 |
| 异步提问与后续问题建议 `next_question` | 部分 | TUI 以问题卡片逐题回答 `request_user_input`；Web UI 在 `next_question: true` 时提供带缓存的独立后续问题建议；后台异步 pending/多窗口提问与 Web 端 `request_user_input` 未实现（Web 会话禁用该工具） |
| `reasoning_effort: "persistent"`、Responses timing 条目 | 完成 | 已支持 `gpt-6.3-astra` 的 Persistent reasoning（`--effort`/`/effort persistent`、`reasoning.experimental.persistent`、`{type:"clock"}`、timing 条目重放、过期不重试） |
| `print` 的其余上游选项 | 部分 | `--worktree[=BRANCH]`、`--profile`、`--auth`、`--region/--resource/--project`、`--fork-session` 与 `--json` 结构化事件流已实现；上游 Copilot 专属选项未对齐 |
| 原生 Windows | 未实现 | 仅 macOS / Linux（POSIX，依赖 `fork`/`flock`/`termios`/pthread） |
| transcript 图片“查看”编辑 | 完成 | 追加图片消息视为查看图片，计入 `meta.viewed_images` 并在 `transcript_edit` journal 中记录 `viewed_images` |

> 安全性没有改变：**ShellLoom 没有沙箱**。模型执行的命令拥有你的全部权限且不会在执行前询问；运行不可信任务时请使用容器或虚拟机，并只授予必要的密钥。

---

## 代码结构

```
src/
  cli/          main.c eval.c      CLI 与子命令（login/auth/status/sessions/worktree/mcp/acp/rpc/web/update/doctor/models/check/eval/运行模式）
  ui/           repl.c lineedit.c tui.c web.c  交互循环与斜杠命令、管道模式行编辑器、全屏 TUI（布局/输入/补全/选择器/提问卡片/滚动/主题）、本机 Web 服务
  integrations/ acp.c rpc.c mcp.c mcp_oauth.c env.c  ACP v1 stdio 服务、RPC JSONL 服务、MCP 客户端与 OAuth、远程执行环境协议/daemon
  runtime/      agent.c session.c events.c snapshot.c worktree.c  循环、会话、上下文、bash 工具、账本、重试、锁、steer 队列、next_question；JSON 事件流；快照/undo/rewind；worktree
  provider/     provider.c         Responses / Anthropic / Chat 的请求构造、SSE/JSON 解析与转换（含 Persistent、Vertex Claude）
  config/       config.c auth.c validate.c  会话配置、全局设置、信任、连接 profiles、价格/窗口/effort 元数据、服务预设占位符、JSON Schema 校验；auth.json API key、ChatGPT OAuth/刷新与 Google ADC
  core/         util.c json.c sha256.c http.c fuzzy.c schema.c   动态字符串与文件/路径工具、JSON DOM、SHA-256、libcurl POST/流式回调/取消、模糊匹配、JSON Schema 校验
  generated/    prompt_text.h default_config_json.h tables.h   内置提示词、默认配置与 _doc、价格/窗口表（随源码提交的生成物）
assets/
  web/index.html                   Web UI 页面模板（构建时嵌入为 build/generated/web_assets.h）
tools/
  embed.sh                         纯 POSIX sh/awk 的文本资源嵌入脚本
tests/
  README.md                       测试目录说明
  unit/test_unit.c                120 项单元检查
  e2e/fake_server.c               本机假模型服务（Responses / Chat / Anthropic 的 SSE 与 JSON 场景）
  e2e/run_tests.sh                971 项端到端检查
  e2e/test_mcp_oauth.py           可选的 MCP OAuth 端到端测试（需要 python3）
  e2e/test_pty.py                 可选的真实 PTY 全屏 TUI 测试（编辑/补全/多行 paste/主题/提问卡片/steer/中断；仅测试阶段使用 Python）
  fixtures/mcp_stub.sh            端到端测试用的最小 stdio MCP 服务器
docs/
  architecture.md 模块分层、调用链、数据格式与扩展点
  testing.md      测试分层与假模型服务场景
  naming.md       命名评估
tutorials/
  README.md       教程导览
  01-build-and-first-run.md ... 11-web-and-integrations.md   11 章教程
  examples/       离线示例脚本与示例项目（AGENTS.md、技能）
```

## 测试

```bash
make test
```

当前基线：**120 项单元检查全部通过；971 项端到端检查全部通过**（无 `python3` 时跳过 PTY 与 MCP OAuth 用例，为 969 项；无 `git` 时额外跳过 `/undo`、`/rewind` 与 worktree 用例）。端到端测试使用 `tests/e2e/fake_server.c` 构建出的 `build/tests/fake_server` 在本机回放真实协议帧，不调用任何真实模型 API，覆盖：

- Responses / Chat / Anthropic 三种协议的流式与非流式基本闭环、工具调用、并行工具调用、推理/思考块往返；
- 429、500、流内失败、空回复重试、分类器拒绝、上下文溢出、401 认证失败、超时杀进程组、非零退出码、stderr 合并；
- 非法参数 JSON、缺少 command、未知工具、大输出中间截断、`max_turns`；
- transcript 手工编辑采纳、API 拒绝编辑后的回退、`-c` 续跑、`--fork`、`sessions` 列表/导出/删除；
- 项目信任与 `AGENTS.md` 加载、容器式会话目录（含缺失目录/文件快速失败）、非流式 JSON、`--json` `schema: 1` 事件流（会话/模型调用/文本/推理/工具/用量/重试/结果、`error_code`、续跑/分叉、stderr 干净）、UTF-8 安全截断与会话标题、`/model` journal 字段、`login/status/doctor/logout`；
- `shell_environment_policy` 过滤与 `set`、`progress_updates` 静默提醒、用户 hooks（拦截/放行/post_turn）、本地图片冻结/请求展开/`image_max_bytes` 拒绝、call trace 摘要/请求导出/哈希校验/`--timeline` 时间线、轻量计时（首 token/模型与工具耗时/重试/回合耗时）与 `stats` 延迟/可靠性汇总、上下文压缩与 overflow 兜底摘要、交互式 `request_user_input`（启用/禁用）、Anthropic adaptive thinking/effort 与 cache_control 请求字段、gateway 模型路由与账号配置、`skills`/`stats`/`gc` 子命令、`models` 内置目录/目录同步与 `check` 自检、Anthropic 长命令 `cache_keepalive`；
- DeepSeek Responses 预设与兼容（官方地址/模型识别、省略不支持字段、流式/非流式纯文本 reasoning 与 `response.reasoning_text.delta` 往返）、`parallel_tool_calls` 跨协议配置、模型别名价格/上下文窗口查询；
- 交互式管道输入与真实 PTY 全屏 TUI（标题/状态栏、退格与历史、Ctrl-C、`/cost`、`?` 快捷键弹窗、`/` 命令与 `@` 文件/quoted 补全、bracketed paste 多行输入、`/theme`/`/thinking` 与 `/settings` 持久化、自定义快捷键、模糊选择器、`Ctrl-F` 搜索面板、Markdown 表格/代码、bash 实时输出、结构化提问卡片、steer 取回与 follow-up 队列、`/fork`/`/new`/`/tree`/`/resume` 会话切换、运行中中断）；
- 连接 profiles（`active_profile`、`--profile`、`/profile list|NAME|save`）与服务预设占位符（Bedrock region、Azure resource/deployment、Vertex project）、逐轮文件快照与 `/undo`/`/rewind`（含外部修改冲突与 `--force`）、Git worktree 会话（`--worktree` 创建/错误/自动分支名、`worktree merge`/`remove`、冲突自动 abort、`/worktree`）；
- 登录与集成：ChatGPT OAuth 登录/刷新/登出、Google ADC 与 Vertex Chat/Claude、MCP stdio/HTTP（add/list/tools/call/remove/上下文）、ACP v1（initialize/new/prompt/load）、Web UI（页面/会话/SSE/撤销/删除/profiles/`next_question` 缓存）、模型目录后台自动同步、`update` 提示与运行中插话 PTY 测试；
- 新命令：`doctor` 设置 Schema 校验、`auth check/print-api-key/print-bearer-token`、`models --json`/搜索、`eval` 评测套件、`mcp resources/read-resource/prompts/get-prompt`、MCP OAuth 登录/刷新/登出、远程环境 `--remote-env`/`env serve`、`rpc` 的 prompt/steer/follow_up/queue/state/bash/export/解析错误与事件流；
- `SIGINT` 中断运行中的 bash 子进程组并收尾 transcript。

`.github/workflows/ci.yml` 会在 push / pull request 时运行 `make test` 与 `make tutorial-check`。教程中的两个离线示例也可以通过 `make tutorial-check` 运行；测试分层、假模型服务场景与扩展方法见 [docs/testing.md](docs/testing.md) 与教程第 8 章。

## 许可证

本项目采用 MIT 许可证（见 [LICENSE](LICENSE)）。内置系统提示词、默认配置说明、价格表与上下文窗口表派生自 `microsoft/FreeHand`（MIT，Copyright (c) Microsoft Corporation），详见 [NOTICE](NOTICE)。ShellLoom 与 Microsoft 无关联，也未获得其背书。

`FreeHand` 名称与 `ShellLoom` 名称的评估见 [docs/naming.md](docs/naming.md)；正式发布前请自行完成目标法域的商标检索。
