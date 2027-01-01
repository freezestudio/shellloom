# 05 bash 工具与上下文

本章目标：理解 ShellLoom 唯一的工具 `bash` 的调用约定与边界，以及模型在对话开始前能看到的上下文块（环境、指令文件、技能列表）。

## 1. 唯一的工具：`bash`

工具 schema 由 `src/provider/provider.c` 的 `provider_tools_spec()` 生成：

| 参数 | 类型 | 是否必填 | 说明 |
|---|---|---|---|
| `command` | string | 是 | 交给 `bash -lc` 执行的命令 |
| `timeout_s` | integer | 否 | 秒；1–86400；省略时使用会话配置的 `bash_timeout_s`（默认 120） |
| `description` | string | **仅交互会话** | 给用户看的命令说明，用于工具调用预览；不参与执行 |

执行细节（`src/runtime/agent.c` 的 `tool_bash`）：

- 工作目录：会话配置的 `workdir`，新会话默认是创建时的当前目录；如果目录不存在会先 `mkdir -p`。
- 进程：`fork` 后在独立进程组里执行 `bash -lc "$command"`；stdin 指向 `/dev/null`，stdout 与 stderr 合并。
- 环境：继承当前环境，并额外设置 `SHELLLOOM_SESSION=<会话目录>`。
- 输出文件：完整输出写入 `log/outputs/tNNN_cK.txt`（第 N 回合第 K 个调用），开头带 `$ <command>` 前缀。
- 超时：到期先向进程组发 `SIGTERM`，约 100ms 后 `SIGKILL`；结果末尾追加 `[killed after Ns timeout]`，否则追加 `[exit N, X.Xs]`。
- 返回给模型：完整输出先由 `read_command_output()` 处理（文件超过 4MB 时只保留头尾各 2MB，中间有省略标记，头尾边界会对齐 UTF-8 字符），再按 `tool_output_max_chars`（默认 40000 字节上限）从中间截断（同样回退到 UTF-8 字符边界，不会切断多字节字符），附上完整输出文件路径。
- 取消：`SIGINT` 会终止当前模型流与 bash 进程组；无界面模式退出码 130，未完成的工具调用会以中断说明收尾。
- 错误调用：参数不是合法 JSON 对象、缺少 `command`、`timeout_s` 越界或调用了未知工具时，不会执行任何命令，而是把错误文本作为工具结果返回给模型。

### 长时间任务

工具描述里给出了建议：需要继续运行的后台任务用 `nohup COMMAND > LOG 2>&1 &` 启动，然后在后续回合读取 `LOG`。否则命令会阻塞到结束或超时。

### 一个工具生成结果的样子

模型调用：

```json
{"command": "echo hello > proof.txt && cat proof.txt", "timeout_s": 10}
```

写回 transcript 的工具结果（节选）：

```text
hello
[exit 0, 0.0s]
```

> 再次强调：ShellLoom **没有沙箱**。bash 命令以你的用户身份、你的全部权限运行，执行前不会询问。不要用真实密钥跑不可信的任务；需要隔离时请使用容器或虚拟机。

## 2. 会话开始时注入的上下文块

新会话的第一条用户消息（或 `task.md`）前面会带一个 `<context>` 块，由 `session_context_block()` 生成：

```text
<context>
<environment>
cwd: /path/to/your/project
os: macOS 27.3.1 (arm64)
shell: zsh (commands run in bash -lc)
date: 2027-01-01
git repository: /path/to/your/project
</environment>
<user_instructions path="/home/you/.shellloom/AGENTS.md">
...
</user_instructions>
<project_instructions path="/path/to/your/project/AGENTS.md">
...
</project_instructions>
<skills>
Instructions the person keeps for particular kinds of task, one file each. Read a file when your task matches its description.
- release-checklist: 发布前检查版本号、测试与变更记录；当用户要求发版或生成发布说明时读取本文件。 (/path/to/project/.shellloom/skills/release-checklist/SKILL.md)
</skills>
</context>
```

实际内容会随环境变化；各段含义如下。

### 环境信息

`cwd`、操作系统、`shell`（模型被告知命令由 `bash -lc` 执行）、日期；如果当前目录在 Git 仓库内，还会附上仓库根目录。

### 用户级指令：`~/.shellloom/AGENTS.md`

存在时会注入，对所有项目生效。读取时最多取 40000 字节（按 UTF-8 字符边界截断），超出会附截断说明。适合放个人偏好（语言、代码风格、常用命令）。

### 项目级指令：`AGENTS.md` / `CLAUDE.md`

- 从 Git 仓库根目录（没有 Git 仓库时从当前目录）到当前目录逐级查找 `AGENTS.md`；没有再找回退名字 `CLAUDE.md`。
- 回退名字可以通过全局设置 `instruction_fallbacks`（字符串数组）覆盖；设置后就不再默认包含 `CLAUDE.md`。
- 每个目录只取第一个找到的文件类型；每个文件同样最多取 40000 字符。
- 项目级指令与项目技能**只有在目录被信任后才会加载**。

### 技能列表

按以下顺序扫描 `<目录>/<技能名>/SKILL.md`，从 front matter 读取 `name` 与 `description`：

1. `~/.agents/skills/`
2. `~/.shellloom/skills/`
3. （仅在项目被信任时）Git 仓库根目录的 `.shellloom/skills/`、当前目录的 `.shellloom/skills/`、当前目录的 `.agents/skills/`

同名技能后扫描到的覆盖先扫描到的。`disable-model-invocation: true` 的技能不会出现在 `<skills>` 列表里。列表只包含名字、描述与文件路径；模型需要时用 bash 把文件读出来。

## 3. 信任机制

当目录（或其上级）存在项目指令文件时，首次在新目录启动交互会话会看到：

```text
This folder has instructions for the model (AGENTS.md). Trust this folder and load them? [y/N]
```

- 回答 `y`：信任并加载项目指令与项目技能；
- 回答其他或直接回车：不信任，不加载；
- 决定保存在 `~/.shellloom/config.json` 的 `projects` 对象里，键是 Git 仓库根目录（无 Git 时是目录的真实路径），值为 `trusted` 或 `untrusted`。

**无界面模式不会询问**：只有已经记录为 `trusted` 的目录才加载项目内容；否则 `-p` 会打印提示并只使用环境信息、用户级指令与用户级技能。想信任某个项目，在该目录交互启动一次并回答 `y` 即可。

## 4. 使用示例项目文件

`tutorials/examples/sample-project/` 提供了可直接复制的例子：

```text
tutorials/examples/sample-project/
├── AGENTS.md                                   项目指令示例
└── .shellloom/skills/release-checklist/SKILL.md  技能示例（带 front matter）
```

复制到你自己的项目：

```bash
cp tutorials/examples/sample-project/AGENTS.md /path/to/your/project/AGENTS.md
mkdir -p /path/to/your/project/.shellloom/skills
cp -R tutorials/examples/sample-project/.shellloom/skills/release-checklist \
      /path/to/your/project/.shellloom/skills/
cd /path/to/your/project
shellloom      # 首次会询问是否信任，回答 y
```

技能文件结构：

```markdown
---
name: release-checklist
description: 发布前检查版本号、测试与变更记录；当用户要求发版或生成发布说明时读取本文件。
---

# 发布检查清单
...
```

技能正文就是给模型读的说明；`description` 决定模型什么时候会注意到它。

## 5. 离线观察上下文块

用第 1 章“手动逐步运行”的命令跑一次（不要执行清理步骤），然后查看 `task.md`：

```bash
SD="$(ls -dt /tmp/sl-demo-home/sessions/*/ | head -1)"
sed -n '1,16p' "$SD/task.md"
grep -c '<environment>' /tmp/sl-demo-requests.log   # 至少 1
```

`task.md` 就是“上下文块 + 你的任务文本”；它会原样出现在第一个模型请求里（假服务的请求日志 `/tmp/sl-demo-requests.log` 中也能搜到 `<environment>` 与 `an input_image part`）。

## 6. 本章验收与练习

- [ ] 能说出 `bash` 的必填参数、交互会话额外的必填字段与超时默认值；
- [ ] 知道模型看到的输出被截断后，完整输出保存在哪里；
- [ ] 在 `~/.shellloom/AGENTS.md` 写一条个人偏好（例如“回复保持简洁”），跑一次离线会话，在请求日志里找到它；
- [ ] 在某个项目里复制示例 `AGENTS.md` 与技能，首次交互启动时回答 `y`，确认请求日志包含 `<project_instructions>` 与 `<skills>`。

练习：把示例技能复制到 `~/.shellloom/skills/`（用户级），不信任任何项目也能在 `<skills>` 里看到它；再给它加上 `disable-model-invocation: true` 观察它从列表消失。

下一章：[06 架构走读](06-architecture-walkthrough.md)
