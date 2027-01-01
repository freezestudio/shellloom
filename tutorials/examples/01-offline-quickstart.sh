#!/usr/bin/env bash
# 教程示例 1：离线完成一次“模型调用 → bash 工具 → 最终回复”的完整循环。
# 不需要真实 API key：build/tests/fake_server 在本机回放 OpenAI Responses 协议。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BASE_PORT="${SHELLLOOM_TUTORIAL_PORT:-18765}"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/shellloom-tutorial1.XXXXXX")"
SRV_PID=""

cleanup() {
    if [ -n "$SRV_PID" ]; then
        kill "$SRV_PID" 2>/dev/null || true
        wait "$SRV_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT

mkdir -p "$TMP/home" "$TMP/work"
BIN="${SHELLLOOM_BIN:-$ROOT/build/bin/shellloom}"
FAKE_SERVER="${SHELLLOOM_FAKE_SERVER:-$ROOT/build/tests/fake_server}"
make -C "$ROOT" build/bin/shellloom build/tests/fake_server >/dev/null

# 从 BASE_PORT 开始找一个本机可用端口并启动假模型服务。
PORT=""
for candidate in $(seq "$BASE_PORT" $((BASE_PORT + 20))); do
    : > "$TMP/server.log"
    "$FAKE_SERVER" "$candidate" basic "$TMP/requests.log" > "$TMP/server.log" 2>&1 &
    SRV_PID=$!
    i=0
    while [ "$i" -lt 100 ]; do
        if grep -q "listening" "$TMP/server.log" 2>/dev/null; then
            PORT="$candidate"
            break
        fi
        if ! kill -0 "$SRV_PID" 2>/dev/null; then
            break
        fi
        sleep 0.03
        i=$((i + 1))
    done
    if [ -n "$PORT" ]; then break; fi
    kill "$SRV_PID" 2>/dev/null || true
    wait "$SRV_PID" 2>/dev/null || true
    SRV_PID=""
done
if [ -z "$PORT" ]; then
    echo "找不到可用端口（从 $BASE_PORT 开始尝试了 21 个）" >&2
    exit 1
fi

echo "== 1. 启动本地假模型服务（端口 $PORT，场景 basic）"
echo "== 2. 运行 shellloom -p，任务：Create proof.txt"
set +e
( cd "$TMP/work" && \
  SHELLLOOM_HOME="$TMP/home" OPENAI_API_KEY=dummy \
  "$BIN" --model fake-model \
      --api-base "http://127.0.0.1:$PORT/v1" \
      --api-key-env OPENAI_API_KEY \
      -p "Create proof.txt" \
      > "$TMP/stdout" 2> "$TMP/stderr" )
RC=$?
set -e
echo "exit code: $RC"
echo "--- stdout（只应有最终回复）---"
cat "$TMP/stdout"
echo "--- stderr（过程与计量）---"
cat "$TMP/stderr"
echo "--- 工作目录新增的文件 ---"
ls -1 "$TMP/work"
echo "--- proof.txt 内容 ---"
cat "$TMP/work/proof.txt"
echo "--- 会话目录 ---"
SESSION_DIR="$(ls -dt "$TMP/home"/sessions/*/ | head -1)"
echo "$SESSION_DIR"
echo "--- .state/meta.json 的关键字段 ---"
grep -E '"(turn|model_calls|bash_calls|input_tokens|output_tokens|cost_known|status)"' "$SESSION_DIR/.state/meta.json" || true
echo "--- transcript 状态行 ---"
grep -o '\[harness\][^"]*' "$SESSION_DIR/transcript.json" || true
echo "--- 假模型收到的请求数 ---"
grep -c '^=====REQUEST ' "$TMP/requests.log"
echo "== 完成。脚本退出时会自动清理临时目录与假模型进程。"

if [ "$RC" -ne 0 ]; then exit 1; fi
if [ "$(cat "$TMP/work/proof.txt" 2>/dev/null || true)" != "hello" ]; then
    echo "proof.txt 内容不符合预期" >&2
    exit 1
fi
