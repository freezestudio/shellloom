# 01 构建与第一次运行

本章目标：装好依赖、构建并测试 ShellLoom，然后用本地假模型服务离线跑通一次完整的“模型调用 → bash 工具 → 最终回复”。

## 1. 准备依赖

| 依赖 | 说明 |
|---|---|
| C11 编译器 | `cc`、`clang` 或 `gcc` |
| `make` | 构建与测试 |
| libcurl 开发头文件 | macOS 系统 SDK 自带；Ubuntu/Debian：`sudo apt-get install libcurl4-openssl-dev` |
| `pkg-config`（可选） | 用来取得 libcurl 编译参数；没有时会回退到 `-lcurl` |
| bash | 工具调用与测试脚本使用 |
| `python3`（可选） | 仅用于 PTY 交互与 MCP OAuth 两项测试；缺失时自动跳过 |

支持 macOS 与 Linux，不支持原生 Windows（依赖 `fork`/`flock`/`termios`）。

## 2. 构建与测试基线

在仓库根目录执行：

```bash
make
./build/bin/shellloom --version
# 输出：shellloom 0.1.0

make test
```

`make` 会把 `src/*/*.c` 编译到 `build/obj/<模块>/` 下的目标文件，再链接成 `build/bin/shellloom`；测试二进制与 Web 生成头也在 `build/` 下。可以显式选择编译器或安装：

```bash
make CC=clang      # 或 make CC=gcc
make test-unit     # 只跑单元测试 build/tests/test_unit
make test-e2e      # 只跑端到端测试 tests/e2e/run_tests.sh
make install       # 可选：安装到 /usr/local/bin/shellloom（PREFIX=... 可改）
make clean         # 删除 build/ 及旧布局遗留产物
```

`make test` 先运行单元测试，再运行端到端测试（使用假模型服务）：

```text
120 checks, 0 failures

passed: 971, failed: 0
```

> 有 `python3` 时端到端测试包含真实 PTY 与 MCP OAuth 用例，共 971 项；没有 `python3` 时跳过这两项，为 969 项。

教程自带的两个离线示例可以单独验证：

```bash
make tutorial-check
```

## 3. 第一次离线运行（一键脚本）

`tutorials/examples/01-offline-quickstart.sh` 会启动 `build/tests/fake_server`，让它在 `basic` 场景下扮演模型，然后以 `-p` 无界面模式运行 ShellLoom。执行：

```bash
bash tutorials/examples/01-offline-quickstart.sh
```

输出的关键部分（时间戳、端口与会话 ID 会不同）：

```text
== 1. 启动本地假模型服务（端口 18765，场景 basic）
== 2. 运行 shellloom -p，任务：Create proof.txt
exit code: 0
--- stdout（只应有最终回复）---
All done. Created proof.txt.
--- stderr（过程与计量）---
11:07:54 start: model=fake-model effort=high api=http://127.0.0.1:18765/v1
11:07:54 turn 1 | context 100 tokens | total in 100 (cached 20) out 15 | 0.0 min elapsed | 1 tool calls | 5 items
11:07:54 turn 2 | context 150 tokens | total in 250 (cached 50) out 35 | 0.0 min elapsed | 0 tool calls | 7 items
11:07:54 finished: done after 2 turns, cost unknown
--- 工作目录新增的文件 ---
proof.txt
--- proof.txt 内容 ---
hello
...
--- 假模型收到的请求数 ---
2
```

刚刚发生了什么：

1. 假模型在 `basic` 场景的第一次请求中返回一个 `bash` 工具调用：`echo hello > proof.txt && cat proof.txt`；
2. ShellLoom 在工作目录执行命令，把输出 `hello` 作为工具结果追加到 transcript；
3. 第二次请求中假模型收到工具结果，返回最终文本 `All done. Created proof.txt.`；
4. 无工具调用的回复结束任务，ShellLoom 把最终回复写到 stdout，过程与计量写到 stderr。

脚本退出时会清理临时目录和假模型进程，不会污染仓库。

## 4. 手动逐步运行

想看清每一步，可以在仓库根目录手动执行（端口被占用时换一个）：

```bash
make build/bin/shellloom build/tests/fake_server
rm -rf /tmp/sl-demo-home /tmp/sl-demo-work /tmp/sl-demo-requests.log
./build/tests/fake_server 18765 basic /tmp/sl-demo-requests.log &
SRV_PID=$!

mkdir -p /tmp/sl-demo-home /tmp/sl-demo-work
REPO="$(pwd)"
( cd /tmp/sl-demo-work && \
  SHELLLOOM_HOME=/tmp/sl-demo-home OPENAI_API_KEY=dummy \
  "$REPO/build/bin/shellloom" \
    --model fake-model \
    --api-base http://127.0.0.1:18765/v1 \
    --api-key-env OPENAI_API_KEY \
    -p "Create proof.txt" )

cat /tmp/sl-demo-work/proof.txt          # hello
grep -c '^=====REQUEST ' /tmp/sl-demo-requests.log   # 2
kill $SRV_PID
```

说明：

- `SHELLLOOM_HOME` 指向临时配置目录，避免动到你的 `~/.shellloom`；会话存放在 `$SHELLLOOM_HOME/sessions/` 下。
- `--api-base` 指向本机假服务，`--api-key-env OPENAI_API_KEY` 指定从哪个环境变量取 key；这里只是 `dummy`，假服务不校验。
- 工具命令在会话创建时的当前目录（这里是 `/tmp/sl-demo-work`）执行，所以 `proof.txt` 生成在那里。

清掉演示目录（可选）：

```bash
rm -rf /tmp/sl-demo-home /tmp/sl-demo-work /tmp/sl-demo-requests.log
```

## 5. 读懂一次无界面输出

| 输出 | 含义 |
|---|---|
| stdout | 只有最终助手回复，适合脚本继续处理 |
| stderr 的 `start: ...` | 本次会话使用的模型、effort 与 API 地址 |
| stderr 的 `turn N | context ...` | 每回合结束后的状态行：回合号、上下文估算、累计 token 与费用、耗时、工具调用数、transcript 条目数 |
| stderr 的 `finished: ...` | 结束状态、回合数、费用是否已知 |
| `.state/meta.json` | 机器可读的计数与状态（`turn`、`model_calls`、`bash_calls`、token、`status` 等） |
| `transcript.json` | 规范条目形式的上下文，模型与人都可以编辑（见第 4 章） |
| `log/outputs/tNNN_cK.txt` | 每次 bash 调用的完整输出 |

需要机器可读的事件流时，在无界面命令里加 `--json`：stdout 变为与上游 `schema: 1` 对齐的逐行 JSON 事件（`session`、`model_call`、`text`/`reasoning`、`tool_start`/`tool_end`、`context_edit`、`usage`、`retry`、`result`），stderr 保持安静；无界面运行中的失败也通过最后的 `result` 事件报告（启动错误带 `error_code`；命令行参数用法错误仍打印到 stderr 并返回 2）。字段格式见根 README 的“JSON 事件流”。

上下文路径一般位于 `$SHELLLOOM_HOME/sessions/<YYYYMMDD-HHMMSS>-<6hex>/`。可以先浏览：

```bash
ls -R /tmp/sl-demo-home/sessions/*/
```

## 6. 接入真实模型（可选）

准备好真实 API key 后，最简单的入口是：

```bash
shellloom login openai      # 或 shellloom login anthropic / deepseek ...
mkdir -p /tmp/sl-first && cd /tmp/sl-first
"$REPO/build/bin/shellloom" -p "创建 hello.txt，内容为 hello，然后运行 cat hello.txt 确认"
```

这里的 `$REPO` 需要指向仓库根目录（新开终端时重新设置）。不同提供方、模型与自定义端点的配置方法见 [第 2 章](02-models-and-providers.md)。

> 安全提醒：ShellLoom 没有沙箱，模型执行的命令拥有你的全部权限。第一次用真实模型时，请在不重要的目录里试用，并只授予必要的密钥。

## 7. 本章验收与练习

- [ ] `make` 生成 `build/bin/shellloom`，`make test` 全部通过；
- [ ] `bash tutorials/examples/01-offline-quickstart.sh` 能输出 `All done. Created proof.txt.`，且工作目录生成 `hello` 的 `proof.txt`；
- [ ] 在会话目录里找到 `transcript.json`、`.state/meta.json` 与 `log/outputs/t001_c1.txt`。

练习：把手动命令里的假模型场景从 `basic` 换成 `final_only`，观察工具调用次数与请求数的变化（`final_only` 一次请求就返回最终回复）。

下一章：[02 模型与服务提供方](02-models-and-providers.md)
