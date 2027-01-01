# 06 架构走读

本章目标：把前五章用到的行为对应回源码，建立一张“想改哪里就看哪里”的地图。更精简的参考版见 [docs/architecture.md](../docs/architecture.md)。

## 1. 分层地图

```
src/
├── cli/          main.c             命令行、子命令、模式与会话选择
├── ui/           repl.c lineedit.c web.c  交互循环、斜杠命令、行编辑、本机 Web 服务
├── integrations/ acp.c mcp.c        ACP stdio 服务与 MCP 客户端
├── runtime/      agent.c session.c events.c snapshot.c worktree.c  回合循环、工具、会话、上下文块、导出、JSON 事件流、快照与 worktree
├── provider/     provider.c         三种协议的请求/响应与格式转换
├── config/       config.c auth.c    配置合并、凭据、价格与窗口表查询、profiles
├── core/         util.c json.c sha256.c http.c
└── generated/    提示词、默认配置、价格/窗口表（随源码提交的生成物）
assets/web/      Web 页面模板
tools/           embed.sh（文本资源嵌入 C 头文件）
tests/           unit/test_unit.c、e2e/{fake_server.c,run_tests.sh,test_pty.py}、fixtures/mcp_stub.sh
build/           构建产物：bin/、obj/<模块>/、generated/web_assets.h、tests/
```

依赖方向：

```text
cli → ui / integrations → runtime → provider → config → core
                 └──────────────→ config/core
```

构建时 Makefile 把各模块目录与 `build/generated/` 加入 `-I` 包含路径，所以源码里可以直接写 `#include "json.h"` 与 `#include "web_assets.h"`。目标文件按源码相对路径生成到 `build/obj/<模块>/` 下；主程序在 `build/bin/shellloom`，测试二进制在 `build/tests/`。

## 2. 入口：`src/cli/main.c`

`main()` 做了几件事：

1. 解析子命令（`login`/`logout`/`status`/`sessions`/`export`/`doctor`/`version`/`help`）；
2. 解析运行参数：`-p`（无界面）、`-c`/`--continue`、`--resume [ID]`、`--fork`、`--session`、`--json`（无界面 JSON 事件流），以及 `--model`/`--effort`/`--provider`/`--api-base`/`--api-key-env` 覆盖项；
3. 决定运行模式：
   - `SHELLLOOM_SESSION=<目录>` 且无任务参数时，先校验目标目录存在并包含 `config.json` 与 `task.md`，再在该会话目录里按 `task.md` 跑一次无界面回合；缺失时立即失败，不创建目录或发请求；
   - `-p` 无界面：有选中会话则续跑（`agent_run_headless_message`），否则新建；
   - 否则交互模式：`repl_run()`。

选择已有会话的规则（`-c` 与 `--resume`）：

- 无界面（`-p`）：按当前目录找最近会话，不限交互/无界面；
- 交互：按当前目录找最近的**交互**会话；
- `--resume ID` 按 ID 前缀在所有会话里匹配；`--fork` 复制选中的会话后再运行。

新建会话：`settings_read()` 读全局设置 → `config_new_session_json(cwd, interactive, settings, overrides)` 合并并生成会话配置 → `session_create()` 写 `prompt.md`、`config.json`、`session.json`。

配置合并的几个关键点：

- `workdir` 固定为新会话创建时的当前目录；
- 全局设置只合并白名单字段（`USER_SETTING_KEYS`：`model`、`reasoning_effort`、`api_base`、`api_key_env`、`bash_timeout_s`、重试/超时相关等）；换提供方时不会带上原提供方的专属字段；
- 交互新会话把 `max_turns` 设为 `null`（不限），无界面则用默认值 1000；
- `api_key_env` 优先取覆盖项/同提供方的设置，否则仅在官方 API 地址下使用提供方默认变量；
- 生成物 `config.json` 末尾带 `_doc` 说明每个字段（来自 `src/generated/default_config_json.h`）。

## 3. 会话启动：`agent_new` / `agent_start`

`src/runtime/agent.c` 中：

- `agent_new()` 根据会话目录拼出 `log/`、`.state/`、`log/outputs/` 等路径，初始化默认配置；
- `agent_start()` 加载配置、`prompt.md`、`.state/meta.json`、`transcript.json`，并修复未配对的工具调用；会话锁由运行入口（`agent_run_headless`、`agent_run_headless_message`、`agent_submit`）在启动前获取。
- 第一次无界面运行（没有 transcript）会把 `task.md` 全文作为第一条 `user` 消息写入 transcript；
- 续跑时只有 `--model`/`--effort` 覆盖会话配置，`--provider`/`--api-base`/`--api-key-env` 保持会话配置里的值；
- `--json` 模式下事件流在 `agent_start()` 之前挂接，因此续跑也会输出带 `resumed` 的 `session` 事件；
- 系统提示词中的 `{transcript_path}` 与 `{image_part}` 占位符在 `agent_reload_prompt()` 加载 `prompt.md` 时按当前协议展开（切换协议时重新加载，各有不同的图片 part 名称）。

## 4. 回合循环：`run_turn`（核心）

`src/runtime/agent.c` 的 `run_turn()` 是理解 ShellLoom 的关键，结构如下：

```text
while (1) {
  检查 max_turns / 预算 / 取消
  agent_load_transcript_if_edited("before the call")   ← 采纳外部编辑
  flush_notes()                                         ← 把提示/状态行并入 transcript
  turn++；记录 step_len = saved_len（当前回合开始时条目数）
  必要时按 compaction 配置/窗口边缘做摘要压缩（原始 transcript 归档到 log/outputs/compaction-*.json）
  call_model()  → provider_send()：带重试的模型请求
    ├─ API 拒绝编辑 → 回退 last_good，加说明，重试
    ├─ 缺少工具配对 → provider_pair_calls() 修复后重试
    ├─ 图片/推理块被拒 → 剥离后重试
    ├─ context 溢出 → 先尝试一次兜底摘要；仍失败则 status=context_full
    ├─ 用户取消 → status=cancelled
    └─ 其他错误 → status=error
  空回复且无工具调用 → 最多连续重试 3 次后报错
  把助手条目追加到 transcript；记录 journal
  for 每个工具调用（顺序执行）:
    解析参数 → tool_bash() → 追加 function_call_output → agent_save_mid_turn()
  agent_load_transcript_if_edited("mid-turn")           ← 保留当前回合尾部
  追加开发者状态行（status_line=true 时）
  agent_save_transcript(good=1)；保存 meta
  若本轮没有工具调用且回复完整 → 返回 done（无界面）或 replied（交互）
}
```

结束状态与含义：

| status | 含义 | 无界面退出码 |
|---|---|---|
| `done` | 无界面任务正常结束（模型给出最终回复） | 0 |
| `replied` | 通过 `agent_submit` 完成一轮回复（交互模式，或无界面续跑）；会话仍可继续 | 0 |
| `stopped_max_turns` | 本次运行达到 `max_turns` | 0 |
| `stopped_max_cost` | 达到 `max_cost_usd` | 0 |
| `stopped_refusal` | 模型安全分类器拒绝 | 0 |
| `context_full` | 上下文/输出上限触发且兜底摘要无法继续 | 0 |
| `stopped_usage_limit` | 服务商用量上限 | 1 |
| `error` | 请求失败、空回复耗尽重试等 | 1 |
| `cancelled` | 用户中断（`SIGINT`/`Ctrl-C`） | 130 |

无界面运行结束时会写 `log/result.md`（`# <status>` + 说明）与 `meta.json` 的 `status`、`finish_summary`，并在 `journal.jsonl` 追加 `finish` 事件。

## 5. 工具执行：`tool_bash`

`tool_bash()` 负责拼接输出文件路径、`fork` 子进程（独立进程组）、`chdir(workdir)`、`execlp("bash", "bash", "-lc", cmd)`，并轮询等待超时/取消。返回值是给模型看的字符串：截断后的输出 + `[exit N, X.Xs]`（或超时标记）。每次调用后由 `run_turn` 追加为 `function_call_output` 条目并落盘。

## 6. 提供方层：`src/provider/provider.c`

`provider_send()` 根据 `cfg->provider` 分派：

```text
openai-responses → responses_send()  → POST {api_base}/responses
   请求体直接使用规范条目；工具调用/推理块本身就是 Responses 形状。

openai-chat      → chat_send()       → POST {api_base}/chat/completions
   把规范条目转成 messages + tools；解析 delta.tool_calls、reasoning_content，
   再转回 ModelReply.append_items（规范条目）。

anthropic        → anth_send()       → POST {api_base}/v1/messages
   把规范条目转成 system + messages + tools；处理 thinking/signature 与 tool_use，
   再转回规范条目（思考块保存在 anthropic_thinking 字段）。
```

三个 `*_send` 共享 HTTP 层与 SSE 状态机（`sse_feed` / `sse_process_line`），并输出统一的 `ModelReply`：

- `append_items`：要追加到 transcript 的规范条目（助手文本、推理、工具调用）；
- `calls` / `ncalls`：本次要执行的工具调用；
- `reply`：助手最终文本；
- token 计数、`reported_cost`、`status`/`incomplete_reason`、`refused` 等。

失败时填充 `ProviderError`（HTTP 状态、错误码、`retry_after`、是否网络/流内/取消/超时）。重试策略集中在 `agent.c` 的 `call_model()` 与 `provider.c` 的 `provider_non_retryable()` / `provider_error_code()`。

更完整的协议细节见 [第 7 章](07-provider-protocols.md)。

## 7. 会话与上下文：`src/runtime/session.c`

- 会话 ID 生成、目录创建、按目录/前缀查找、标题读取；
- `session_context_block()`：环境信息、用户/项目指令、技能列表、`<mcp_servers>` 列表；
- `session_export_markdown()` / `session_export_html()`：从 `journal.jsonl` 生成导出；
- `session_fork()` 复制目录；`session_trash()` 将目录移入 `.trash/`。

## 8. 核心库

| 文件 | 内容 |
|---|---|
| `src/core/util.c` | `StrBuf` 动态字符串、文件读写/原子写、路径、时间、随机数、`run_capture`、`git_root` |
| `src/core/json.c` | 自带 JSON DOM、解析器、`j_stringify(..., indent=1)` 与原版一致的排版 |
| `src/core/sha256.c` | SHA-256（用于 transcript 变化检测与 `src_hash`） |
| `src/core/http.c` | libcurl POST、流式分块回调、取消检查、空闲超时、重试所需状态 |
| `src/config/config.c` | 默认值、全局/会话配置、信任决定、`pricing_lookup`、`context_window_for_model` |
| `src/config/auth.c` | 环境变量优先的 key 读取、`auth.json` 写入（0600）、隐藏输入、ChatGPT OAuth 与 Google ADC token 刷新 |
| `src/integrations/mcp.c` / `acp.c` | MCP 客户端（stdio/HTTP）与 ACP v1 stdio 服务 |
| `src/ui/web.c` / `assets/web/index.html` | 本机 Web UI 服务与页面模板（模板在构建时嵌入） |

## 9. 落盘与并发

- `agent_save_transcript(a, good)`：原子写 `transcript.json`，并刷新内存哈希；`good=1` 时同时更新 `.state/transcript.last_good.json`。
- `agent_save_mid_turn()`：工具调用/结果中途落盘，配合外部编辑保留尾部。
- `agent_lock_session()`：用 `flock` 锁住 `.state/lock`，同一会话同时只允许一个进程；被占用时提示 `This session is being used by another shellloom process.`。
- 所有状态都在一个目录里，进程退出/崩溃后可继续；未配对的工具调用在恢复时用 `NO_RESULT` 之类的占位结果补齐。

## 10. 建议的阅读顺序与练习

按兴趣选一条路线：

1. **CLI/交互**：`src/cli/main.c` → `src/ui/repl.c` → `agent_submit()` / `run_turn()`；
2. **协议**：`src/provider/provider.h` 的 `ModelReply` → `provider_send()` → 三个 `*_send` → `sse_*` 与 `*_consume`；
3. **上下文**：`session_context_block()` → `agent_load_transcript_if_edited()` → `agent_save_transcript()` / `restore_last_good()`；
4. **测试**：`tests/e2e/fake_server.c` 的 `handle()` → `tests/e2e/run_tests.sh` 的 `basic` 用例。

练习：在 `run_turn()` 循环开头临时加一行调试输出（打印 `turn` 与条目数），重新 `make` 后运行 `tutorials/examples/01-offline-quickstart.sh`，观察回合推进；完成后记得撤销这行调试代码。

下一章：[07 三种模型协议](07-provider-protocols.md)
