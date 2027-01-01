# 09 扩展练习

本章不再引入新概念，而是给出一组由易到难的动手练习。建议先提交当前进度（`git status` 确认干净），再新建分支：

```bash
git switch -c tutorial/exercises
make test           # 先确认基线全绿
```

## 练习 1：给交互界面添加 `/version` 命令（10 分钟）

目标：在交互会话中输入 `/version` 时打印 `shellloom 0.1.0`，并在 `/help` 里列出它。

提示：交互斜杠命令都在 `src/ui/repl.c`：`repl_help()` 负责帮助文本，`repl_slash()` 负责分派。

参考改法：

```diff
--- a/src/ui/repl.c
+++ b/src/ui/repl.c
@@ repl_help()
          "  /quit, /exit          leave the session\n"
+         "  /version              show the ShellLoom version\n"
@@ repl_slash()
     if (strcmp(cmd, "/quit") == 0 || strcmp(cmd, "/exit") == 0) {
         cont = 0;
+    } else if (strcmp(cmd, "/version") == 0) {
+        printf("%s %s\n", SL_NAME, SL_VERSION);
     } else if (strcmp(cmd, "/help") == 0 || strcmp(cmd, "?") == 0) {
```

`SL_NAME` / `SL_VERSION` 定义在 `src/core/util.h`，`repl.c` 已经通过 `agent.h` 间接包含它。

验证（在仓库根目录执行，使用假模型服务；该命令本身不会发请求）：

```bash
make
REPO="$(pwd)"
TMP="$(mktemp -d /tmp/sl-version-demo.XXXXXX)"
mkdir -p "$TMP/home" "$TMP/work"
./build/tests/fake_server 18773 final_only "$TMP/req.log" > "$TMP/srv.log" 2>&1 & SRV_PID=$!
sleep 0.2
( cd "$TMP/work" && printf '/version\n/help\n/quit\n' | \
  SHELLLOOM_HOME="$TMP/home" OPENAI_API_KEY=dummy \
  "$REPO/build/bin/shellloom" --model fake-model \
    --api-base http://127.0.0.1:18773/v1 --api-key-env OPENAI_API_KEY ) 2>/dev/null | grep '^shellloom'
kill $SRV_PID
rm -rf "$TMP"
```

预期能看到两行 `shellloom 0.1.0`（横幅与 `/version` 的输出）。完成后可撤销：`git restore src/ui/repl.c`。

进阶：在 `tests/e2e/run_tests.sh` 的交互管道用例旁边，为 `/version` 增加一条 `check_has` 断言，再运行 `make test`。

## 练习 2：修改会话配置，观察输出截断（20 分钟）

目标：不改代码，只改一次会话的 `config.json`，把模型可见的工具输出上限从 40000 降到 200 字符，并验证完整输出仍保存在 `log/outputs/`。

背景：`tool_output_max_chars` 只在会话配置里读取，不需要重新创建会话。先创建一个只做回复的会话，再把它的配置指向第二个假服务（`big_output` 场景），并调小上限。

```bash
REPO="$(pwd)"
TMP="$(mktemp -d /tmp/sl-truncate-demo.XXXXXX)"
mkdir -p "$TMP/home" "$TMP/work"

# 1) 用 final_only 建一个会话（1 次请求）
./build/tests/fake_server 18771 final_only "$TMP/req-a.log" > "$TMP/srv-a.log" 2>&1 & SRV_A=$!
sleep 0.2
( cd "$TMP/work" && SHELLLOOM_HOME="$TMP/home" OPENAI_API_KEY=dummy \
  "$REPO/build/bin/shellloom" --model fake-model --api-base http://127.0.0.1:18771/v1 \
  --api-key-env OPENAI_API_KEY -p "prepare session" >/dev/null 2>&1 )
kill $SRV_A

SD="$(ls -dt "$TMP/home"/sessions/*/ | head -1)"
SD="${SD%/}"

# 2) 启动 big_output 假服务，并改写会话配置
./build/tests/fake_server 18772 big_output "$TMP/req-big.log" > "$TMP/srv-big.log" 2>&1 & SRV_B=$!
sleep 0.2
python3 - "$SD/config.json" <<'PY'
import json, sys
p = sys.argv[1]
with open(p, encoding="utf-8") as f:
    d = json.load(f)
d["api_base"] = "http://127.0.0.1:18772/v1"
d["tool_output_max_chars"] = 200
with open(p, "w", encoding="utf-8") as f:
    json.dump(d, f, ensure_ascii=False, indent=1)
PY

# 3) 恢复该会话并让它触发 seq 1 20000 的工具调用
( cd "$TMP/work" && SHELLLOOM_HOME="$TMP/home" OPENAI_API_KEY=dummy \
  "$REPO/build/bin/shellloom" --resume "$(basename "$SD")" -p "big output" )

# 4) 验证
grep -c 'chars truncated' "$SD/transcript.json"        # 1
wc -l "$SD/log/outputs/"t*_c*.txt                      # 20001（完整输出）
grep -c '^=====REQUEST' "$TMP/req-big.log"             # 2
kill $SRV_B
rm -rf "$TMP"
```

预期：最终回复是 `Big output done.`；transcript 中出现一次 `chars truncated`；完整输出文件仍有 20001 行（`$ seq 1 20000` 的命令回显 + 20000 行结果）。

注意：Agent 在启动时读取 `config.json`。请在 shellloom 未运行时编辑；改完后必须用 `--resume <ID>` 或 `-c` 重新启动才能生效。

没有 `python3` 时，用任意 JSON 编辑器手动修改这两个字段即可。

## 练习 3：挑战题（任选其一）

以下题目没有逐步答案，但都给出了切入点与验收标准。

### A. 新增一个协议场景，验证用量上限停止

在 `tests/e2e/fake_server.c` 增加一个场景，让第一次请求返回类型为 `subscription_sharing_usage_limit_exceeded` 的错误（例如 `{"error":{"type":"subscription_sharing_usage_limit_exceeded","message":"..."}}`），然后写端到端测试断言：

- 无界面运行退出码为 1；
- 会话 `.state/meta.json` 的 `status` 为 `stopped_usage_limit`；
- `transcript.json` 中没有被保留的错误回复条目。

提示：参考 `auth_fail` 场景与 `run_tests.sh` 里对 `auth_fail` 的断言；`src/runtime/agent.c` 里的 `USAGE_LIMIT_CODE` 正是 `subscription_sharing_usage_limit_exceeded`，`provider_non_retryable()` 也把它列为不可重试。注意普通的 `usage_limit_reached` 会被当作不可重试错误并以 `error` 结束（退出码同样是 1），但不会映射为 `stopped_usage_limit`。

### B. 给 `sessions` 增加 `show <ID>` 子命令

在 `src/cli/main.c` 的 `cmd_sessions()` 里增加一个 `show` 分支：打印匹配到的会话目录、`session.json` 字段与 `.state/meta.json` 中的 `turn`、`model_calls`、`status`、`cost_usd`。

验收：`shellloom sessions show <前缀>` 对唯一前缀成功、对不存在的 ID 返回非零；在 `tests/e2e/run_tests.sh` 增加断言。可复用 `resolve_session_arg()` 与 `config_read_json()`。

### C. 为一种新协议做接入设计（不要求实现完整）

选一种你熟悉的模型 API，写出接入方案并改出最小可编译骨架。需要检查的位置：

- `src/config/config.h`：新增 provider 常量；`src/config/config.c`：`provider_default_api_base()` / `provider_default_api_key_env()` / `provider_default_model()`、`provider_image_part()`；
- `src/provider/provider.c`：`provider_valid_name()`、`provider_send()` 分派，新增 `*_send()` 以及请求构造/响应解析；
- `src/cli/main.c` 与 `src/ui/repl.c`：帮助文本与 `/provider` 的可选值；
- `tests/e2e/fake_server.c` 与 `tests/e2e/run_tests.sh`：协议路径判断、场景与端到端测试；
- 根 `README.md`：更新能力与对照表。

### D. 为 README 的“未实现”列表挑一项做小步实现

例如为 Web UI 增加 Markdown 图片渲染与上传，或为 ACP 增加运行中 `session/cancel` 的并发读取与多会话并行。把范围缩到最小、可测试的切片，先写测试再改代码。

## 提交前检查清单

1. `make clean && make test` 全绿；
2. `make tutorial-check` 通过；
3. 行为变化的同时更新了对应测试；
4. 更新了相关文档（`README.md`、`docs/` 或 `tutorials/`）；
5. 没有把真实 API key、会话目录或 `build/` 产物加入提交（`git status` 检查）；
6. 提交信息聚焦一个改动，例如 `feat(repl): add /version command`。

下一章：[10 安全边界与排障](10-safety-and-troubleshooting.md)
