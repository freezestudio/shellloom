# 11 Web 界面与集成

本章目标：启动本机 Web 界面，配置 MCP 服务器，用 ACP 连接编辑器，并了解 ChatGPT OAuth / Google ADC 登录、Persistent reasoning 与运行中插话。

## 1. 本机 Web 界面

```bash
cd your/project
shellloom web                 # 随机端口，打印地址并尝试打开浏览器
shellloom web --port 8787     # 固定端口
shellloom web --no-open       # 不打开浏览器
shellloom web --json          # 打印一行 {"url":"http://127.0.0.1:PORT/","version":"..."}
```

- 只监听 `127.0.0.1`，没有远程访问。
- 左侧列出当前目录/项目关联的会话，可新建、切换、删除；右侧是聊天区。
- 发送消息时服务端用 SSE 流式返回文本、工具开始/结束事件；工具输出展示在可折叠卡片中。
- 顶部可以保存/切换连接 profile；`Undo files` 调用与会话 `/undo` 相同的文件快照回退。
- 在 `~/.shellloom/config.json` 设置 `"next_question": true` 后，回合结束会额外请求一次后续问题建议（低 effort、无工具、15 秒超时），按回合缓存于会话 `.state/suggestion.json`，点击建议会填入输入框。
- Web 会话默认禁用 `request_user_input`，因为当前 Web UI 没有异步提问面板。

## 2. MCP 服务器

MCP 服务器配置在 `~/.shellloom/config.json` 的 `mcp_servers` 中，也可以用命令管理：

```bash
# stdio 服务器（-- 后是启动命令）
shellloom mcp add fs --env ROOT="$PWD" -- node ./my-mcp-server.js
# Streamable HTTP 服务器
shellloom mcp add docs --header "Authorization: Bearer ${DOCS_TOKEN}" --url https://example.com/mcp
shellloom mcp list
shellloom mcp tools fs
shellloom mcp tools fs search --json    # 查看某个工具的 JSON schema
shellloom mcp call fs search '{"query":"AGENTS.md"}'
shellloom mcp remove fs
```

- 环境变量与 HTTP header 中的 `${VAR}` 会从运行 `shellloom mcp` 的环境变量展开。
- 新会话的首次上下文会注入 `<mcp_servers>`，告诉模型有哪些服务器以及如何通过 bash 运行 `shellloom mcp tools/call`；模型不会直接获得 MCP 工具 schema。
- 当前实现每次 `tools/call` 启动一次 stdio 服务器（`--persistent` 会被保存，但不会启用 Unix socket 守护进程）；HTTP 服务器支持 JSON 与 SSE 响应及 `Mcp-Session-Id`，支持 OAuth 登录（`mcp login`/`logout`，元数据发现 + 动态注册 + PKCE 回调 + 刷新）。

## 3. ACP 编辑器集成

`shellloom acp` 在 stdin/stdout 上提供 ACP v1 换行分隔 JSON-RPC；stdout 只输出协议消息，诊断写入 stderr。可以在编辑器配置中把它作为自定义 agent：

```json
{
  "agent_servers": {
    "ShellLoom": {
      "command": "/absolute/path/to/shellloom",
      "args": ["--model", "gpt-6.1-sol", "acp"],
      "env": {"OPENAI_API_KEY": "…"}
    }
  }
}
```

支持 `initialize`、`session/new`、`session/load`（回放历史）、`session/prompt`（文本、资源链接、内嵌文本资源与图片块；流式 `agent_message_chunk` / `agent_tool_call` 更新）与 `session/cancel` 路由。会话写回普通会话目录，仍可用 `shellloom sessions` 查看。当前 ACP 循环同步处理请求：一个回合运行期间不会立即读取后续 `session/cancel`，多个会话并行对话也未实现。

## 4. 登录方式与服务预设

```bash
shellloom login chatgpt                  # 浏览器 PKCE 登录（--no-browser / --port N / --new-account）
shellloom login vertex --project my-proj --default
shellloom login vertex-claude --project my-proj --default
shellloom login bedrock --region us-west-2 --default
shellloom login azure --resource my-resource --deployment my-deployment --default
```

- ChatGPT OAuth 将账号、access/refresh token 存在 `~/.shellloom/auth.json`（权限 0600），临近过期或 401 时自动刷新；`auth: "chatgpt"` 或官方地址下的 `auto` 会使用登录。可用 `SHELLLOOM_AUTH_BASE` 指向测试用认证服务。
- Google Vertex 使用 Google Cloud Application Default Credentials（`gcloud auth application-default login` 生成的 `authorized_user` 文件，也可用 `GOOGLE_APPLICATION_CREDENTIALS` 指定）。Vertex Chat 走 OpenAI 兼容路径，Vertex Claude 走 `:streamRawPredict` 并携带 `anthropic_version: "vertex-2023-10-16"`；`service_account` ADC 未包含。
- `--region/--resource/--project` 用于校验并展开预设地址里的占位符，profile 的 `api_base` 也支持这些占位符。
- GitHub Copilot 登录依赖官方 Copilot Python SDK，按零 Python 运行期依赖的约束未包含。

## 5. Persistent reasoning 与运行中插话

```bash
shellloom --model gpt-6.3-astra --effort persistent
```

Persistent 仅支持无 gateway 的 Responses 连接与 `gpt-6.3-astra`（ChatGPT 登录或 API key 均可）：请求发送 `reasoning.experimental.persistent.deadline = "24h"` 与托管 `clock` 工具，保留并重放 `reasoning_deadline`/`clock_call` 等 timing 条目；服务端返回 `reasoning_deadline_exceeded` 时不重试、不执行工具。交互中可用 `/effort persistent` 切换，`/effort high` 切回固定档位。

在真实终端里，回合运行期间（例如 bash 正在执行）直接键入一行文字并回车，ShellLoom 会显示 `[steer] queued for the next step: ...`，并在下一次模型调用前把它作为用户消息插入上下文。管道模式下不会启动插话读取线程，输入行仍按顺序作为各自命令处理。

## 6. 模型目录自动同步与更新

- 交互会话启动时若 `models.json` 距上次同步超过 24 小时且距上次失败超过 1 小时，会在后台子进程中静默同步 `https://models.dev/api.json`（设置 `"model_catalog_url": null` 可关闭；`SHELLLOOM_NO_CATALOG_SYNC=1` 用于测试/离线禁用）。
- `shellloom models --sync` 可立即同步。
- `shellloom update` 在当前目录（或 `SHELLLOOM_SOURCE_DIR`）是源码检出时执行 `git pull --ff-only` 与 `make`；不是源码检出时提示手动更新。

## 7. 本章验收

- [ ] 运行 `shellloom web --no-open --json`，用浏览器打开输出地址并完成一轮对话；
- [ ] 用 `shellloom mcp add/list/tools/call` 配置并调用一个 MCP 服务器；
- [ ] 在编辑器或手工管道中验证 `shellloom acp` 的 `initialize` 与 `session/new`；
- [ ] 用假认证服务或真实账号理解 `login chatgpt` 的 token 刷新路径；
- [ ] 在 PTY 终端中于 `sleep` 工具执行期间键入一句话，确认它进入下一次模型请求。

下一章：返回 [教程导览](README.md)。
