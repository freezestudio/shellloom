# 测试与假模型服务

> ShellLoom 的全部测试都可以离线运行，不调用真实模型 API。教程第 8 章按步骤讲解如何扩展测试，本文是速查参考。

## 1. 测试分层

| 层 | 源码位置 | 运行方式 | 说明 |
|---|---|---|---|
| 单元测试 | `tests/unit/test_unit.c` | `make test-unit`（`build/tests/test_unit`） | 只链接 `core`、`config`、`provider`、`runtime/snapshot`、`runtime/worktree`、`integrations/mcp` 的对象（不含 CLI/UI/repl/agent/session/acp/web）；覆盖 JSON、SHA-256、价格表、配置合并、提供方辅助函数、UTF-8 安全截断 |
| 端到端测试 | `tests/e2e/run_tests.sh` | `make test-e2e`（或直接运行脚本） | 为每个用例创建临时 `HOME` 与工作目录，启动 `build/tests/fake_server` 回放协议帧，然后断言 stdout/stderr、会话文件与请求内容 |
| MCP OAuth 测试 | `tests/e2e/test_mcp_oauth.py` | 存在 `python3` 时由 `run_tests.sh` 自动执行 | 启动假服务验证资源元数据发现、动态客户端注册、PKCE 授权码回调、令牌存储权限、带 Bearer 调用、过期刷新与 `mcp logout`；缺少 `python3` 时跳过 |
| PTY 测试 | `tests/e2e/test_pty.py` | 存在 `python3` 时由 `run_tests.sh` 自动执行 | 在真实伪终端里用屏幕模拟器验证全屏 TUI：标题/状态栏、编辑与历史、`?` 快捷键弹窗、`/` 命令补全、`@` 文件/引号路径补全、bracketed paste 多行输入、`/theme` `/thinking` `/settings` 持久化、自定义快捷键与模糊选择器、`Ctrl-F` 搜索面板、Markdown 表格/代码、bash 实时输出、结构化提问卡片、steer 取回与 follow-up 队列、`/fork` `/new` `/tree` `/resume`、运行中插话与 Ctrl-C 中断；缺少 `python3` 时跳过该用例并在文档中记为 969 项（同时跳过 MCP OAuth 用例） |

`make test` 依次构建并运行以上全部测试；`make test-unit` / `make test-e2e` 可分开执行。所有测试源码都在 `tests/{unit,e2e,fixtures}/`，构建出的测试二进制在 `build/tests/`。`.github/workflows/ci.yml` 在 push 和 pull request 上执行同样的 `make test` 与 `make tutorial-check`。当前基线：**120 项单元检查、971 项端到端检查**，全部通过（没有 `python3` 时跳过 PTY 与 MCP OAuth 用例，端到端为 969 项；没有 `git` 时额外跳过 `/undo`、`/rewind` 与 worktree 用例）。`run_tests.sh` 默认导出 `SHELLLOOM_NO_CATALOG_SYNC=1`，避免后台模型目录同步访问外网；`catalog_auto` 用例会显式取消该变量验证后台同步。测试目录结构另见 [tests/README.md](../tests/README.md)。

## 2. 假模型服务 `build/tests/fake_server`

它是一个单文件 C 程序（`tests/e2e/fake_server.c`），监听本机端口，按场景回放 Responses / Chat / Anthropic 的 SSE 或 JSON 响应：

```bash
make build/tests/fake_server
./build/tests/fake_server PORT SCENARIO [LOGFILE] [--json]
# 例：非流式 JSON 响应
./build/tests/fake_server 18765 basic /tmp/requests.log --json &
# 手动请求一次（Responses 路径）看看响应：
curl -sN -X POST http://127.0.0.1:18765/v1/responses \
  -H 'Content-Type: application/json' -d '{"input":"hi"}' | head -c 300
```

脚本/直接运行时也可用环境变量 `SHELLLOOM_BIN` 与 `SHELLLOOM_FAKE_SERVER` 指定被测程序与假服务路径；默认分别是 `build/bin/shellloom` 与 `build/tests/fake_server`。

- 协议由请求路径决定：包含 `/responses` → Responses；包含 `/chat/completions` → Chat Completions；包含 `/v1/messages` → Anthropic Messages。
- 每次请求追加到 `LOGFILE`，格式为 `=====REQUEST N=====` 后跟完整原始 HTTP 请求，测试脚本据此断言发送内容。
- 场景内部用请求计数决定回放第几步（如第一次返回工具调用，第二次返回最终回复）。进程会一直监听，直到被 `kill`。
- 服务不校验 API key；测试仍设置 `OPENAI_API_KEY=dummy` 等变量以通过客户端的凭据检查。

### 场景一览

| 场景 | 行为 |
|---|---|
| `basic` | 第一次返回 bash 工具调用（Responses/Chat 创建 `proof.txt` 或 `chat.txt`，Anthropic 创建 `anth.txt`），第二次返回最终回复 |
| `multi` | 第一次返回两个并行工具调用，第二次返回最终回复 |
| `final_only` | 直接返回最终回复（三种协议各不同文案） |
| `empty_once` | 第一次空回复，第二次正常回复 |
| `malformed_tool` | 持续返回缺少 `name`/`call_id` 的 `function_call`，验证不会陷入无效工具调用循环 |
| `prune_reasoning` | 第二次响应通过 `input_transformations` 声明移除先前的 reasoning，验证后续请求与 transcript 已裁剪 |
| `edit_once` | 执行修改已有文件、删除文件并新建文件，用于验证 `/undo` 恢复工作目录与 `/rewind` 同时回退文件与对话 |
| `retry_429` / `retry_500` | 第一次返回可重试错误，第二次成功 |
| `drop_many` | 前 4 次读取请求后直接断开连接，第 5 次成功，用于验证网络错误的无界重试与可配置上限 |
| `stream_fail_once` | 第一次流内失败，第二次成功 |
| `refusal` | 分类器拒绝 |
| `context_full` | 上下文溢出 |
| `auth_fail` | 401 认证失败 |
| `reject_400_once` | 第一次 400（提示缺少工具输出），第二次成功，用于验证编辑回退 |
| `timeout` | 让模型调用 `sleep 5` 且 `timeout_s=1` |
| `bad_args_json` / `missing_command` / `unknown_tool` | 非法工具参数场景 |
| `big_output` | 执行 `seq 1 20000`，验证大输出截断 |
| `non_zero` | 命令向 stderr 写入并返回退出码 7 |
| `long_command` | 执行 `sleep 30`，用于验证取消与信号处理 |
| `reasoning_once` | 第一次返回推理块，第二次最终回复 |
| `deepseek_reasoning_once` | 第一次返回 DeepSeek 风格纯文本 reasoning 与工具调用（支持 SSE 与 `--json` 非流式），第二次最终回复 |
| `env_once` | 第一次用 bash 打印环境变量验证 `shell_environment_policy`，第二次最终回复 |
| `silent_progress` | 前 5 次返回无文本的 bash 调用（触发 `progress_updates` 提醒），第 6 次最终回复 |
| `compact_once` | 第一次工具调用、第二次返回摘要文本（上下文压缩）、第三次最终回复 |
| `overflow_after_turn` | 第一次工具调用、第二次返回 `context_length_exceeded`，随后摘要并最终回复（overflow 兜底压缩） |
| `ask_once` | 第一次返回 `request_user_input` 工具调用，第二次最终回复（交互式问答） |
| `anth_slow` | Anthropic 第一次返回运行 `sleep 1.2` 的工具调用（期间可触发 cache keepalive），第二次最终回复 |
| `persistent_once` | 第一次返回 `reasoning_deadline`、文本与 bash 工具调用，第二次最终回复，用于验证 Persistent reasoning 与 timing 条目重放 |
| `persistent_expired` | 返回带 `reasoning_deadline_exceeded` 的 incomplete 响应，验证不重试且不执行工具 |
| `slow_tool` | 第一次返回 `sleep 1.2` 的 bash 调用，第二次最终回复，用于 PTY 运行中插话/取回/队列测试 |
| `slow_output` | 第一次返回分三行输出、间隔 0.35s 的 bash 命令，第二次最终回复，用于 TUI 实时输出测试 |
| `markdown_final` | 直接返回包含标题、行内样式、代码块与表格的 Markdown，用于 TUI 渲染测试 |
| `suggest_once` | 第一次回复 `First reply.`，之后回复 `Follow up?`，用于 Web UI `next_question` 与缓存测试 |

另外 `build/tests/fake_server` 对任意场景还处理：`GET /api/accounts/authorize`（OAuth 回调重定向）、`POST /api/accounts/oauth/token`（授权码/刷新 token 与带 nonce 的 ID token）、`POST /google/token`（Google ADC token 交换）、`POST /mcp`（HTTP MCP JSON-RPC）与 `GET /` 模型目录响应。

## 3. 端到端测试的隔离方式

- 每个用例使用独立的临时目录：`HOME_DIR`（`SHELLLOOM_HOME`）与 `WORK`（作为 cwd）。
- 用例使用的端口从 `18600` 起递增；PTY 测试固定使用 `18999`。
- 通过环境变量控制重试等待：`SHELLLOOM_RETRY_BASE_MS=2`，测试不必真的等待指数退避。
- 测试脚本内的辅助函数：`run_resp`（Responses 无界面）、`run_chat`（Chat）、`run_anth`（Anthropic）、`run_pipe`（管道输入交互模式）、`client`（子命令）、`req_chunk N`（取第 N 个请求）等。
- `tests/e2e/run_tests.sh` 以 `set -u` 运行，结束时清理临时目录与假服务进程。
- 新用例覆盖 `doctor` 设置 Schema 校验、`auth check/print-api-key`、`models --json`/搜索、`eval` 套件、`mcp resources/read-resource/prompts/get-prompt`、`rpc` 基本流程/队列/steer/follow-up/解析错误/事件流、`--remote-env` 远程执行与失败路径、MCP OAuth（Python 用例），以及原有回归用例覆盖连接 profiles 与服务预设占位符、逐轮文件快照 `/undo`/`/rewind` 与外部修改冲突、Git worktree、模型目录自动同步、Persistent reasoning（成功/过期/不支持）、ChatGPT OAuth 登录/刷新/登出、Google ADC 与 Vertex Chat/Claude、MCP stdio/HTTP、ACP 问答与历史加载、Web UI（页面、会话、SSE、撤销、profiles、`next_question` 缓存）、`update`，以及 `--json` `schema: 1` 事件流与 `error_code`、`shell_environment_policy` 过滤、`progress_updates` 静默提醒、用户 hooks 拦截/放行/post_turn、本地图片冻结/展开与 `image_max_bytes`、call trace/`trace` 摘要/请求导出/`--verify`/`--timeline` 时间线、轻量计时 journal/meta 字段与 `stats` 延迟/可靠性汇总、上下文压缩与 overflow 兜底、DeepSeek Responses 预设（`openai-responses` + `https://api.deepseek.com`）、请求省略不兼容字段、流式/非流式纯文本 reasoning 往返与 `reasoning_text` 流事件、`parallel_tool_calls=false` 在 Responses/Chat/Anthropic 三种协议上的映射，以及 `deepseek-flash` / `anthropic/claude-opus-5.5` 模型别名；`--json` 续跑/分叉（`session` 事件、`--model` 覆盖、删除 stderr 噪音）、无界面早期错误（缺少模型、无效 `SHELLLOOM_SESSION`）只输出 `result`、续跑保留会话 `api_base`、UTF-8 会话标题截断、`/model` 的 `api_switch` journal 字段等真实运行中发现的问题。

## 4. 增加一项测试

**单元测试**：在 `tests/unit/test_unit.c` 中添加或扩展 `test_*` 函数，使用 `CHECK(condition, message)`，并在 `main()` 中调用。

**端到端测试**：

1. 若需要新的模型行为，在 `tests/e2e/fake_server.c` 的 `handle()` 中增加一个 `strcmp(g_scenario, "...")` 分支及对应的回放函数；
2. 在 `tests/e2e/run_tests.sh` 中用 `new_case <name> <scenario>` 新建用例，用 `run_resp/run_chat/run_anth` 运行任务；需要额外夹具时放在 `tests/fixtures/`；
3. 用 `check_eq`、`check_file_eq`、`check_file_has`、`check_has`、`req_chunk` 等断言结果；
4. 运行 `make test`（或 `make test-e2e`），确认全部通过。

## 5. 教程示例的验证

`make tutorial-check` 会运行 `tutorials/examples/` 下的两个离线脚本（同样基于 `build/tests/fake_server`）：一次完整工具循环、一次会话导览与续跑。它们只依赖 `make`、bash 与系统工具，不需要 `python3` 或真实 API key。

## 6. 构建与目录约定

- `make` 只写 `build/`：`build/obj/<模块>/`（`.o`/`.d`）、`build/bin/shellloom`、`build/tests/{fake_server,test_unit}`、`build/generated/web_assets.h`。
- `tests/` 只保存测试源码、脚本与夹具，构建/运行不会在 `tests/` 下留下二进制或 `.dSYM`。
- 修改 `assets/web/index.html` 后运行 `make` 会由 `tools/embed.sh` 重新生成页面头文件；该生成物不进入版本控制。
- `make clean` 删除 `build/` 并清理旧布局遗留产物；`make install` 安装 `build/bin/shellloom` 到 `$(PREFIX)/bin`。
