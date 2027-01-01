#!/usr/bin/env bash
# 教程示例 2：一次离线会话之后，查看会话列表、目录布局、导出结果并续跑。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BASE_PORT="${SHELLLOOM_TUTORIAL_PORT:-18805}"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/shellloom-tutorial2.XXXXXX")"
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

echo "== 1. 第一次无界面运行（假模型场景 basic）"
( cd "$TMP/work" && SHELLLOOM_HOME="$TMP/home" OPENAI_API_KEY=dummy \
  "$BIN" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" \
  --api-key-env OPENAI_API_KEY -p "Create proof.txt" > "$TMP/stdout" 2> "$TMP/stderr" )
echo "最终回复: $(cat "$TMP/stdout")"
echo "== 2. shellloom sessions（只列当前目录的会话）"
( cd "$TMP/work" && SHELLLOOM_HOME="$TMP/home" "$BIN" sessions )
SESSION_DIR="$(ls -dt "$TMP/home"/sessions/*/ | head -1)"
SESSION_ID="$(basename "$SESSION_DIR")"
echo "== 3. 会话目录 $SESSION_ID 内的文件"
( cd "$SESSION_DIR" && find . -type f | sort )
echo "== 4. session.json"
cat "$SESSION_DIR/session.json"
echo "== 5. 导出为 Markdown"
( cd "$TMP/work" && SHELLLOOM_HOME="$TMP/home" "$BIN" sessions export "$SESSION_ID" -o "$TMP/export.md" )
echo "--- export.md 开头 ---"
head -n 24 "$TMP/export.md"
echo "== 6. 用 -c 在同一目录续跑（假模型会直接给出最终回复）"
( cd "$TMP/work" && SHELLLOOM_HOME="$TMP/home" OPENAI_API_KEY=dummy \
  "$BIN" -c -p "Summarize what happened." > "$TMP/stdout2" 2> "$TMP/stderr2" )
echo "续跑回复: $(cat "$TMP/stdout2")"
echo "--- 状态行（最后一次）---"
grep -o '\[harness\][^"]*' "$SESSION_DIR/transcript.json" | tail -n 1
echo "== 完成。"
