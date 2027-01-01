# 02 模型与服务提供方

本章目标：弄清 ShellLoom 支持的三种模型协议、如何保存与使用 API key、如何切换模型/服务提供方，以及 effort、费用与限额在哪里配置。

## 1. 三种协议

ShellLoom 只实现三种请求格式，用 `--provider` 或会话配置里的 `provider` 选择：

| provider | 默认 API 地址 | 实际请求 | 默认密钥环境变量 | 默认模型 |
|---|---|---|---|---|
| `openai-responses` | `https://api.openai.com/v1` | `POST {api_base}/responses` | `OPENAI_API_KEY` | `gpt-6.1-sol` |
| `anthropic` | `https://api.anthropic.com` | `POST {api_base}/v1/messages` | `ANTHROPIC_API_KEY` | `claude-opus-5-5` |
| `openai-chat` | 无（必须显式指定） | `POST {api_base}/chat/completions` | 无（用 `--api-key-env` 指定） | 无（必须用 `--model` 指定） |

`openai-responses` 兼容 DeepSeek 官方 Responses API（`https://api.deepseek.com`，详见第 7 章）；`openai-chat` 兼容大多数 OpenAI Chat Completions 风格的服务（Kimi、GLM、MiniMax、Qwen、OpenRouter、Groq、Mistral 等，也仍可用于 DeepSeek）。模型名称必须与服务商一致。

## 2. 保存 API key：`login` / `logout` / `status`

```bash
shellloom login                  # 列出内置服务与对应的环境变量
shellloom login deepseek --default
```

输入密钥时终端不会回显。密钥保存在 `~/.shellloom/auth.json`（权限 `0600`），不会写入日志或 transcript。`--default` 会把该服务写成新会话的默认提供方；在尚未配置默认提供方时，不带 `--default` 也会成为默认。

查看状态与退出：

```bash
shellloom status                 # 显示 home、默认提供方/模型、API key 状态、会话数
shellloom logout deepseek        # 删除已保存的 DeepSeek key；不带参数则删除全部已保存 key
```

### 环境变量优先

同一个变量名，**环境变量优先于 `auth.json`**。例如 `export DEEPSEEK_API_KEY=...` 会覆盖保存的 DeepSeek key。`SHELLLOOM_HOME` 可以把整个配置目录换到别处（测试与教程示例就是这么隔离的）。

## 3. 内置服务预设

`login` 可用的服务名（来自 `src/cli/main.c` 的 `SERVICES` 表）：

| 服务名 | 协议 | 密钥环境变量 | API 地址 | 预设模型 |
|---|---|---|---|---|
| `openai` | openai-responses | `OPENAI_API_KEY` | `https://api.openai.com/v1` | `gpt-6.1-sol` |
| `anthropic` | anthropic | `ANTHROPIC_API_KEY` | `https://api.anthropic.com` | `claude-opus-5-5` |
| `openrouter` | openai-chat | `OPENROUTER_API_KEY` | `https://openrouter.ai/api/v1` | `anthropic/claude-opus-5.5` |
| `aimlapi` | openai-chat | `AIMLAPI_API_KEY` | `https://api.aimlapi.com/v1` | `anthropic/claude-opus-5.5` |
| `gemini` | openai-chat | `GEMINI_API_KEY` | `https://generativelanguage.googleapis.com/v1beta/openai` | `gemini-4-neon` |
| `deepseek` | openai-responses | `DEEPSEEK_API_KEY` | `https://api.deepseek.com` | `deepseek-flash` |
| `kimi` | openai-chat | `MOONSHOT_API_KEY` | `https://api.moonshot.ai/v1` | `kimi-k3.1-pro` |
| `kimi-cn` | openai-chat | `MOONSHOT_API_KEY` | `https://api.moonshot.cn/v1` | `kimi-k3.1-pro` |
| `qwen` | openai-chat | `DASHSCOPE_API_KEY` | `https://dashscope-intl.aliyuncs.com/compatible-mode/v1` | `qwen3.8-max` |
| `qwen-cn` | openai-chat | `DASHSCOPE_API_KEY` | `https://dashscope.aliyuncs.com/compatible-mode/v1` | `qwen3.8-max` |
| `zai` | openai-chat | `ZAI_API_KEY` | `https://api.z.ai/api/paas/v4` | `glm-5.3` |
| `zhipu` | openai-chat | `ZHIPU_API_KEY` | `https://open.bigmodel.cn/api/paas/v4` | `glm-5.3` |
| `minimax` | openai-chat | `MINIMAX_API_KEY` | `https://api.minimax.io/v1` | `MiniMax-M3` |
| `minimax-cn` | openai-chat | `MINIMAX_API_KEY` | `https://api.minimax.cn/v1` | `MiniMax-M3` |
| `xai` | openai-chat | `XAI_API_KEY` | `https://api.x.ai/v1` | `grok-4.7` |
| `groq` | openai-chat | `GROQ_API_KEY` | `https://api.groq.com/openai/v1` | `openai/gpt-oss-120b` |
| `mistral` | openai-chat | `MISTRAL_API_KEY` | `https://api.mistral.ai/v1` | `mistral-large-4` |

预设只是方便起步；服务商更新模型后，用 `--model` 或会话里的 `/model` 换成你账号可用的名称即可。DeepSeek 预设使用官方 Responses API：请求 `POST https://api.deepseek.com/responses`，文档模型为 `deepseek-flash` 与 `deepseek-v4-pro`（注意地址不带 `/v1`）。ShellLoom 会自动省略 DeepSeek 不支持的字段并适配纯文本 reasoning。

### 网关按模型选择协议

若你通过 LiteLLM 这类网关用一个 key 访问多种模型，可在 `~/.shellloom/config.json` 中设置：

```json
{
  "gateway": {
    "api_base": "http://127.0.0.1:4000/v1",
    "api_key_env": "GATEWAY_API_KEY",
    "accounts": {"gw-": "team-a"},
    "model_providers": {"private-*": "openai-chat", "team-writer": "anthropic"}
  },
  "model": "gw-claude-opus-5-5"
}
```

新建会话与交互式 `/model` 会按模型名选择协议：包含 `claude-` 用 Anthropic（地址去掉末尾 `/v1`），Gemini/DeepSeek/Kimi/Qwen/GLM/MiniMax/Grok/Mistral 等家族用 Chat Completions，其余用 Responses；`model_providers` 支持精确 ID 与以 `*` 结尾的最长前缀规则并优先于默认家族规则。显式 `--provider` 会禁用网关路由。

## 4. 通过 CLI 选择协议与模型

新建会话时可直接覆盖：

```bash
# DeepSeek（官方 Responses API；内置 deepseek 预设已使用此配置）
SHELLLOOM_HOME=/tmp/sl-demo-home DEEPSEEK_API_KEY=sk-... \
  ./build/bin/shellloom --provider openai-responses \
    --api-base https://api.deepseek.com \
    --api-key-env DEEPSEEK_API_KEY \
    --model deepseek-flash \
    -p "列出当前目录的文件"

# 仍想走 Chat Completions：
# ./build/bin/shellloom --provider openai-chat --api-base https://api.deepseek.com/v1 \
#   --api-key-env DEEPSEEK_API_KEY --model deepseek-v4-pro ...
```

可用参数：

| 参数 | 作用 |
|---|---|
| `--provider NAME` | `openai-responses`、`anthropic`、`openai-chat`（仅用于新会话） |
| `--api-base URL` | API 基础地址（仅用于新会话，写入会话配置） |
| `--model NAME` | 模型名；续跑时也会覆盖并保存到会话配置 |
| `--effort LEVEL` | `none`/`low`/`medium`/`high`/`xhigh`/`max`；续跑时同样生效并保存 |
| `--api-key-env VAR` | 从哪个环境变量读取 key（仅用于新会话） |

> 自定义 `--api-base` 时，请显式传入 `--api-key-env`：默认的提供方环境变量只在官方地址下自动生效，避免把官方 key 发到第三方地址。

> **续跑时的覆盖范围**：`-c`、`--resume`、`--fork` 选中已有会话时会沿用会话 `config.json` 中保存的 `provider`、`api_base` 与 `api_key_env`，命令行只有 `--model` 与 `--effort` 会覆盖并写回会话配置。如果会话里记录的地址已经失效（例如之前指向临时端口），用 `--api-base` 不会改变它；请在交互里用 `/provider` 切换，或直接编辑该会话的 `config.json`，也可以新建会话。

## 5. 离线验证三种协议

`build/tests/fake_server` 会按请求路径选择协议，所以可以用它分别跑通 Responses、Chat、Anthropic。每个实例独立计数，第一次请求返回工具调用，第二次返回最终回复：

```bash
make build/bin/shellloom build/tests/fake_server
REPO="$(pwd)"
mkdir -p /tmp/sl-home /tmp/sl-chat /tmp/sl-anth

# Chat Completions：/v1/chat/completions
./build/tests/fake_server 18766 basic /tmp/sl-chat.log & CHAT_PID=$!
( cd /tmp/sl-chat && SHELLLOOM_HOME=/tmp/sl-home OPENAI_API_KEY=dummy \
  "$REPO/build/bin/shellloom" --provider openai-chat --model fake-chat \
    --api-base http://127.0.0.1:18766/v1 --api-key-env OPENAI_API_KEY \
    -p "make chat.txt" )
cat /tmp/sl-chat/chat.txt        # chat-ok
kill $CHAT_PID

# Anthropic Messages：/v1/messages
./build/tests/fake_server 18767 basic /tmp/sl-anth.log & ANTH_PID=$!
( cd /tmp/sl-anth && SHELLLOOM_HOME=/tmp/sl-home ANTHROPIC_API_KEY=dummy \
  "$REPO/build/bin/shellloom" --provider anthropic --model fake-claude \
    --api-base http://127.0.0.1:18767 --api-key-env ANTHROPIC_API_KEY \
    -p "make anth.txt" )
cat /tmp/sl-anth/anth.txt        # anth-ok
kill $ANTH_PID
```

上面的离线运行共用同一个 `SHELLLOOM_HOME=/tmp/sl-home`，因此 `shellloom sessions --all` 能看到它们。请求日志（`/tmp/sl-chat.log` 等）中可以用 `grep '^POST'` 看到实际路径。

## 6. 推理强度（effort）

- 默认是 `high`；`--effort low`、`/effort xhigh` 等可调整。
- 上游的 `persistent` 在本实现中会回退为 `high`。
- Responses 协议把 effort 写入 `reasoning.effort`（DeepSeek 接受 `none`/`low`/`high`/`max`，并把 `medium`/`xhigh` 映射到 `high`）；Chat 协议按主机与模型映射到各厂商字段；Anthropic 协议在本实现中不发送 effort / thinking 配置（只回传模型返回的 thinking 块）。细节在 `src/provider/provider.c`。

## 7. 费用、上下文窗口与限额

- 内置模型表（`src/generated/tables.h`）包含 53 个模型的价格（含长上下文阶梯价）与 62 个模型的上下文窗口；不在表中的模型仍可运行，只是 `cost_known` 为 false、费用不显示。
- 会话 `.state/meta.json` 记录 `input_tokens`、`cached_tokens`、`output_tokens`、`reasoning_tokens`、`cost_usd` 等。
- `max_turns`：无界面新会话默认 1000；交互新会话默认不限制（`null`）。
- `max_cost_usd`：未设置表示不限；设置后超预算会以 `stopped_max_cost` 停止（如果此前花费未知、无法执行预算，也会以该状态停止并说明原因）。
- `bash_timeout_s`（默认 120）、`tool_output_max_chars`（默认 40000）、`context_window`、`max_output_tokens`、`request_max_retries`（默认 4）、`stream_max_retries`（默认 5）、`stream_idle_timeout_ms`（默认 300000）等都可以写进会话的 `config.json`。
- 全局 `~/.shellloom/config.json` 中的 `model`、`reasoning_effort`、`api_base`、`api_key_env`、`bash_timeout_s`、`request_max_retries` 等字段在新建会话时合并；`max_turns`、`max_cost_usd`、`tool_output_max_chars` 请直接写在会话配置里（完整合并列表见 `src/config/config.c` 的 `USER_SETTING_KEYS`）。Agent 在启动时读取配置，改完后用 `shellloom --resume <ID>` 或 `-c` 继续。
- 若模型不在价格表中，可在会话配置中设置 `pricing_per_token` 覆盖。

## 8. 本章验收与练习

- [ ] 能说出三种 `provider` 的请求路径与默认密钥变量；
- [ ] 用假服务分别跑通 Chat 与 Anthropic 示例，看到 `chat-ok` / `anth-ok`；
- [ ] 执行 `shellloom status` 确认默认提供方与密钥来源。

练习：把 `--effort low` 加到上面的 Chat 示例，然后在假服务请求日志 `/tmp/sl-chat.log` 里找到对应的 effort 字段（以及它被映射成了什么）。

下一章：[03 交互模式与斜杠命令](03-interactive-and-commands.md)
