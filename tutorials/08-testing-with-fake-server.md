# 08 测试与假模型服务

本章目标：会跑、会读、会扩展 ShellLoom 的测试。测试全部离线，核心是 `tests/e2e/fake_server.c` 这个本机假模型服务。参考版文档见 [docs/testing.md](../docs/testing.md)。

## 1. 一条命令跑全部

```bash
make test
```

它依次做三件事：

1. 构建 `build/bin/shellloom`、`build/tests/fake_server`、`build/tests/test_unit`；
2. 运行 `build/tests/test_unit`：只链接库式模块，覆盖 JSON、SHA-256、价格表、配置合并、提供方辅助函数、UTF-8 安全截断；当前 120 项检查；
3. 运行 `tests/e2e/run_tests.sh`：启动假服务逐个场景回放协议帧并断言，当前 958 项检查（有 `python3` 时包含真实 PTY 与 MCP OAuth 用例，否则为 956 项）。

测试源码位于 `tests/unit/`、`tests/e2e/` 与 `tests/fixtures/`，所有产物都在 `build/` 下。单独运行：

```bash
make test-unit
make build/tests/fake_server build/bin/shellloom && bash tests/e2e/run_tests.sh
python3 tests/e2e/test_pty.py ./build/bin/shellloom ./build/tests/fake_server /tmp/pty-demo
```

## 2. 单元测试长什么样

`tests/unit/test_unit.c` 用一个 `CHECK` 宏统计检查项：

```c
#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); g_fail++; } \
} while (0)
```

每个 `test_*()` 函数测试一组功能，`main()` 依次调用：`test_util`、`test_json`、`test_sha256`、`test_pricing`、`test_config`、`test_provider_helpers`。例如 JSON 测试不仅验证解析，还验证 `j_stringify(j, 1)` 的输出与 indent=1 排版逐字节一致：

```c
Json *j = j_parse(src, strlen(src), &err);
CHECK(j != NULL, "parse valid JSON");
char *pretty = j_stringify(j, 1, NULL);
CHECK(strcmp(pretty, expected) == 0, "pretty printing matches indent=1 style");
```

新增一个检查：在合适的 `test_*` 函数里加 `CHECK(你的条件, "说明")`，或新建函数并在 `main()` 调用。

## 3. 假模型服务：`build/tests/fake_server`

它是一个单文件 C 程序，监听本机回环地址，按场景回放响应：

```bash
make build/tests/fake_server
./build/tests/fake_server PORT SCENARIO [LOGFILE] [--json]
```

| 参数 | 说明 |
|---|---|
| `PORT` | 监听端口 |
| `SCENARIO` | 场景名（见下表） |
| `LOGFILE` | 可选；把每个原始 HTTP 请求以 `=====REQUEST N=====` 追加写入 |
| `--json` | 非流式 JSON 响应（默认是 SSE 流式） |

协议由**请求路径**决定：`/responses` → Responses；`/chat/completions` → Chat；`/v1/messages` → Anthropic。服务不校验 API key，客户端仍会检查环境变量是否有值，所以测试里用 `dummy`。

### 场景表

| 场景 | 回放行为 |
|---|---|
| `basic` | 第一次返回一次 bash 工具调用（Responses/Chat 写 `proof.txt`/`chat.txt`，Anthropic 写 `anth.txt`），第二次返回最终回复 |
| `multi` | 第一次返回两个并行工具调用，第二次返回最终回复 |
| `final_only` | 每次请求都直接返回最终回复 |
| `empty_once` | 第一次空回复，第二次正常回复 |
| `retry_429` / `retry_500` | 第一次返回可重试错误，第二次成功 |
| `stream_fail_once` | 第一次流内失败，第二次成功 |
| `refusal` | 分类器拒绝 |
| `context_full` | 上下文溢出 |
| `auth_fail` | 401 认证失败 |
| `reject_400_once` | 第一次 400 提示缺少工具输出，第二次成功（验证编辑回退） |
| `timeout` | bash 调用 `sleep 5` 且 `timeout_s=1` |
| `bad_args_json` / `missing_command` / `unknown_tool` | 非法参数场景 |
| `big_output` | `seq 1 20000`，验证输出截断 |
| `non_zero` | 向 stderr 写内容并以退出码 7 结束 |
| `long_command` | `sleep 30`，用于验证取消 |
| `reasoning_once` | 第一次返回推理块，第二次最终回复 |
| `deepseek_reasoning_once` | 第一次返回 DeepSeek 风格纯文本 reasoning（`reasoning_text`）与工具调用（流式或 `--json` 非流式），第二次最终回复 |
| `env_once` | bash 打印环境变量，用于验证 `shell_environment_policy` |
| `silent_progress` | 前 5 次返回无文本的 bash 调用，第 6 次最终回复（验证进度提醒） |
| `compact_once` | 第一次工具调用、第二次返回摘要文本（压缩）、第三次最终回复 |
| `overflow_after_turn` | 第一次工具调用、第二次返回上下文溢出错误，之后摘要并最终回复 |
| `ask_once` | 第一次返回 `request_user_input` 工具调用，第二次最终回复 |
| `anth_slow` | Anthropic 第一次返回 `sleep 1.2` 工具调用，期间可触发 cache keepalive，第二次最终回复 |

手动调用示例：

```bash
./build/tests/fake_server 18770 basic /tmp/sl-fake.log & SRV_PID=$!
curl -sN -X POST http://127.0.0.1:18770/v1/responses \
  -H 'Content-Type: application/json' -d '{"input":"hi"}' | head -c 400
echo
grep '^=====REQUEST' /tmp/sl-fake.log
kill $SRV_PID
```

## 4. 端到端脚本的隔离与辅助函数

`tests/e2e/run_tests.sh` 为每个用例建一个临时目录，里面有独立的 `HOME_DIR`（作为 `SHELLLOOM_HOME`）和 `WORK`（子进程 cwd）。端口从 `18600` 起递增，环境变量 `SHELLLOOM_RETRY_BASE_MS=2` 让退避等待变短。常见辅助函数：

| 函数 | 用途 |
|---|---|
| `new_case NAME SCENARIO [--json]` | 建临时目录并在新端口启动假服务 |
| `run_resp TASK [args...]` | 用 Responses 协议跑无界面任务，记录 `$RC`、`$CASE/stdout`、`$CASE/stderr` |
| `run_chat TASK` / `run_anth TASK` | 同上，分别用 Chat / Anthropic |
| `run_pipe INPUT [args...]` | 通过管道给交互会话喂输入 |
| `client ARGS...` | 运行不带任务的子命令（`status`、`sessions`、`login` 等） |
| `req_count LOG` / `req_chunk N LOG` | 统计请求数 / 取出第 N 个原始请求 |
| `check_eq` / `check_file_eq` / `check_file_has` / `check_has` / `check_ne` / `check_not_has` / `check_exists` | 断言并计数 |

读一个用例（`basic`）：

```bash
new_case basic basic
run_resp "Create proof.txt"
check_eq "$RC" "0" "basic exit code"
check_file_eq "$CASE/stdout" "All done. Created proof.txt." "basic stdout"
check_file_eq "$WORK/proof.txt" "hello" "bash created proof.txt"
SD="$(sd)"
check_file_has "$SD/transcript.json" '"type": "function_call"' "transcript keeps the tool call"
check_eq "$(req_count "$REQLOG")" "2" "basic made two model requests"
stop_server
```

## 5. 动手：新增一个端到端场景与测试

目标：新增场景 `tutorial_custom`，让假服务直接返回固定文本 `Tutorial custom reply.`，并在端到端脚本中断言它。

第一步，在 `tests/e2e/fake_server.c` 的 `handle()` 分支链（找到 `final_only` 分支）后添加：

```c
} else if (strcmp(g_scenario, "tutorial_custom") == 0) {
    responses_final(fd, "Tutorial custom reply.");
} else {
```

第二步，在 `tests/e2e/run_tests.sh` 的 PTY 测试小节之前加入：

```bash
# ------------------------------------------------------------------ 教程示例：自定义场景
new_case tutorial_custom tutorial_custom
run_resp "Say hi"
check_eq "$RC" "0" "custom scenario exit code"
check_file_eq "$CASE/stdout" "Tutorial custom reply." "custom scenario reply"
check_eq "$(req_count "$REQLOG")" "1" "custom scenario used one request"
stop_server
```

第三步，重新构建并运行：

```bash
make build/tests/fake_server build/bin/shellloom
bash tests/e2e/run_tests.sh | tail -5
```

应该看到 `passed:` 的数字比之前多 3（新增了 3 条断言），`failed: 0`。完成后可以保留这个场景，也可以撤销两处改动。

## 6. 可选的真实 PTY 测试

`tests/e2e/test_pty.py` 只在 `python3` 可用时由脚本自动运行。它用 `openpty()` 启动一个真实伪终端，验证：

- 退格修正（输入 `hello worldd` 后退格删除 `d`）；
- 上箭头从历史取回上一行；
- 空闲时 Ctrl-C 清空取回的历史行；
- Ctrl-U 清空输入后输入 `/cost` 并看到统计；
- `/quit` 正常退出。

它固定使用端口 `18999`，测试前请确认本机没有占用该端口的服务。

## 7. 教程示例即冒烟测试

```bash
make tutorial-check
```

依次运行 `tutorials/examples/01-offline-quickstart.sh` 与 `02-session-tour.sh`。它们只依赖 `make`、bash、核心 Unix 工具与假服务，不需要 `python3` 或真实 API key。修改教程示例后请重跑这个目标。

## 8. 本章验收与练习

- [ ] `make test` 输出 120 checks / 0 failures 与 `failed: 0`；
- [ ] 能解释为什么测试里要设置 `SHELLLOOM_HOME` 与 `OPENAI_API_KEY=dummy`；
- [ ] 完成上面的 `tutorial_custom` 场景并看到检查数增加；
- [ ] 有 `python3` 时跑一次 `tests/e2e/test_pty.py`，看到 `pty ok`。

练习：在 `tests/unit/test_unit.c` 的 `test_json()` 里加一条对 `j_stringify_compact()` 结果的检查，并让 `make test` 通过。

扩展阅读：测试目录职责与构建产物布局见 [tests/README.md](../tests/README.md) 与 [docs/architecture.md](../docs/architecture.md)。

下一章：[09 扩展练习](09-extending-shellloom.md)
