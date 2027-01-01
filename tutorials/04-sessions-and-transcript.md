# 04 会话目录与可编辑 transcript

本章目标：看懂一次会话落盘后的目录结构，理解 `transcript.json` 的规范格式，并亲手验证“修改 transcript → 下次请求生效”。

## 1. 会话目录布局

会话默认存放在 `~/.shellloom/sessions/`（受 `SHELLLOOM_HOME` 控制），目录名是 `<YYYYMMDD-HHMMSS>-<6位十六进制>`：

```text
$SHELLLOOM_HOME/sessions/<ID>/
  prompt.md                     系统提示词（保留 {transcript_path} / {image_part} 占位符）
  config.json                   会话配置（含 _doc 字段说明；可手工编辑）
  session.json                  id / cwd / project / created / interactive（标题保存在 title 字段；worktree 会话另有 worktree.branch/base）
  task.md                       无界面会话的任务：<context> 块 + 用户文本
  transcript.json               {"items": [...]} —— 模型与人都可以编辑的上下文
  log/
    journal.jsonl               结构化事件：user、assistant、tool_call、tool_result、transcript_edit、finish ...
    harness.log                 人类可读的运行日志
    outputs/tNNN_cK.txt         每次 bash 调用的完整输出
    result.md                   无界面回合的结束状态与最终回复
  .state/
    meta.json                   回合、token、费用、transcript 哈希、状态等计量数据
    transcript.last_good.json   最近一次被 API 接受的 transcript 快照
    lock                        跨进程会话锁（flock）
```

## 2. 一次会话导览示例

运行第二个示例脚本，它会离线跑一次任务，然后依次查看会话列表、目录布局、导出与续跑：

```bash
bash tutorials/examples/02-session-tour.sh
```

输出节选：

```text
== 1. 第一次无界面运行（假模型场景 basic）
最终回复: All done. Created proof.txt.
== 2. shellloom sessions（只列当前目录的会话）
ID                         MODE     CREATED             TITLE
20270101-110757-44f664     print    2027-01-01T11:07:57 Create proof.txt
== 3. 会话目录 20270101-110757-44f664 内的文件
./.state/lock
./.state/meta.json
./.state/transcript.last_good.json
./config.json
./log/harness.log
./log/journal.jsonl
./log/outputs/t001_c1.txt
./log/result.md
./prompt.md
./session.json
./task.md
./transcript.json
...
== 6. 用 -c 在同一目录续跑（假模型会直接给出最终回复）
续跑回复: All done. Created proof.txt.
--- 状态行（最后一次）---
[harness] turn 3 | context 150 tokens | total in 400 (cached 80) out 55 | 0.0 min elapsed
```

模式 `print` 表示无界面会话，`tty` 表示交互会话。续跑后回合数从 2 变成 3，token 累计继续增加。

## 3. transcript.json 的规范格式

与上游按协议保存原生格式不同，ShellLoom 统一保存为 **OpenAI Responses 风格的规范条目**：

```json
{
 "items": [
  {
   "type": "message",
   "role": "user",
   "content": [{"type": "input_text", "text": "<context>...</context>\n\nCreate proof.txt"}]
  },
  {
   "type": "message",
   "role": "assistant",
   "id": "msg_1",
   "content": [{"type": "output_text", "text": "I will create the file."}]
  },
  {
   "type": "function_call",
   "id": "fc_1",
   "call_id": "call_1",
   "name": "bash",
   "arguments": "{\"command\":\"echo hello > proof.txt && cat proof.txt\",\"timeout_s\":10}"
  },
  {
   "type": "function_call_output",
   "call_id": "call_1",
   "output": "hello\n[exit 0, 0.0s]"
  },
  {
   "type": "message",
   "role": "developer",
   "content": [{"type": "input_text", "text": "[harness] turn 1 | context 100 tokens | ..."}]
  }
 ]
}
```

(实际文件是 indent=1 的多行排版，这里为了阅读做了压缩。)

| 条目 | 作用 |
|---|---|
| `message`（`user`） | 用户消息；首条消息前带 `<context>` 块，可含 `input_image` |
| `message`（`developer`） | harness 提示、每回合状态行、中断说明、模型切换提示 |
| `message`（`assistant`） | 助手文本；Chat 推理模型的思考保存在 `reasoning_content` 字段 |
| `function_call` | bash 工具调用，含 `call_id` / `name` / `arguments`（JSON 字符串） |
| `function_call_output` | 工具结果，`output` 结尾带 `[exit N, X.Xs]` 或超时标记 |
| `reasoning` | Responses 加密推理；Anthropic 思考块存在 `anthropic_thinking` 字段 |

发送给 Anthropic 或 Chat Completions 时，`src/provider/provider.c` 会在请求前实时转换，收到回复后再转回上表格式。所以无论用哪种协议，**需要编辑的始终只有这一份规范 transcript**。

## 4. 亲手验证：编辑 transcript 会在下次请求生效

下面的实验完全离线：先用 `basic` 场景跑一轮（产生 2 个请求），然后用 Python 往 transcript 追加一条 `developer` 消息，再用 `-c` 续跑，最后在假服务的请求日志里找回这条消息。需要 `python3`。

```bash
make build/bin/shellloom build/tests/fake_server    # 在仓库根目录
REPO="$(pwd)"
TMP="$(mktemp -d /tmp/sl-edit-demo.XXXXXX)"
mkdir -p "$TMP/home" "$TMP/work"
./build/tests/fake_server 18769 basic "$TMP/requests.log" > "$TMP/srv.out" 2>&1 & SRV_PID=$!

# 1) 跑一轮：2 次模型请求
( cd "$TMP/work" && SHELLLOOM_HOME="$TMP/home" OPENAI_API_KEY=dummy \
  "$REPO/build/bin/shellloom" --model fake-model --api-base http://127.0.0.1:18769/v1 \
  --api-key-env OPENAI_API_KEY -p "Create proof.txt" >/dev/null 2>&1 )
SD="$(ls -dt "$TMP/home"/sessions/*/ | head -1)"
SD="${SD%/}"

# 2) 追加一条 developer 消息
python3 - "$SD/transcript.json" <<'PY'
import json, sys
p = sys.argv[1]
with open(p, encoding="utf-8") as f:
    data = json.load(f)
data["items"].append({
    "type": "message",
    "role": "developer",
    "content": [{"type": "input_text", "text": "[note from the tutorial] Remember the code word: pineapple."}],
})
with open(p, "w", encoding="utf-8") as f:
    json.dump(data, f, ensure_ascii=False, indent=1)
PY

# 3) 在同一目录 -c 续跑（假服务第 3 次请求仍会直接返回最终回复）
( cd "$TMP/work" && SHELLLOOM_HOME="$TMP/home" OPENAI_API_KEY=dummy \
  "$REPO/build/bin/shellloom" -c -p "What was the code word?" >/dev/null 2>&1 )

# 4) 验证：请求数 3；第 3 个请求带上了 pineapple；meta 记录了编辑
grep -c '^=====REQUEST ' "$TMP/requests.log"                # 3
grep -o 'pineapple' "$TMP/requests.log" | wc -l               # 1
grep 'transcript_edits' "$SD/.state/meta.json"               # "transcript_edits": 1,
grep -c '"kind":"transcript_edit"' "$SD/log/journal.jsonl"   # 1
kill $SRV_PID
rm -rf "$TMP"
```

这说明模型与框架看到的上下文完全由 `transcript.json` 决定：你可以删掉冗余消息、缩写旧内容、重排条目或追加说明，只要保持合法 JSON 与上述条目形状。

## 5. 编辑采纳与回退规则

- **检测**：每次模型调用前比较文件的 SHA-256 与内存中的值；不同即解析 `{"items": [...]}`。
- **非法 JSON**：不采纳，继续使用旧 transcript，并在下一条消息中告诉模型“编辑无法加载”。
- **回合中途编辑**：当前回合已经产生的尾部条目会被保留，避免丢失工具调用与其结果；编辑条目会追加在这些尾部条目之前。若只是在末尾追加图片消息，则视为“查看图片”，当前回合的尾部仍保留在最后。
- **API 拒绝编辑**：每次被接受的响应都会存到 `.state/transcript.last_good.json`；若带编辑的请求被 API 判为非法（例如引用了不存在的工具调用），框架回退到这份快照并向模型说明原因。
- **记录**：采纳、条目数变化、保留的尾部数量都会写入 `journal.jsonl` 的 `transcript_edit` 事件，并增加 `meta.json` 中的 `transcript_edits`。

## 6. 会话管理命令

```bash
shellloom sessions                    # 当前目录的会话
shellloom sessions --all              # 全部会话（含 cwd）
shellloom sessions export <ID> -o out.md     # 默认导出 Markdown；--html 导出 HTML
shellloom export --html <ID> -o out.html     # 上面的快捷写法
shellloom sessions delete <ID>        # 移入 $SHELLLOOM_HOME/sessions/.trash/
```

- `ID` 支持唯一前缀；`latest` 表示最近会话。
- 导出保留用户/助手消息、工具调用命令与截断后的输出（Markdown 默认每段输出最多 60 行）。
- 删除是移到 `.trash/`，不会立即销毁；只能删除位于会话目录下的会话。
- 交互会话里也可以 `/export out.md` 或 `/export out.html`。
- 会话标题取自首条用户消息或 `task.md`，按 UTF-8 字符边界截断（最多约 64 字节），中文等多字节标题不会出现截断乱码。

## 7. 容器式会话目录（无 CLI 会话管理）

设置 `SHELLLOOM_SESSION` 指向一个现成的会话目录，并在不带任务参数时运行 `shellloom`，它会直接读取该目录下的 `prompt.md`、`config.json`、`task.md` 并运行一次无界面回合：

```bash
SHELLLOOM_SESSION=/path/to/session shellloom
```

这适合把准备好的会话目录复制进任务容器或沙箱环境。目标目录必须已经存在，且至少包含 `config.json` 与 `task.md`（`prompt.md` 缺失时会写入默认提示词）；`task.md` 不会自动生成，需要你或你的工具写好。若目录或必需文件缺失，ShellLoom 会立即报错退出，不会创建新目录或发起网络请求；加 `--json` 时错误通过 `result` 事件返回且 stderr 保持为空。

## 8. 本章验收与练习

- [ ] 找到一次会话的 `transcript.json`、`.state/meta.json`、`log/journal.jsonl` 与 `log/outputs/`；
- [ ] 跑通编辑实验，看到请求 3 中出现 `pineapple` 且 `transcript_edits` 为 1；
- [ ] 用 `sessions export` 导出 Markdown 与 HTML。

练习：把编辑实验里的 `role` 从 `developer` 改成 `user`，再追加一条 `assistant` 文本条目，观察假服务请求日志里两次出现的内容位置（比较消息顺序）。

下一章：[05 bash 工具与上下文](05-bash-tool-and-context.md)
