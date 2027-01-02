# 03 交互模式与斜杠命令

本章目标：在终端里使用 ShellLoom 交互会话，掌握斜杠命令、会话续跑/恢复/分叉，以及用假模型服务离线和它对话。

## 1. 启动交互模式

```bash
cd your/project
shellloom                        # 新建交互会话
shellloom "fix the failing test"  # 带首条消息启动
```

在真实终端（stdin/stdout 都是 TTY）下，ShellLoom 会进入**全屏 TUI**：顶部标题栏、可滚动对话区、底部输入区与状态栏。标题栏显示版本、provider、worktree 分支（如有）与会话 ID；状态栏显示当前模型、effort、上下文用量、费用、回合号，以及运行中的阶段与计时。首次进入的对话区会给出会话、工作目录与 API 地址提示（上下文区、工作目录、API 地址）：

```text
 shellloom 0.1.0 · openai-responses                      20270101-110942-bcfe00
  shellloom 0.1.0 · session 20270101-110942-bcfe00
  workdir /path/to/your/project
  api     https://api.openai.com/v1
  输入消息开始对话；/help 查看命令，? 查看快捷键，Ctrl-C 中断运行中的回合。
...
────────────────────────────────────────────────────────────────────────────────
> 输入消息 · / 命令 · @ 文件 · ? 快捷键
 Ready · Enter 发送 · ? 快捷键      gpt-6.1-sol · high · ctx 0/500.0k · $0.00 · turn 0
```

如果 stdin 或 stdout 不是 TTY（例如 `printf ... | shellloom` 或重定向输出），则自动退回逐行管道模式，斜杠命令、`!command` 与对话流程保持一致，但不会绘制全屏界面。

如果当前目录（或其父目录）有 `AGENTS.md` / `CLAUDE.md`，首次进入会询问是否信任该目录，见 [第 5 章](05-bash-tool-and-context.md)。

### 续跑、恢复与分叉

| 命令 | 行为 |
|---|---|
| `shellloom -c` | 继续当前目录最近的**交互**会话；没有则以新会话开始 |
| `shellloom -c -p "next task"` | 无界面继续当前目录最近的会话（不区分交互/无界面） |
| `shellloom --resume ID` | 按会话 ID 前缀恢复；无参数时在交互模式下取最近交互会话 |
| `shellloom --resume --fork` | 先把选中的会话复制一份，再在副本里继续（原会话不受影响） |
| `shellloom --worktree=BRANCH` | 新建会话：在当前 Git 仓库的链接工作树与新分支中运行（裸 `--worktree` 自动生成 `shellloom-<时间>-<随机>` 分支）；需要系统 `git`，不能与 `--resume`/`-c`/`--fork` 同用 |

会话 ID 形如 `20270101-110942-bcfe00`，可以用 `shellloom sessions` 查看，`--resume` 接受唯一前缀。续跑/恢复/分叉选中已有会话时沿用会话配置里的 `provider`、`api_base` 与 `api_key_env`，命令行只有 `--model` 和 `--effort` 会在续跑时生效；换协议或地址请用 `/provider` 或编辑会话配置（见第 2 章）。

worktree 会话的 `session.json` 会记录 `project`（原项目目录）与 `worktree.branch`/`worktree.base`，工作目录指向 `~/.shellloom/worktrees/<repo>/` 下的链接工作树；在主项目目录运行 `shellloom sessions` 或 `-c` 也能找到该会话。合并提交后的分支用 `shellloom worktree merge <ID>` 或交互 `/worktree merge`（工作树或主目录有未提交改动时拒绝，冲突会自动 abort 并保持主目录不变）；`shellloom worktree remove <ID> [--force]` 移除工作树但保留分支。

## 2. 斜杠命令

输入以 `/` 开头的命令；其他任何文本都会作为用户消息发给模型。

| 命令 | 作用 |
|---|---|
| `/help`（或 `?`） | `/help` 在对话区显示命令列表；输入 `?` 或 `/keys` 打开快捷键弹窗（TUI） |
| `/model [NAME]` | 不带参数显示当前模型与上下文窗口；带参数切换模型并保存到会话 |
| `/profile [NAME\|list\|save NAME]` | 列出、切换或保存 `~/.shellloom/config.json` 中的命名连接 profile；切换会更新当前会话并设为 active profile |
| `/provider [NAME] [API_BASE]` | 不带参数显示当前协议与地址；带参数切换 `openai-responses`/`anthropic`/`openai-chat` |
| `/effort [LEVEL]` | 显示或设置 `none`/`low`/`medium`/`high`/`xhigh`/`max`/`persistent`（`persistent` 仅支持 `gpt-6.3-astra` 且无 gateway 的 Responses 连接）；TUI 不带参数时打开选择器 |
| `/theme [dark\|light\|auto]` | TUI 主题，不带参数时打开选择器；写入 `~/.shellloom/config.json` 的 `theme` |
| `/thinking [titles\|full\|off]` | TUI 中推理/思考内容的显示方式，不带参数时打开选择器；写入 `show_thinking` |
| `/diff [PATH\|all]` | 在对话区显示当前工作目录的 `git diff` 输出（需要 Git 仓库） |
| `/copy [N\|code]` | 把最近一条助手回复（第 N 条或代码块）复制到系统剪贴板 |
| `/rename [TITLE]` | 查看或设置当前会话标题（写入 `session.json`） |
| `/skills` | 列出当前目录可见的技能及来源 |
| `/mcp` | 列出 `~/.shellloom/config.json` 中配置的 MCP 服务器 |
| `/keys` | 打开快捷键弹窗 |
| `/resume [前缀]` | 打开可搜索的会话选择器并切换会话；给出唯一前缀时直接恢复 |
| `/new [标题]` | 以当前连接/模型配置在当前目录新建会话并切换 |
| `/fork`、`/clone` | 复制当前会话并切换到副本 |
| `/tree` | 以树形（按 fork 来源缩进）浏览并切换会话 |
| `/compact` | 立即请求模型压缩当前上下文（失败/无可压缩会提示） |
| `/reload` | 重新加载全局设置、快捷键、主题与系统提示词 |
| `/settings` | 打开可搜索的设置菜单（主题、思考显示、默认展开输出、滚轮行数、鼠标支持） |
| `/context` | 用 `$EDITOR` 打开 `transcript.json`，你的修改在下一次模型调用前生效 |
| `/undo [--force]` | 用会话私有 git 快照把工作目录恢复到上一条消息之前（新增文件删除、修改/删除文件还原）；可连续 `/undo` 继续往前回退；若回合结束后文件又被外部修改会拒绝覆盖并提示，`--force` 强制覆盖；需要系统 `git` |
| `/rewind [--force]` | 在 `/undo` 恢复文件的同时，把 transcript 也回退到上一条用户消息之前（移除该消息及其回合产生的条目）；外部修改冲突规则同 `/undo` |
| `/worktree [merge]` | 显示本会话的链接工作树路径、项目目录、分支与基础提交；`merge` 把已提交的分支合并回主目录当前分支 |
| `/export [FILE]` | 导出会话为 Markdown；`FILE` 以 `.html`/`.htm` 结尾（或写 `/export html`）时导出 HTML；默认 `shellloom-session.md` |
| `/cost` | 显示当前状态行与模型/工具调用计数 |
| `/status` | 显示会话路径、模型、协议、地址、工作目录、回合/条目数与密钥变量名 |
| `/quit`、`/exit` | 离开会话 |
| `!command` | 在本机 shell 运行命令，把输出作为上下文分享给模型（下一次消息时可见） |
| `!!command` | 只运行命令并显示输出，不分享给模型 |
| `/init`、`/review` | 内置用户命令：分别展开为“检查仓库并写 AGENTS.md”与“审查未提交改动”的模型请求 |
| `/name [参数]` | 展开 `~/.shellloom/commands/NAME.md`、项目 `.shellloom/commands/NAME.md`（受信任时）或同名技能；`$ARGUMENTS` 会被参数替换。消息中内联的 `/skill-name` 也会追加技能提示 |

说明：

- 输入 `/` 开头的命令时会出现补全弹窗（内置命令、用户命令与技能名），`↑/↓` 选择候选、`Tab` 采纳；输入 `/profile ` 后补全 profile 名；输入 `@` 补全当前目录文件路径（跳过 `.git`、`node_modules` 等目录）。`Esc` 关闭弹窗。
- 消息中直接写（或粘贴/拖入）存在的本地图片路径（`.png`/`.jpg`/`.jpeg`/`.gif`/`.webp`，含空格时用引号）会自动冻结到会话 `image-blobs/` 并作为图片附件发送。
- TUI 输入框支持多行：`Alt-Enter` / `Ctrl-J` 换行，bracketed paste 保留换行并作为同一条消息发送；`Ctrl-V` 会尝试读取系统剪贴板图片（macOS `pngpaste`/`osascript`，Linux `wl-paste`/`xclip`），并把保存后的路径插入输入框。
- `/undo` 只恢复文件，不改写对话；它会在 transcript 中追加说明让模型知道文件被回退。`/rewind` 则同时回退文件与对话到上一条用户消息之前。快照保存在会话 `.state/snapshots.git`，在会话配置中设置 `"snapshots": false` 可关闭。
- 回合运行期间在 TUI 输入的文本不会丢：它们会排队并在下一个模型步骤前作为用户消息插入当前对话（显示 `[steer] queued for the next step: ...`），状态栏显示待处理队列；`Ctrl-C` / `Esc` 中断整个回合（未完成的工具块会标记中断）。管道/脚本输入的下一行不会被当作插话，仍按顺序作为下一条命令处理。
- 模型调用 `request_user_input` 时，TUI 会在对话区显示问题卡片：`↑/↓` 选择选项、数字键直接选择、`Enter` 采纳选项或提交自由文本、直接输入自定义回答、`Esc` 跳过；多道题逐题回答，回答会回传给模型。
- 主题（`theme`）与思考显示（`show_thinking`）保存在全局设置中；TUI 历史保存在 `~/.shellloom/tui_history`。
- `next_question` 是 Web 界面设置；终端会话不受影响。第 11 章介绍 `shellloom web`、`mcp`、`acp` 与 ChatGPT OAuth / Google ADC 登录。
- 连接 profiles 也可在命令行用 `--profile NAME` 指定（覆盖 `active_profile`；续跑会话同样生效），例如在 `~/.shellloom/config.json` 中定义 `profiles.deepseek` 后运行 `shellloom --profile deepseek`。
- worktree 会话中的 `!command`、bash 工具、文件快照都在链接工作树目录内执行；`/worktree merge` 只合并已提交的提交，因此请先在会话里提交改动（例如 `!git add -A && git commit -m "..."`）。
- `/status` 里的 `api key:` 显示的是**变量名**（如 `OPENAI_API_KEY`），不会显示密钥本身。
- 切换模型会写入一条 `[harness] the person switched the model ...` 提示到 transcript，让模型知道配置变了；同时 `log/journal.jsonl` 会记录 `api_switch` 事件，其中 `before`/`after` 分别是旧模型名和新模型名（`/provider` 的 `before`/`after` 则是旧/新协议名）。
- `/provider` 切换协议后 API key 环境变量会被重置；使用自定义地址时请退出后用 `--api-key-env` 重新开始，或在会话配置里设置。

## 3. 键盘与中断

TUI 快捷键（输入 `?` 或 `/keys` 可随时查看）：

| 按键 | 行为 |
|---|---|
| `Enter` | 发送；回合运行时把输入排队为 steer |
| `Alt-Enter` | 空闲时换行；回合运行时把输入排队为 follow-up（回合结束后自动作为下一条用户消息发送） |
| `Ctrl-J` / `Shift-Enter` | 在输入框中换行 |
| `↑` / `↓` | 浏览历史或移动多行光标；补全弹窗打开时选择候选 |
| `Tab` / `Shift-Tab` | 采纳当前补全候选 / 切换上一个候选 |
| `Ctrl-A` / `Ctrl-E` | 行首 / 行尾 |
| `Ctrl-K` / `Ctrl-U` / `Ctrl-W` | 删除到行尾 / 行首 / 前一个词 |
| `Ctrl-R` | 增量搜索历史；`Enter` 采纳、`Esc` 取消 |
| `Ctrl-F` | 搜索面板：实时匹配计数、当前匹配预览、`Enter` 下一个 / `Shift-Enter` 上一个、当前匹配高亮、`Esc` 关闭 |
| `Ctrl-T` | 在 `titles` / `full` / `off` 间切换思考内容显示 |
| `Alt-↑` | 有排队消息时把最后一条（follow-up 或尚未消费的 steer）取回输入框；否则跳到上一条用户消息 |
| `Alt-↓` | 跳到下一条用户消息 |
| `PgUp` / `PgDn` | 滚动对话（滚到底部后继续跟随流式输出） |
| `Ctrl-O` | 展开 / 折叠工具输出 |
| `Alt-P` | 打开模型选择器 |
| `Ctrl-G` / `Ctrl-X Ctrl-E` | 用 `$VISUAL`/`$EDITOR` 编辑当前输入 |
| 鼠标滚轮 / 点击 | 滚轮滚动对话或选择器；点击弹窗条目选择/确认（可在 `/settings` 关闭鼠标捕获以恢复终端原生选择） |
| `Ctrl-L` | 重绘屏幕 |
| `Ctrl-Z` | 挂起到 shell（`fg` 返回后恢复界面） |
| `Ctrl-C` / `Esc` | 回合运行时中断当前回合；空闲时清空输入 / 关闭弹窗 |
| `Ctrl-D` | 输入为空时退出；回合运行中需连续按两次 |

- 取消/中断：Ctrl-C 或 Esc 会打断模型流与 bash 子进程组、收尾 transcript 并恢复空闲状态；外部 `SIGINT` 同样取消当前回合。无界面模式收到 `SIGINT` 时退出码为 130，未配对的工具调用会被关闭并在 transcript 中记录中断。
- 快捷键可在 `~/.shellloom/keybindings.json` 中按动作 ID 重映射（字符串或字符串数组，空数组表示禁用该动作）：支持 `app.interrupt`、`app.clear`、`app.exit`、`app.suspend`、`app.editor.external`、`app.model.select`、`app.tools.expand`、`app.message.followUp`、`app.message.dequeue`、`app.thinking.toggle`、`tui.altScreen.search`、`tui.altScreen.pageUp`、`tui.altScreen.pageDown`、`app.session.new`、`app.session.fork`、`app.session.resume`。键名支持 `ctrl/alt/shift/super+...`、方向键/PageUp/PageDown/Enter/Tab/Escape/Space 等；修改后 `/reload` 生效。例如 `{"app.model.select":"ctrl+l","app.message.followUp":"alt+enter"}`。
- 终端支持时启用 Kitty 键盘协议（区分 Shift+Enter、Shift+Tab 与修饰键）与 SGR 鼠标；启动时通过 OSC 11 查询终端背景色，`theme: auto` 据此选择亮/暗配色（失败时回退 `COLORFGBG`）。
- 对话区支持 Markdown 表格、标题、列表、引用、链接、行内样式和常见语言代码块高亮；bash 工具运行期间会实时显示最近的输出行（完整输出仍写入 `log/outputs/`，`Ctrl-O` 展开）。
- 管道模式保留极简行编辑（退格、历史、Ctrl-A/E/K/U/C/D、Tab 补全、bracketed paste），不绘制全屏界面。

行编辑细节与真实 PTY 测试见 `tests/e2e/test_pty.py` 与 [第 8 章](08-testing-with-fake-server.md)。

## 4. 离线体验交互会话

没有 API key 也可以体验：启动假模型服务（`final_only` 场景对每次请求都直接返回最终回复），然后通过管道喂入输入。管道模式下不启用 raw-mode 行编辑，但所有斜杠命令与对话流程与终端一致：

```bash
make build/bin/shellloom build/tests/fake_server
REPO="$(pwd)"
TMP="$(mktemp -d /tmp/sl-repl-demo.XXXXXX)"
mkdir -p "$TMP/home" "$TMP/work"
./build/tests/fake_server 18768 final_only "$TMP/req.log" > "$TMP/srv.out" 2>&1 & SRV_PID=$!

cd "$TMP/work"
printf 'hello from piped input\n/cost\n/status\n/export out.md\n/quit\n' | \
  SHELLLOOM_HOME="$TMP/home" OPENAI_API_KEY=dummy \
  "$REPO/build/bin/shellloom" --model fake-model \
    --api-base http://127.0.0.1:18768/v1 --api-key-env OPENAI_API_KEY

kill $SRV_PID
cat out.md
```

输出（会话 ID 与路径会不同）：

```text
shellloom 0.1.0 — fake-model · openai-responses
session 20270101-110942-bcfe00
workdir /private/tmp/sl-repl-demo.xxxx/work
api     http://127.0.0.1:18768/v1
Type /help for commands, /quit to leave. Ctrl-C interrupts a running turn.

Responses reply.
[harness] turn 1 | context 150 tokens | total in 150 (cached 30) out 20 | 0.0 min elapsed
model calls: 1 | tool calls: 0 | bash calls: 0 | model: fake-model
session:  /tmp/sl-repl-demo.xxxx/home/sessions/20270101-110942-bcfe00
model:    fake-model
provider: openai-responses
api_base: http://127.0.0.1:18768/v1
workdir:  /private/tmp/sl-repl-demo.xxxx/work
turns:    1
items:    3
api key:  OPENAI_API_KEY
Exported to out.md
```

输出里的 `>` 提示符出现在 stderr（管道示例中没有合并显示）。结束后别忘了清理：

```bash
cd - >/dev/null
rm -rf "$TMP"
```

## 5. 关于 `/context` 与编辑器

`/context` 按 `$VISUAL` → `$EDITOR` → `vi` 的顺序选择编辑器：

```bash
export EDITOR=nano      # 或 vim / code --wait 等
```

它打开的是本会话的 `transcript.json`。你可以删除无关条目、缩短旧消息或调整顺序；下一次模型调用前，框架会检测文件变化并采纳。编辑格式要求是 `{"items": [...]}`，具体规则与回退机制见 [第 4 章](04-sessions-and-transcript.md)。

## 6. 本章验收与练习

- [ ] 用上面的离线管道示例完成一轮对话并导出 Markdown；
- [ ] 在交互会话中试 `/model`、`/effort low`、`/status`、`/cost`；
- [ ] 用 `shellloom sessions` 找到会话 ID，再用 `shellloom --resume <前缀>` 恢复；加 `--fork` 后确认日志里出现 `Forked ... into ...`。

练习：把管道输入里的 `/export out.md` 换成 `/export out.html`，打开生成的 HTML 看导出效果（这是纯静态 HTML，不依赖外部资源）。

下一章：[04 会话目录与可编辑 transcript](04-sessions-and-transcript.md)
