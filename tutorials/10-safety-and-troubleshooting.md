# 10 安全边界与排障

本章总结 ShellLoom 的安全边界、已知限制和常见问题。记住最重要的一条：**ShellLoom 没有沙箱**。

## 1. 安全模型

- **模型执行任意 shell 命令**：唯一的工具 `bash` 通过 `bash -lc` 在你的工作目录运行命令，继承你的全部用户权限，执行前不会询问。运行不可信任务时请使用容器、虚拟机或专用低权限账号。
- **子进程继承环境**：bash 继承了你的环境变量，并额外得到 `SHELLLOOM_SESSION`。保存在环境变量里的 API key 对模型执行的命令是可见的。
- **`auth.json` 不是对模型的隔离**：密钥保存在 `~/.shellloom/auth.json`（权限 `0600`）且不会写入日志/transcript，但模型以同一用户身份运行，理论上可以通过 bash 读取该文件。不要把“未写入日志”误认为“模型读不到”。
- **环境变量与 hooks 可减少暴露**：`shell_environment_policy` 可在 bash 子进程中过滤 `*KEY*`/`*SECRET*`/`*TOKEN*` 等变量；用户级 `hooks.pre_bash` 可以拦截命令。它们都不是沙箱，不能限制模型直接读取文件。
- **信任提示不是权限控制**：`AGENTS.md` / 项目技能的“是否信任”只决定是否把它们注入上下文，不限制模型执行命令。只信任你熟悉的仓库；恶意仓库的 `AGENTS.md` 可以诱导模型执行危险操作。
- **会话与导出包含明文内容**：`transcript.json`、`log/outputs/`、导出文件包含你的任务、命令输出与模型回复，可能含有密钥或敏感数据。分享/提交前请检查；默认导出的 `shellloom-session.md` / `.html` 已在 `.gitignore` 中，但自定义文件名不在保护范围内。
- **日志不是防篡改证据**：`journal.jsonl` 与 `meta.json` 用于恢复和审计，不是安全边界；模型可以修改 transcript（这是它的设计特性）。
- **模型可能不准确**：最终回复由模型生成，重要结果请自行验证（这也是测试与计量存在的原因）。

安全的默认做法：

1. 用 `shellloom login` 保存 key（隐藏输入），不要把 key 写进 `AGENTS.md`、任务文本或 transcript；
2. 在一次性目录或容器中运行不熟悉的任务；
3. 用 `SHELLLOOM_HOME` 为演示/测试使用临时配置目录（本书所有离线示例都这么做）；
4. 只授予必要的 key，并限制额度（如在服务商侧设置预算）；
5. 运行前用 `git status` 确认工作区干净，便于观察模型改动。

## 2. 已知限制（常见于排障）

| 限制 | 影响与应对 |
|---|---|
| 没有沙箱 | 见上文；自行用容器/虚拟机隔离 |
| 压缩默认关闭 | 可用 `compaction.enabled` 开启滚动摘要；关闭时在窗口边缘或 overflow 时只做一次兜底摘要，仍不够则以 `context_full` 结束 |
| 文件快照、撤销与 worktree 为简化实现 | 每回合快照保存在会话私有 `.state/snapshots.git`，`/undo`/`/rewind` 检测回合结束后的外部修改并默认拒绝覆盖（`--force` 覆盖，不能做行级三方合并）；`--worktree` 需要系统 `git`，合并冲突会自动 abort，Web UI 没有 Git 分支面板 |
| 登录方式有限 | 支持 ChatGPT OAuth（浏览器 PKCE）、Google ADC `authorized_user`（Vertex Chat/Claude）、Bedrock/Azure 预设与 API key；GitHub Copilot（官方 SDK 依赖 Python）与 Google `service_account` ADC 未包含 |
| Web / ACP / MCP 为简化实现 | `web` 仅绑定 `127.0.0.1` 且同步顺序处理请求，Web 会话禁用 `request_user_input`，未渲染 Markdown 图片；MCP 支持 stdio/HTTP 工具与资源/提示词调用，HTTP OAuth 登录已实现，但不含持久守护进程；ACP 为同步单会话循环，运行中取消不会立即读取 |
| 仅 HTTP SSE（可关流式用 JSON） | 无 WebSocket 传输；终端运行中插话按队列在下一模型步骤生效，而非 WebSocket 实时 `response.steer` |
| 交互输入图片依赖路径或系统剪贴板工具 | 输入或粘贴本地图片路径会自动冻结为附件；`Ctrl-V` 需要 macOS 的 `pngpaste`/`osascript` 或 Linux 的 `wl-paste`/`xclip`，也可手工在 transcript 中加入 `input_image` 条目 |
| 原生 Windows 不支持 | 需要 macOS 或 Linux |
| transcript 为规范 Responses 格式 | 上游 FreeHand 的会话目录不能直接读取 |
| `unbounded_connection_retries` 已解析但当前未生效 | 连接重试仍受 `request_max_retries` / `stream_max_retries` 限制 |
| 工具输出按字节上限截断 | 截断会回退到 UTF-8 字符边界，不切断多字节字符；完整输出在 `log/outputs/` |

更完整的“与上游 FreeHand 的差异”对照见 [根 README](../README.md)。

## 3. 自检：`doctor` 与 `status`

```bash
shellloom doctor
shellloom status
```

`doctor` 检查：配置目录是否可写、`config.json` 是否可读、bash 是否可用、git 版本（可选，只警告）、libcurl 版本，以及已配置的凭据。`status` 显示 home、设置与密钥文件路径、默认提供方/模型、各 API key 是来自环境变量还是 `auth.json`，以及会话数量。

## 4. 常见问题排查

### 构建失败：找不到 `curl/curl.h` 或链接不到 curl

安装 libcurl 开发包后重试（Ubuntu/Debian：`sudo apt-get install libcurl4-openssl-dev`）。没有 `pkg-config` 时会回退到 `-lcurl`，此时请确保库搜索路径正确，或设置 `CFLAGS` / `LDLIBS`。

### `Not signed in. One of these sets ShellLoom up...`

为对应提供方保存 key（`shellloom login openai` / `shellloom login anthropic`）或设置环境变量。自定义 `--api-base` 时必须显式传 `--api-key-env VAR`（见第 2 章）。

### `A chat-completions session needs a model: pass --model NAME`

`openai-chat` 没有默认模型。加上 `--model`（交互会话用 `/model NAME` 切换，但创建前仍需先给出模型）。

### DeepSeek 使用哪个协议与地址？

内置 `shellloom login deepseek` 使用官方 Responses API：`provider: openai-responses`、`api_base: https://api.deepseek.com`（请求 `POST /responses`，不要加 `/v1`）、模型 `deepseek-flash` 或 `deepseek-v4-pro`。ShellLoom 会对 DeepSeek 自动省略不支持的字段并按纯文本 reasoning 内容往返；如果手动指定的地址带了 `/v1`，请改为不带 `/v1` 的官方地址。仍想使用 Chat Completions 时显式传 `--provider openai-chat --api-base https://api.deepseek.com/v1` 即可。

### 明明保存了 key 还是 401 / 认证失败

环境变量优先于 `auth.json`：检查当前 shell 是否设置了一个旧/错误的同名变量（如 `DEEPSEEK_API_KEY`）；用 `shellloom status` 看密钥来源；必要时 `shellloom logout <service>` 后重新 `login`。同时确认 `--api-base` 与 `--provider` 匹配该服务。

### `This folder is not trusted, so its AGENTS.md and project skills are left out`

无界面模式不会询问信任。到该目录交互启动一次 `shellloom` 并回答 `y`（决定按 Git 仓库根记录在 `~/.shellloom/config.json` 的 `projects` 中），之后 `-p` 就会加载项目指令与技能。也可以不加载，只依赖用户级 `~/.shellloom/AGENTS.md`。

### `This session is being used by another shellloom process.`

同一会话目录被另一个进程加了 `flock` 锁（可能是并发的 shellloom）。等待它结束，或确认进程状态后再操作；不要直接删除 `.state/lock`。

### `SHELLLOOM_SESSION is not a session directory` / `missing config.json` / `missing task.md`

容器式运行要求 `SHELLLOOM_SESSION` 指向已经存在的会话目录，并且其中至少有 `config.json` 与 `task.md`（`prompt.md` 缺失时会自动写入默认提示词）。缺失时 ShellLoom 会立即失败而不是创建目录或发起网络请求；在 `--json` 下错误通过 `result` 事件报告且 stderr 为空。请先把所需文件复制进该目录，再重新运行。

### 续跑后仍然连到旧地址，或 `--api-base` 不生效

`-c` / `--resume` / `--fork` 选中已有会话时会沿用会话 `config.json` 中的 `provider`、`api_base`、`api_key_env`；续跑时命令行只有 `--model` 和 `--effort` 会覆盖并写回。要切换协议或 API 地址，请在交互里用 `/provider`、直接编辑会话配置，或新建会话。

### `--json` 的 stderr 有输出，或者没有看到 `result` 事件

无界面运行中的错误（认证失败、缺少模型、无效 `SHELLLOOM_SESSION`、续跑找不到会话等）只输出 `result` 事件，stderr 保持为空；`--fork` 的提示也不会打印到 stderr。命令行参数用法错误，以及在交互模式下使用 `--json`，仍按普通 CLI 错误打印到 stderr 并返回 2，不产生 JSON 事件。

### `No earlier session in this directory to resume.` / `sessions` 列表为空

会话是按创建时的真实工作目录（worktree 会话则按 `project` 原项目目录）匹配的，且受 `SHELLLOOM_HOME` 影响。用 `shellloom sessions --all` 查看全部会话及其 `cwd`；确认你用的 `SHELLLOOM_HOME` 与创建会话时一致。`-c` 在无界面模式下找最近任意会话，在交互模式下只找最近的交互会话。

### 429 / 5xx 没有重试或一直失败

429 只有在错误码是限流类或带 `Retry-After` 头时才会自动重试；401/403/404、`invalid_api_key`、`insufficient_quota`、`usage_limit_reached` 等不会重试。检查 `meta.json` 的 `throttle_waits`、`log/harness.log` 中的 `[retry ...]` 提示。

### 上下文满了（`context_full`）

默认使用模型自管上下文，但会在窗口边缘或 API 报 overflow 时尝试一次兜底摘要；也可在会话/全局 `config.json` 中开启 `compaction.enabled` 与 `threshold_tokens`/`keep_recent_tokens`。压缩会把原始 transcript 归档到 `log/outputs/compaction-*.json`；摘要本身也有成本且可能丢失细节。也可以继续用 `/context`（或直接编辑 `transcript.json`）手工精简上下文、减少工具输出长度，或开新会话；仍不够时换用上下文窗口更大的模型。

### 费用显示为未知

模型不在内置价格表中时 `cost_known` 为 false。可在会话配置中设置 `pricing_per_token` 覆盖，或仅把它当作参考信息；`max_cost_usd` 在费用未知时无法可靠执行，会以 `stopped_max_cost` 停止并说明原因。

### 交互里 Ctrl-C 后没有退出

Ctrl-C 只打断当前回合或清空当前行，不退出程序；用 `/quit`、`/exit` 或空行上的 Ctrl-D。无界面模式的 `SIGINT` 会让进程以 130 退出并收尾 transcript。

### `make test` 失败

先确认基线环境：`make clean && make test`。端到端测试使用本机端口，请确认 `18600` 起的端口与 PTY 测试的 `18999` 未被占用；没有 `python3` 时会自动跳过 PTY 用例（检查数少 1）。失败的用例名会打印 `FAIL [name] ...`，按名称在 `tests/e2e/run_tests.sh` 中定位对应小节。

## 5. 本章验收

- [ ] 能向别人解释 ShellLoom 的安全边界以及为什么 `auth.json` 仍可能被模型读取；
- [ ] `shellloom doctor` 在你的机器上通过（未配置 key 时只显示 info，不算失败）；
- [ ] 遇到 401、缺少模型名、会话锁、未信任目录这四类问题时能按本章定位。

回到 [教程导览](README.md)，或回到 [项目 README](../README.md) 查看完整命令与上游对照。
