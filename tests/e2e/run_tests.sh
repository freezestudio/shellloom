#!/usr/bin/env bash
# ShellLoom 端到端测试：使用 build/tests/fake_server 回放 Responses / Chat / Anthropic 协议。
# 可通过 SHELLLOOM_BIN / SHELLLOOM_FAKE_SERVER 覆盖被测可执行文件路径。
set -u
# 默认关闭后台模型目录同步，避免测试访问外网；catalog_auto 用例会显式取消该变量。
export SHELLLOOM_NO_CATALOG_SYNC=1

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BIN="${SHELLLOOM_BIN:-$ROOT/build/bin/shellloom}"
SRV="${SHELLLOOM_FAKE_SERVER:-$ROOT/build/tests/fake_server}"
TMPBASE="$(mktemp -d "${TMPDIR:-/tmp}/shellloom-tests.XXXXXX")"
PORT=18600
PASS=0
FAIL=0
CASE=""
CASE_NAME=""
HOME_DIR=""
WORK=""
REQLOG=""
SRVOUT=""
SRV_PID=""
RC=0
MODEL="fake-model"

cleanup() {
    if [ -n "${SRV_PID:-}" ]; then kill "$SRV_PID" 2>/dev/null || true; fi
    rm -rf "$TMPBASE"
}
trap cleanup EXIT

t_ok() { PASS=$((PASS + 1)); }
t_fail() { FAIL=$((FAIL + 1)); echo "FAIL [$CASE_NAME] $1" >&2; }
check_eq() { if [ "$1" = "$2" ]; then t_ok; else t_fail "$3: expected [$2], got [$1]"; fi; }
check_ne() { if [ "$1" != "$2" ]; then t_ok; else t_fail "$3: did not expect [$2]"; fi; }
check_has() { case "$1" in *"$2"*) t_ok ;; *) t_fail "$3: missing [$2]" ;; esac; }
check_not_has() { case "$1" in *"$2"*) t_fail "$3: unexpected [$2]" ;; *) t_ok ;; esac; }
check_file_has() { if grep -qF -- "$2" "$1" 2>/dev/null; then t_ok; else t_fail "$3: $1 missing [$2]"; fi; }
check_file_not_has() { if grep -qF -- "$2" "$1" 2>/dev/null; then t_fail "$3: $1 unexpectedly has [$2]"; else t_ok; fi; }
check_file_eq() { local got=""; [ -f "$1" ] && got="$(cat "$1")"; check_eq "$got" "$2" "$3"; }
check_exists() { if [ -e "$1" ]; then t_ok; else t_fail "$2: missing file $1"; fi; }

start_server() { # scenario logfile [extra flags]
    local scenario="$1" log="$2" extra="${3:-}"
    : > "$SRVOUT"
    if [ "$extra" = "--json" ]; then
        "$SRV" "$PORT" "$scenario" "$log" --json > "$SRVOUT" 2>&1 &
    else
        "$SRV" "$PORT" "$scenario" "$log" > "$SRVOUT" 2>&1 &
    fi
    SRV_PID=$!
    local i=0
    while [ "$i" -lt 100 ]; do
        if grep -q "listening" "$SRVOUT" 2>/dev/null; then return 0; fi
        sleep 0.03
        i=$((i + 1))
    done
    echo "fake_server did not start ($scenario)" >&2
    return 1
}

stop_server() {
    if [ -n "${SRV_PID:-}" ]; then
        kill "$SRV_PID" 2>/dev/null || true
        wait "$SRV_PID" 2>/dev/null || true
        SRV_PID=""
    fi
}

new_case() { # name scenario [extra]
    CASE_NAME="$1"
    CASE="$TMPBASE/$1"
    HOME_DIR="$CASE/home"
    WORK="$CASE/work"
    REQLOG="$CASE/req.log"
    SRVOUT="$CASE/srv.out"
    mkdir -p "$HOME_DIR" "$WORK"
    PORT=$((PORT + 1))
    MODEL="fake-model"
    start_server "$2" "$REQLOG" "${3:-}"
}

new_bare_case() {
    CASE_NAME="$1"
    CASE="$TMPBASE/$1"
    HOME_DIR="$CASE/home"
    WORK="$CASE/work"
    mkdir -p "$HOME_DIR" "$WORK"
}

sd() { ls -dt "$HOME_DIR"/sessions/*/ 2>/dev/null | head -1 | sed 's:/$::'; }
all_sds() { ls -d "$HOME_DIR"/sessions/*/ 2>/dev/null | sort | sed 's:/$::'; }
req_count() { local n; n=$(grep -c '^=====REQUEST ' "$1" 2>/dev/null); echo "${n:-0}"; }
req_chunk() { awk -v n="$1" '/^=====REQUEST /{c++} c==n {print}' "$2"; }

run_resp() { # task [extra client args...]
    local task="$1"; shift
    ( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
        "$BIN" --model "$MODEL" --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY "$@" -p "$task" \
        > "$CASE/stdout" 2> "$CASE/stderr" )
    RC=$?
}

run_chat() { # task [extra client args...]
    local task="$1"; shift
    ( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy ANTHROPIC_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
        "$BIN" --provider openai-chat --model "${CHAT_MODEL:-fake-chat}" \
        --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY "$@" -p "$task" \
        > "$CASE/stdout" 2> "$CASE/stderr" )
    RC=$?
}

run_anth() { # task [extra client args...]
    local task="$1"; shift
    ( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" ANTHROPIC_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
        "$BIN" --provider anthropic --model "${ANTH_MODEL:-fake-claude}" \
        --api-base "http://127.0.0.1:$PORT" --api-key-env ANTHROPIC_API_KEY "$@" -p "$task" \
        > "$CASE/stdout" 2> "$CASE/stderr" )
    RC=$?
}

run_pipe() { # printf-format-input [client args...]
    local input="$1"; shift
    ( cd "$WORK" && printf "%b" "$input" | env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy ANTHROPIC_API_KEY=dummy \
        SHELLLOOM_RETRY_BASE_MS=2 "$BIN" "$@" > "$CASE/stdout" 2> "$CASE/stderr" )
    RC=$?
}

client() { # subcommand or full args, no task
    ( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy ANTHROPIC_API_KEY=dummy \
        SHELLLOOM_RETRY_BASE_MS=2 "$BIN" "$@" > "$CASE/stdout" 2> "$CASE/stderr" )
    RC=$?
}

# ------------------------------------------------------------------ 1. Responses 基本闭环
new_case basic basic
run_resp "Create proof.txt"
check_eq "$RC" "0" "basic exit code"
check_file_eq "$CASE/stdout" "All done. Created proof.txt." "basic stdout"
check_file_eq "$WORK/proof.txt" "hello" "bash created proof.txt"
SD="$(sd)"
check_file_has "$SD/transcript.json" '"type": "function_call"' "transcript keeps the tool call"
check_file_has "$SD/transcript.json" '"type": "function_call_output"' "transcript keeps the tool result"
check_file_has "$SD/transcript.json" '"output": "hello\n[exit 0, ' "tool result has output and exit status"
check_file_has "$SD/transcript.json" '[harness] turn 1 | context 100 tokens | total in 100 (cached 20) out 15 | 0.0 min elapsed' "status line after turn 1"
check_file_has "$SD/transcript.json" '[harness] turn 2 | context 150 tokens | total in 250 (cached 50) out 35 | 0.0 min elapsed' "status line after turn 2"
check_file_has "$SD/.state/meta.json" '"turn": 2' "meta turn counter"
check_file_has "$SD/.state/meta.json" '"model_calls": 2' "meta model_calls"
check_file_has "$SD/.state/meta.json" '"input_tokens": 250' "meta input tokens"
check_file_has "$SD/.state/meta.json" '"cached_tokens": 50' "meta cached tokens"
check_file_has "$SD/.state/meta.json" '"output_tokens": 35' "meta output tokens"
check_file_has "$SD/.state/meta.json" '"bash_calls": 1' "meta bash_calls"
check_file_has "$SD/.state/meta.json" '"cost_known": false' "unknown model marks cost_known false"
check_file_has "$SD/.state/meta.json" '"status": "done"' "meta final status"
check_file_has "$SD/log/result.md" '# done' "result.md written"
check_file_has "$SD/log/result.md" 'All done. Created proof.txt.' "result.md summary"
check_file_has "$SD/log/journal.jsonl" '"kind":"user"' "journal user"
check_file_has "$SD/log/journal.jsonl" '"kind":"assistant"' "journal assistant"
check_file_has "$SD/log/journal.jsonl" '"kind":"tool_call"' "journal tool_call"
check_file_has "$SD/log/journal.jsonl" '"kind":"tool_result"' "journal tool_result"
check_file_has "$SD/log/journal.jsonl" '"kind":"finish"' "journal finish"
check_file_has "$SD/log/journal.jsonl" '"first_token_s":' "journal model_call first token timing"
check_file_has "$SD/log/journal.jsonl" '"kind":"tool_result","tool":"bash","exit_code":0' "journal tool_result timing fields"
check_file_has "$SD/log/journal.jsonl" '"kind":"turn_end","status":"done"' "journal turn_end timing"
check_file_has "$SD/.state/meta.json" '"tool_time_s":' "meta tool timing"
check_file_has "$SD/.state/meta.json" '"last_turn_duration_s":' "meta turn timing"
check_file_has "$SD/log/outputs/t001_c1.txt" 'hello' "full tool output saved under log/outputs"
check_eq "$(req_count "$REQLOG")" "2" "basic made two model requests"
REQ1="$(req_chunk 1 "$REQLOG")"
REQ2="$(req_chunk 2 "$REQLOG")"
check_has "$REQ1" 'POST /v1/responses HTTP/1.1' "Responses endpoint"
check_has "$REQ1" 'Authorization: Bearer dummy' "Bearer token sent"
check_has "$REQ1" 'session_id: ' "session affinity header"
check_has "$REQ1" '"store":false' "store=false"
check_has "$REQ1" '"include":["reasoning.encrypted_content"]' "encrypted reasoning requested"
check_has "$REQ1" '"reasoning":{"effort":"high"}' "reasoning effort sent"
check_has "$REQ1" '"stream":true' "streaming requested"
check_has "$REQ1" '"parallel_tool_calls":true' "parallel_tool_calls sent"
check_has "$REQ1" '"name":"bash"' "bash tool spec"
check_has "$REQ1" "$SD/transcript.json" "prompt names the live transcript path"
check_has "$REQ1" "an input_image part" "prompt placeholder filled with provider image part"
check_has "$REQ1" '<environment>' "first user message carries the environment context"
check_has "$REQ1" 'Create proof.txt' "task text sent"
check_has "$REQ2" '"type":"function_call_output"' "second request carries the tool result"
check_has "$REQ2" '[harness] turn 1 | context 100 tokens' "second request carries the status line"
check_has "$REQ2" 'I will create the file.' "assistant text is kept in history"
check_has "$(cat "$CASE/stderr")" 'turn 1 | context 100 tokens' "status logged to stderr in headless mode"
stop_server

# ------------------------------------------------------------------ 2. 计费
new_case priced basic
MODEL=gpt-6.1-sol
run_resp "Create proof.txt"
SD="$(sd)"
check_eq "$RC" "0" "priced exit code"
check_file_has "$SD/.state/meta.json" '"cost_known": true' "known model has known cost"
COST=$(sed -n 's/.*"cost_usd": \([0-9.eE+-]*\).*/\1/p' "$SD/.state/meta.json" | head -1)
if awk -v c="$COST" 'BEGIN{exit !(c > 0.000754 && c < 0.000756)}'; then t_ok; else t_fail "price math: expected ~0.000755, got $COST"; fi
check_file_has "$REQLOG" '"model":"gpt-6.1-sol"' "priced request sends configured model"
stop_server

# ------------------------------------------------------------------ 3. Chat Completions
new_case chat basic
run_chat "make chat.txt"
check_eq "$RC" "0" "chat exit code"
check_file_eq "$CASE/stdout" "All done from chat." "chat stdout"
check_file_eq "$WORK/chat.txt" "chat-ok" "chat command created chat.txt"
SD="$(sd)"
check_file_has "$SD/transcript.json" '"reasoning_content": "Let me think."' "chat reasoning kept in transcript"
check_file_has "$SD/transcript.json" '"call_id": "call_1"' "chat tool call canonicalized"
REQ1="$(req_chunk 1 "$REQLOG")"
REQ2="$(req_chunk 2 "$REQLOG")"
check_has "$REQ1" 'POST /v1/chat/completions HTTP/1.1' "chat endpoint"
check_has "$REQ1" '"stream_options":{"include_usage":true}' "chat stream usage requested"
check_has "$REQ1" '"type":"function","function":{"name":"bash"' "chat tool schema"
check_has "$REQ1" '"role":"system"' "chat system prompt message"
check_has "$REQ2" '"tool_calls"' "chat second request replays tool_calls"
check_has "$REQ2" '"tool_call_id":"call_1"' "chat second request replays tool result"
check_has "$REQ2" '[harness] turn 1' "chat status line sent as user note"
check_file_has "$SD/.state/meta.json" '"input_tokens": 120' "chat usage totals"
stop_server

# 3b. DeepSeek 风格的 reasoning_content 回传
new_case chat_reason basic
CHAT_MODEL=deepseek-v4-pro
run_chat "make chat.txt"
REQ2="$(req_chunk 2 "$REQLOG")"
check_eq "$RC" "0" "deepseek-style chat exit code"
check_has "$REQ2" '"reasoning_content":"Let me think."' "interleaved reasoning sent back on tool-call turns"
check_has "$REQ2" '"tool_calls"' "deepseek-style assistant message keeps tool_calls"
stop_server

# ------------------------------------------------------------------ 4. Anthropic Messages
new_case anth basic
run_anth "make anth.txt"
check_eq "$RC" "0" "anthropic exit code"
check_file_eq "$CASE/stdout" "All done from Claude." "anthropic stdout"
check_exists "$WORK/anth.txt" "anthropic bash tool ran"
SD="$(sd)"
check_file_has "$SD/transcript.json" '"anthropic_thinking"' "thinking blocks kept separately in canonical transcript"
check_file_has "$SD/transcript.json" '"signature": "sig_abc"' "thinking signature kept"
REQ1="$(req_chunk 1 "$REQLOG")"
REQ2="$(req_chunk 2 "$REQLOG")"
check_has "$REQ1" 'POST /v1/messages HTTP/1.1' "anthropic endpoint"
check_has "$REQ1" 'x-api-key: dummy' "anthropic key header"
check_has "$REQ1" 'anthropic-version: 2023-06-01' "anthropic version header"
check_has "$REQ1" '"input_schema"' "anthropic tool input_schema"
check_has "$REQ1" '"eager_input_streaming":true' "anthropic eager tool streaming"
check_has "$REQ1" '"thinking":{"type":"adaptive"}' "anthropic adaptive thinking requested"
check_has "$REQ1" '"output_config":{"effort":"high"}' "anthropic effort sent"
check_has "$REQ1" '"cache_control":{"type":"ephemeral"}' "anthropic prompt cache control sent"
check_has "$REQ1" '"stream":true' "anthropic stream requested"
check_has "$REQ2" '"type":"thinking"' "anthropic second request replays thinking"
check_has "$REQ2" '"signature":"sig_abc"' "anthropic second request replays signature"
check_has "$REQ2" '"type":"tool_use"' "anthropic second request replays tool_use"
check_has "$REQ2" '"type":"tool_result"' "anthropic second request replays tool_result"
stop_server

# ------------------------------------------------------------------ 5. 并行工具调用
new_case multi multi
run_resp "run both"
check_eq "$RC" "0" "multi exit code"
check_file_eq "$CASE/stdout" "Both commands ran." "multi stdout"
check_file_eq "$WORK/one.txt" "one" "first command ran"
check_file_eq "$WORK/two.txt" "two" "second command ran"
SD="$(sd)"
check_file_has "$SD/.state/meta.json" '"bash_calls": 2' "two bash calls recorded"
check_file_has "$SD/.state/meta.json" '"tool_calls": 2' "two tool calls recorded"
check_not_has "$(cat "$SD/transcript.json")" 'NO RESULT' "no missing tool result in transcript"
stop_server

# ------------------------------------------------------------------ 6. 空回复重试
new_case empty empty_once
run_resp "say something"
check_eq "$RC" "0" "empty reply exit code"
check_file_eq "$CASE/stdout" "Recovered from empty reply." "empty reply retried"
check_eq "$(req_count "$REQLOG")" "2" "empty reply made two requests"
check_file_has "$(sd)/.state/meta.json" '"model_calls": 2' "empty attempt counted"
check_file_has "$(sd)/log/journal.jsonl" '"kind":"model_retry"' "empty reply retry journal"
check_file_has "$(sd)/log/journal.jsonl" '"reason":"the model sent an empty reply"' "empty reply retry reason"
check_file_not_has "$(sd)/transcript.json" '"content": []' "empty assistant item not kept"
stop_server

# ------------------------------------------------------------------ 7. 重试
for SCEN in retry_429 retry_500 stream_fail_once; do
    case "$SCEN" in
        retry_429) EXPECT="Retried and done." ;;
        retry_500) EXPECT="Recovered from 500." ;;
        *) EXPECT="Recovered from a failed stream." ;;
    esac
    new_case "$SCEN" "$SCEN"
    run_resp "retry please"
    check_eq "$RC" "0" "$SCEN exit code"
    check_file_eq "$CASE/stdout" "$EXPECT" "$SCEN stdout"
    check_eq "$(req_count "$REQLOG")" "2" "$SCEN made two requests"
    check_file_has "$(sd)/.state/meta.json" '"throttle_waits": 1' "$SCEN wait recorded"
    check_file_has "$(sd)/log/journal.jsonl" '"kind":"model_retry"' "$SCEN retry journal event"
    check_file_has "$(sd)/log/journal.jsonl" '"attempt":1' "$SCEN retry journal attempt"
    check_file_has "$(sd)/log/result.md" '# done' "$SCEN finished done"
    stop_server
done

# 7b. 网络连接失败：默认无界重试，可关闭或受 retry_budget_s 限制
new_case network_unbounded drop_many
printf '{"request_max_retries":1,"stream_max_retries":1}' > "$HOME_DIR/config.json"
run_resp "retry network"
check_eq "$RC" "0" "network unbounded exit code"
check_file_eq "$CASE/stdout" "Recovered from dropped connections." "network unbounded recovers past retry limits"
check_eq "$(req_count "$REQLOG")" "5" "network unbounded kept retrying past limit"
check_file_has "$(sd)/log/journal.jsonl" '"reason":"Empty reply from server"' "network unbounded journal records connection failure"
check_file_has "$(sd)/log/journal.jsonl" '"unbounded":true' "network unbounded journal marks unbounded retry"
check_file_has "$(sd)/log/journal.jsonl" '"max_attempts":0' "network unbounded journal has no fixed max"
stop_server

new_case network_bounded drop_many
printf '{"request_max_retries":1,"stream_max_retries":1,"unbounded_connection_retries":false}' > "$HOME_DIR/config.json"
run_resp "retry network"
check_eq "$RC" "1" "network bounded exit code"
check_has "$(cat "$CASE/stderr")" "No answer from 127.0.0.1" "network bounded reports connection failure"
check_eq "$(req_count "$REQLOG")" "2" "network bounded stops after retry limit"
check_eq "$(grep -c '"kind":"model_retry"' "$(sd)/log/journal.jsonl")" "1" "network bounded journal has one retry"
stop_server

new_case network_budget drop_many
printf '{"request_max_retries":1,"stream_max_retries":1,"retry_budget_s":0.0035}' > "$HOME_DIR/config.json"
run_resp "retry network"
check_eq "$RC" "1" "network budget exit code"
check_eq "$(req_count "$REQLOG")" "2" "network budget caps connection retries"
check_eq "$(grep -c '"kind":"model_retry"' "$(sd)/log/journal.jsonl")" "1" "network budget journal has one retry"
stop_server

# ------------------------------------------------------------------ 8. 分类器拒绝
new_case refusal refusal
run_resp "something disallowed"
check_eq "$RC" "0" "refusal exit code"
check_has "$(cat "$CASE/stdout")" "declined this turn (cyber)" "refusal category reported"
check_has "$(cat "$CASE/stdout")" "nothing from that response was kept or run" "refusal wording"
check_file_has "$(sd)/log/result.md" '# stopped_refusal' "refusal result status"
check_file_has "$(sd)/.state/meta.json" '"status": "stopped_refusal"' "refusal meta status"
check_file_not_has "$(sd)/transcript.json" 'I cannot help' "refused content not kept in transcript"
check_eq "$(req_count "$REQLOG")" "1" "refusal not retried"
check_file_has "$(sd)/log/journal.jsonl" '"kind":"refusal"' "refusal journal event"
stop_server

# ------------------------------------------------------------------ 9. 超出上下文窗口（无自动压缩兜底）
new_case ctxfull context_full
run_resp "too big"
check_eq "$RC" "0" "context_full exit code"
check_has "$(cat "$CASE/stdout")" "context no longer fits the model's window" "context_full message"
check_file_has "$(sd)/log/result.md" '# context_full' "context_full status"
check_eq "$(req_count "$REQLOG")" "1" "context_full not retried"
stop_server

# ------------------------------------------------------------------ 10. 认证失败
new_case authfail auth_fail
run_resp "hello"
check_eq "$RC" "1" "auth failure exit code"
check_eq "$(cat "$CASE/stdout")" "" "auth failure writes nothing to stdout"
check_has "$(cat "$CASE/stderr")" "did not accept the API key (HTTP 401)" "auth failure wording"
check_has "$(cat "$CASE/stderr")" "Incorrect API key provided" "service detail included"
check_file_has "$(sd)/log/result.md" '# error' "auth failure status"
stop_server

# ------------------------------------------------------------------ 11. 超时终止
new_case timeout timeout
START=$(date +%s)
run_resp "sleep"
END=$(date +%s)
check_eq "$RC" "0" "timeout exit code"
check_file_eq "$CASE/stdout" "Command timed out." "timeout stdout"
check_file_has "$(sd)/transcript.json" '[killed after 1s timeout]' "timeout tail in tool result"
check_file_has "$(sd)/.state/meta.json" '"bash_calls": 1' "timed-out bash counted"
DUR=$((END - START))
if [ "$DUR" -ge 1 ] && [ "$DUR" -le 4 ]; then t_ok; else t_fail "timeout duration out of range: ${DUR}s"; fi
stop_server

# ------------------------------------------------------------------ 12. 非法参数与未知工具
new_case badargs bad_args_json
run_resp "bad json"
check_eq "$RC" "0" "bad args exit code"
check_file_has "$(sd)/transcript.json" 'arguments are not valid JSON' "invalid JSON args reported to model"
check_file_has "$(sd)/.state/meta.json" '"bash_calls": 0' "invalid args did not run bash"
stop_server

new_case missingcmd missing_command
run_resp "missing command"
check_eq "$RC" "0" "missing command exit code"
check_file_has "$(sd)/transcript.json" 'missing or invalid argument(s) command; nothing was run' "missing command reported"
check_file_has "$(sd)/.state/meta.json" '"bash_calls": 0' "missing command did not run bash"
stop_server

new_case unknowntool unknown_tool
run_resp "unknown tool"
check_eq "$RC" "0" "unknown tool exit code"
check_file_has "$(sd)/transcript.json" 'unknown tool web_search' "unknown tool reported"
check_file_has "$(sd)/.state/meta.json" '"bash_calls": 0' "unknown tool did not run bash"
stop_server

# ------------------------------------------------------------------ 13. 大输出截断
new_case bigoutput big_output
run_resp "big output"
check_eq "$RC" "0" "big output exit code"
SD="$(sd)"
check_file_has "$SD/transcript.json" 'chars truncated; full output:' "middle truncation marker in transcript"
FULLSIZE=$(wc -c < "$SD/log/outputs/t001_c1.txt" | tr -d ' ')
if [ "$FULLSIZE" -gt 100000 ]; then t_ok; else t_fail "full output should be >100000 bytes, got $FULLSIZE"; fi
TRANSIZE=$(wc -c < "$SD/transcript.json" | tr -d ' ')
if [ "$TRANSIZE" -lt 60000 ]; then t_ok; else t_fail "transcript should stay small after truncation, got $TRANSIZE"; fi
stop_server

# ------------------------------------------------------------------ 14. 非零退出码与 stderr 合并
new_case nonzero non_zero
run_resp "fail"
check_eq "$RC" "0" "non-zero tool exit still finishes the turn"
check_file_eq "$CASE/stdout" "Handled failure." "non-zero stdout"
check_file_has "$(sd)/transcript.json" 'oops\n[exit 7, ' "stderr merged and exit code shown"
stop_server

# ------------------------------------------------------------------ 15. 加密推理条目往返
new_case reasoning reasoning_once
run_resp "think then act"
check_eq "$RC" "0" "reasoning exit code"
check_file_eq "$CASE/stdout" "Reasoning round trip done." "reasoning stdout"
SD="$(sd)"
check_file_has "$SD/transcript.json" '"encrypted_content": "enc_abc"' "encrypted reasoning kept in transcript"
REQ2="$(req_chunk 2 "$REQLOG")"
check_has "$REQ2" '"type":"reasoning"' "reasoning item sent back"
check_has "$REQ2" '"encrypted_content":"enc_abc"' "encrypted content sent back"
check_not_has "$REQ2" '"id":"rs_1"' "reasoning item id stripped on send"
check_not_has "$REQ2" '"id":"fc_r"' "function call id stripped on send"
stop_server

# ------------------------------------------------------------------ 15b. DeepSeek Responses API 兼容
new_case deepseek_responses deepseek_reasoning_once
MODEL=deepseek-flash
run_resp "think deepseek then act"
check_eq "$RC" "0" "deepseek responses exit code"
check_file_eq "$CASE/stdout" "Reasoning round trip done." "deepseek responses stdout"
check_file_eq "$WORK/ds.txt" "ds-reasoned" "deepseek responses tool ran"
SD="$(sd)"
check_file_has "$SD/transcript.json" '"type": "reasoning"' "deepseek reasoning kept in transcript"
check_file_has "$SD/transcript.json" '"type": "reasoning_text"' "deepseek reasoning content kept in transcript"
check_file_has "$SD/.state/meta.json" '"reasoning_tokens": 5' "deepseek reasoning tokens recorded"
REQ1="$(req_chunk 1 "$REQLOG")"
check_has "$REQ1" 'POST /v1/responses HTTP/1.1' "deepseek responses endpoint"
check_has "$REQ1" '"reasoning":{"effort":"high"}' "deepseek reasoning effort sent"
check_has "$REQ1" '"stream":true' "deepseek streaming requested"
check_not_has "$REQ1" '"include"' "deepseek request omits include"
check_not_has "$REQ1" '"store"' "deepseek request omits store"
check_not_has "$REQ1" '"parallel_tool_calls"' "deepseek request omits parallel_tool_calls"
check_not_has "$REQ1" '"prompt_cache_key"' "deepseek request omits prompt_cache_key"
check_not_has "$REQ1" 'session_id:' "deepseek request omits session_id header"
check_not_has "$REQ1" '"summary"' "deepseek request omits reasoning summary"
REQ2="$(req_chunk 2 "$REQLOG")"
check_has "$REQ2" '"type":"reasoning"' "deepseek reasoning item sent back"
check_has "$REQ2" '"type":"reasoning_text","text":"DeepSeek thinking."' "deepseek plain-text reasoning content sent back"
check_not_has "$REQ2" '"id":"rs_ds"' "deepseek reasoning id stripped"
check_not_has "$REQ2" '"encrypted_content"' "deepseek request omits encrypted_content"
check_not_has "$REQ2" '"summary"' "deepseek request omits reasoning summary on resend"
check_not_has "$REQ2" '"phase"' "deepseek message phase stripped"
check_not_has "$REQ2" '"annotations"' "deepseek message annotations stripped"
check_not_has "$REQ2" '"logprobs"' "deepseek message logprobs stripped"
stop_server

# ------------------------------------------------------------------ 15c. DeepSeek 非流式 reasoning 往返
new_case deepseek_json deepseek_reasoning_once --json
mkdir -p "$CASE/sess"
printf 'You are a coding agent. transcript={transcript_path} image={image_part}\n' > "$CASE/sess/prompt.md"
cat > "$CASE/sess/config.json" <<EOF
{"provider":"openai-responses","model":"deepseek-flash","reasoning_effort":"high","workdir":"$WORK","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY","auth":"auto","stream":false,"status_line":true,"bash_timeout_s":120,"tool_output_max_chars":40000,"max_turns":1000,"context_window":1048576,"parallel_tool_calls":true,"prompt_cache_key":true,"keep_reasoning_items":true,"send_reasoning":"auto"}
EOF
printf 'think deepseek non-stream\n' > "$CASE/sess/task.md"
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/sess" SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy "$BIN" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "deepseek non-stream exit code"
check_file_eq "$CASE/stdout" "Reasoning round trip done." "deepseek non-stream stdout"
check_file_eq "$WORK/ds.txt" "ds-reasoned" "deepseek non-stream tool ran"
check_file_has "$CASE/sess/transcript.json" '"type": "reasoning_text"' "deepseek non-stream reasoning kept"
check_file_has "$CASE/sess/.state/meta.json" '"reasoning_tokens": 5' "deepseek non-stream reasoning tokens"
REQ1="$(req_chunk 1 "$REQLOG")"
check_has "$REQ1" '"stream":false' "deepseek non-stream flag"
REQ2="$(req_chunk 2 "$REQLOG")"
check_has "$REQ2" '"type":"reasoning_text","text":"DeepSeek thinking."' "deepseek non-stream reasoning sent back"
stop_server

# ------------------------------------------------------------------ 15d. parallel_tool_calls 跨协议配置
new_case parallel_resp basic
printf '{"parallel_tool_calls": false}\n' > "$HOME_DIR/config.json"
run_resp "Create proof.txt"
check_eq "$RC" "0" "parallel responses exit code"
check_file_has "$(sd)/config.json" '"parallel_tool_calls": false' "parallel_tool_calls setting saved"
check_has "$(req_chunk 1 "$REQLOG")" '"parallel_tool_calls":false' "responses sends parallel_tool_calls=false"
stop_server

new_case parallel_chat basic
printf '{"parallel_tool_calls": false}\n' > "$HOME_DIR/config.json"
run_chat "make chat.txt"
check_eq "$RC" "0" "parallel chat exit code"
check_has "$(req_chunk 1 "$REQLOG")" '"parallel_tool_calls":false' "chat sends parallel_tool_calls=false"
stop_server

new_case parallel_anth basic
printf '{"parallel_tool_calls": false}\n' > "$HOME_DIR/config.json"
run_anth "make anth.txt"
check_eq "$RC" "0" "parallel anthropic exit code"
check_has "$(req_chunk 1 "$REQLOG")" '"tool_choice":{"type":"auto","disable_parallel_tool_use":true}' "anthropic disables parallel tool use"
stop_server

# ------------------------------------------------------------------ 15e. shell_environment_policy
new_case envpolicy env_once
printf '%s\n' '{"shell_environment_policy":{"inherit":"all","ignore_default_excludes":false,"set":{"ADDED":"yes"}}}' > "$HOME_DIR/config.json"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy ME=visible SECRET_TOKEN=hidden SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY -p "check env" \
    > "$CASE/stdout" 2> "$CASE/stderr" )
RC=$?
check_eq "$RC" "0" "env policy exit code"
check_file_eq "$CASE/stdout" "Env checked." "env policy stdout"
check_file_has "$(sd)/transcript.json" 'me=visible secret= added=yes' "env policy filters secret and applies set"
check_file_not_has "$(sd)/transcript.json" 'hidden' "secret value removed from child env"
stop_server

# ------------------------------------------------------------------ 15f. progress_updates reminders
new_case progress silent_progress
printf '{"progress_updates": true}\n' > "$HOME_DIR/config.json"
run_resp "work silently"
check_eq "$RC" "0" "progress reminder exit code"
check_file_eq "$CASE/stdout" "Progress done." "progress reminder stdout"
check_file_has "$(sd)/transcript.json" "The user hasn't heard from you in a while" "progress reminder appended to transcript"
check_file_has "$(sd)/log/journal.jsonl" '"kind":"progress_reminder"' "progress reminder journal"
check_eq "$(req_count "$REQLOG")" "6" "progress reminder run made six requests"
check_has "$(req_chunk 6 "$REQLOG")" "The user hasn't heard from you in a while" "progress reminder sent to model"
stop_server

# ------------------------------------------------------------------ 15g. user hooks
new_case hooks_block basic
mkdir -p "$CASE/hooks"
cat > "$CASE/hooks/pre.sh" <<EOF
#!/bin/sh
cat > "$CASE/pre_payload.json"
printf 'blocked by policy\n' >&2
exit 1
EOF
cat > "$CASE/hooks/events.sh" <<EOF
#!/bin/sh
cat >> "$CASE/hook_events.jsonl"
EOF
cat > "$HOME_DIR/config.json" <<EOF
{"hooks":{"on_session_start":["sh '$CASE/hooks/events.sh'"],"pre_bash":[{"command":"sh '$CASE/hooks/pre.sh'","timeout_s":5}],"post_bash":["sh '$CASE/hooks/events.sh'"],"post_turn":["sh '$CASE/hooks/events.sh'"]}}
EOF
run_resp "Create proof.txt"
check_eq "$RC" "0" "blocking hook exit code"
check_file_eq "$CASE/stdout" "All done. Created proof.txt." "blocking hook stdout"
check_file_has "$(sd)/transcript.json" 'bash: blocked by hook: blocked by policy' "blocking hook reason sent to model"
if [ ! -e "$WORK/proof.txt" ]; then t_ok; else t_fail "blocked hook command ran"; fi
check_file_has "$CASE/pre_payload.json" '"event":"pre_bash"' "pre_bash payload event"
check_file_has "$CASE/pre_payload.json" '"command":"echo hello > proof.txt && cat proof.txt"' "pre_bash payload command"
check_file_has "$CASE/pre_payload.json" '"session":"' "pre_bash payload session"
check_file_has "$CASE/hook_events.jsonl" '"event":"on_session_start"' "on_session_start hook ran"
check_file_has "$CASE/hook_events.jsonl" '"event":"post_turn"' "post_turn hook ran"
check_file_not_has "$CASE/hook_events.jsonl" '"event":"post_bash"' "blocked command skips post_bash"
stop_server

new_case hooks_allow basic
mkdir -p "$CASE/hooks"
cat > "$CASE/hooks/events.sh" <<EOF
#!/bin/sh
cat >> "$CASE/hook_events.jsonl"
EOF
cat > "$HOME_DIR/config.json" <<EOF
{"hooks":{"pre_bash":["sh '$CASE/hooks/events.sh'"],"post_bash":["sh '$CASE/hooks/events.sh'"],"post_turn":["sh '$CASE/hooks/events.sh'"]}}
EOF
run_resp "Create proof.txt"
check_eq "$RC" "0" "allowed hook exit code"
check_file_eq "$WORK/proof.txt" "hello" "allowed hook command ran"
check_file_has "$CASE/hook_events.jsonl" '"event":"pre_bash"' "allowed pre_bash hook ran"
check_file_has "$CASE/hook_events.jsonl" '"event":"post_bash"' "post_bash hook ran"
check_file_has "$CASE/hook_events.jsonl" '"exit_code":0' "post_bash payload exit_code"
check_file_has "$CASE/hook_events.jsonl" '"event":"post_turn"' "allowed post_turn hook ran"
stop_server

# ------------------------------------------------------------------ 15h. 本地图片冻结与发送
new_case local_image final_only
mkdir -p "$CASE/sess"
printf 'You are a coding agent. transcript={transcript_path} image={image_part}\n' > "$CASE/sess/prompt.md"
cat > "$CASE/sess/config.json" <<EOF
{"provider":"openai-responses","model":"fake-model","reasoning_effort":"high","workdir":"$WORK","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY","auth":"auto","stream":true,"status_line":true,"bash_timeout_s":120,"tool_output_max_chars":40000,"max_turns":1000,"context_window":500000,"parallel_tool_calls":true,"image_max_bytes":4000000}
EOF
printf 'look at the image\n' > "$CASE/sess/task.md"
printf '\211PNG\r\n\032\nPNGDATA' > "$WORK/pic.png"
cat > "$CASE/sess/transcript.json" <<'EOF'
{"items":[{"type":"message","role":"user","content":[{"type":"input_text","text":"look"},{"type":"input_image","image_url":"pic.png"}]}]}
EOF
printf '\n' >> "$CASE/sess/transcript.json"
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/sess" SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy "$BIN" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "local image exit code"
check_file_eq "$CASE/stdout" "Responses reply." "local image stdout"
check_file_has "$CASE/sess/transcript.json" '"image_url": "shellloom-image:' "local image frozen in transcript"
check_file_not_has "$CASE/sess/transcript.json" '"pic.png"' "local path replaced in transcript"
check_has "$(req_chunk 1 "$REQLOG")" '"type":"input_image","image_url":"data:image/png;base64,' "frozen image expanded for request"
BLOBS=$(ls "$CASE/sess/image-blobs" 2>/dev/null | wc -l | tr -d ' ')
check_eq "$BLOBS" "1" "frozen image blob saved"
stop_server

new_case local_image_big final_only
mkdir -p "$CASE/sess"
printf 'You are a coding agent. transcript={transcript_path} image={image_part}\n' > "$CASE/sess/prompt.md"
cat > "$CASE/sess/config.json" <<EOF
{"provider":"openai-responses","model":"fake-model","reasoning_effort":"high","workdir":"$WORK","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY","auth":"auto","stream":true,"status_line":true,"bash_timeout_s":120,"tool_output_max_chars":40000,"max_turns":1000,"context_window":500000,"parallel_tool_calls":true,"image_max_bytes":4}
EOF
printf 'look\n' > "$CASE/sess/task.md"
printf '\211PNG\r\n\032\nPNGDATA' > "$WORK/pic.png"
cat > "$CASE/sess/transcript.json" <<'EOF'
{"items":[{"type":"message","role":"user","content":[{"type":"input_text","text":"look"},{"type":"input_image","image_url":"pic.png"}]}]}
EOF
printf '\n' >> "$CASE/sess/transcript.json"
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/sess" SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy "$BIN" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "oversize image exit code"
check_file_has "$CASE/sess/transcript.json" '[harness] image not sent: image is too large.' "oversize image replaced with note"
check_not_has "$(req_chunk 1 "$REQLOG")" 'data:image/png' "oversize image not sent"
stop_server

# ------------------------------------------------------------------ 15i. call trace 与 trace 子命令
new_case trace_cmd basic
run_resp "Create proof.txt"
check_eq "$RC" "0" "trace setup exit code"
SID="$(basename "$(sd)")"
client trace
check_eq "$RC" "0" "trace summary exit code"
TRACEOUT="$(cat "$CASE/stdout")"
check_has "$TRACEOUT" "$SID · 2 requests (0 failed) · 0 context edits" "trace summary counts"
check_has "$TRACEOUT" "ok · HTTP 200" "trace summary outcome"
check_exists "$HOME_DIR/trace/$SID/requests.jsonl" "trace requests log exists"
check_exists "$HOME_DIR/trace/$SID/req-0001.json" "trace request body exists"
client trace --request 1
check_eq "$RC" "0" "trace request exit code"
check_has "$(cat "$CASE/stdout")" '"model": "fake-model"' "trace request prints request JSON"
check_has "$(cat "$CASE/stdout")" '"input"' "trace request includes input"
client trace --verify
check_eq "$RC" "0" "trace verify exit code"
check_has "$(cat "$CASE/stdout")" "2 of 2 requests match recorded hash" "trace verify succeeds"
client trace --timeline
check_eq "$RC" "0" "trace timeline exit code"
TIMELINE="$(cat "$CASE/stdout")"
check_has "$TIMELINE" "model.call" "timeline shows model call"
check_has "$TIMELINE" "first_token" "timeline shows first token timing"
check_has "$TIMELINE" "tool.result  bash" "timeline shows bash tool result"
check_has "$TIMELINE" "exit=0" "timeline shows tool exit code"
check_has "$TIMELINE" "turn_end" "timeline shows turn end"
printf 'x' >> "$HOME_DIR/trace/$SID/req-0001.json"
client trace --verify
check_eq "$RC" "1" "trace verify mismatch exit code"
check_has "$(cat "$CASE/stdout")" "1 of 2 requests match recorded hash" "trace verify detects mismatch"
client trace --request 99
check_eq "$RC" "1" "trace missing request exit code"
check_has "$(cat "$CASE/stderr")" "No request 99" "trace missing request message"
stop_server

# ------------------------------------------------------------------ 15i2. 交互式 request_user_input
new_case question_ask ask_once
run_pipe "hello\n2\n/quit\n" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "question tool exit code"
check_has "$(cat "$CASE/stdout")" "Question answered." "question tool final reply"
check_has "$(cat "$CASE/stderr")" "Pick one?" "question tool prompt shown"
check_has "$(cat "$CASE/stderr")" "1) alpha" "question tool options shown"
check_file_has "$(sd)/transcript.json" '\"status\":\"answered\"' "question tool answered result"
check_file_has "$(sd)/transcript.json" '\"answer\":\"beta\"' "question tool selected option answer"
check_has "$(req_chunk 1 "$REQLOG")" '"name":"request_user_input"' "question tool schema advertised"
check_has "$(req_chunk 1 "$REQLOG")" 'Tools: bash, request_user_input.' "prompt names question tool"
check_has "$(req_chunk 2 "$REQLOG")" 'beta' "question answer sent back to model"
stop_server

new_case question_disabled ask_once
printf '{"request_user_input": false}\n' > "$HOME_DIR/config.json"
run_pipe "hello\n/quit\n" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "disabled question tool exit code"
check_file_has "$(sd)/transcript.json" 'unknown tool request_user_input' "disabled question tool is rejected"
check_not_has "$(req_chunk 1 "$REQLOG")" '"name":"request_user_input"' "disabled question tool not advertised"
check_has "$(req_chunk 1 "$REQLOG")" 'Tool: bash.' "prompt keeps singular tool line when disabled"
stop_server

new_case anth_keepalive anth_slow
printf '{"cache_keepalive_s":1}\n' > "$HOME_DIR/config.json"
run_anth "keep alive"
check_eq "$RC" "0" "anthropic keepalive exit code"
check_file_eq "$CASE/stdout" "Keepalive done." "anthropic keepalive stdout"
check_file_has "$(sd)/log/journal.jsonl" '"kind":"cache_keepalive"' "anthropic keepalive journal"
check_file_has "$(sd)/log/journal.jsonl" '"ok":true,"hit":true' "anthropic keepalive hit"
check_file_has "$(sd)/.state/meta.json" '"cache_keepalives": 1' "anthropic keepalive counter"
check_eq "$(req_count "$REQLOG")" "3" "anthropic keepalive made three requests"
check_has "$(req_chunk 2 "$REQLOG")" '"max_tokens":0' "anthropic keepalive request uses max_tokens 0"
stop_server

# ------------------------------------------------------------------ 15j. 上下文压缩与 overflow 兜底
new_case compact_enabled compact_once
printf '{"compaction":{"enabled":true,"threshold_tokens":50,"reserve_tokens":10,"keep_recent_tokens":1},"context_window":1000}\n' > "$HOME_DIR/config.json"
LONG_TASK="$(printf 'x%.0s' $(seq 1 1200))"
run_resp "$LONG_TASK"
check_eq "$RC" "0" "compaction enabled exit code"
check_file_eq "$CASE/stdout" "Compacted and done." "compaction enabled stdout"
SD="$(sd)"
check_file_has "$SD/config.json" '"enabled": true' "compaction setting saved in session config"
check_file_has "$SD/transcript.json" 'compacted into the following summary' "compaction summary in transcript"
check_file_has "$SD/transcript.json" 'Summary of earlier work.' "compaction summary text kept"
check_file_has "$SD/log/journal.jsonl" '"kind":"compaction_start"' "compaction_start journal"
check_file_has "$SD/log/journal.jsonl" '"kind":"compaction"' "compaction journal"
check_file_has "$SD/.state/meta.json" '"compactions": 1' "compaction counter in meta"
check_file_has "$SD/.state/meta.json" '"compaction_time_s":' "compaction timing in meta"
ARCHIVES=$(ls "$SD"/log/outputs/compaction-*.json 2>/dev/null | wc -l | tr -d ' ')
check_eq "$ARCHIVES" "1" "compaction archive saved"
check_eq "$(req_count "$REQLOG")" "3" "compaction made summary request then model request"
REQ2="$(req_chunk 2 "$REQLOG")"
check_has "$REQ2" '"tools":[]' "summary request has no tools"
check_has "$REQ2" '<conversation>' "summary request carries serialized history"
stop_server

new_case compact_fallback overflow_after_turn
printf '{"compaction":{"enabled":false,"reserve_tokens":10,"keep_recent_tokens":1},"context_window":1000}\n' > "$HOME_DIR/config.json"
LONG_TASK="$(printf 'x%.0s' $(seq 1 1200))"
run_resp "$LONG_TASK"
check_eq "$RC" "0" "overflow fallback exit code"
check_file_eq "$CASE/stdout" "Recovered from overflow." "overflow fallback stdout"
SD="$(sd)"
check_file_has "$SD/transcript.json" 'Summary after overflow.' "overflow fallback summary kept"
check_file_has "$SD/log/journal.jsonl" '"kind":"compaction"' "overflow fallback journal"
check_file_has "$SD/log/journal.jsonl" '"reason":"overflow"' "overflow fallback reason"
check_file_has "$SD/log/journal.jsonl" '"fallback":true' "overflow fallback flagged"
check_eq "$(req_count "$REQLOG")" "4" "overflow fallback retried after summary"
stop_server

# ------------------------------------------------------------------ 16. 采纳手工编辑的 transcript
new_case edit basic
run_resp "first task"
SD="$(sd)"
check_eq "$RC" "0" "edit first run exit code"
stop_server
sed 's/first task/first task EDIT_MARKER_XYZ/' "$SD/transcript.json" > "$SD/transcript.json.new"
mv "$SD/transcript.json.new" "$SD/transcript.json"
start_server final_only "$CASE/req2.log"
run_resp "second question" -c
check_eq "$RC" "0" "edit continuation exit code"
check_file_eq "$CASE/stdout" "Responses reply." "edit continuation stdout"
check_eq "$(req_count "$CASE/req2.log")" "1" "edit continuation made one request"
REQ="$(req_chunk 1 "$CASE/req2.log")"
check_has "$REQ" 'EDIT_MARKER_XYZ' "edited transcript content sent"
check_has "$REQ" 'second question' "new user message appended after edit"
check_file_has "$SD/.state/meta.json" '"transcript_edits": 1' "edit counted"
check_file_has "$SD/transcript.json" 'loaded your edited transcript.json' "harness note about edit"
check_file_has "$SD/log/journal.jsonl" '"kind":"transcript_edit"' "edit journal event"
stop_server

# ------------------------------------------------------------------ 17. API 拒绝编辑后回退
new_case reject basic
run_resp "first task"
SD="$(sd)"
stop_server
sed 's/first task/first task BAD_EDIT_MARKER/' "$SD/transcript.json" > "$SD/transcript.json.new"
mv "$SD/transcript.json.new" "$SD/transcript.json"
start_server reject_400_once "$CASE/req2.log"
run_resp "second question" -c
check_eq "$RC" "0" "rejected edit exit code"
check_file_eq "$CASE/stdout" "Restored and answered." "rejected edit recovered"
check_eq "$(req_count "$CASE/req2.log")" "2" "rejected edit retried once"
REQ1="$(req_chunk 1 "$CASE/req2.log")"
REQ2="$(req_chunk 2 "$CASE/req2.log")"
check_has "$REQ1" 'BAD_EDIT_MARKER' "first request carried the rejected edit"
check_not_has "$REQ2" 'BAD_EDIT_MARKER' "restored transcript drops the rejected edit"
check_has "$REQ2" 'second question' "restored transcript keeps the current turn's user message"
check_file_has "$SD/transcript.json" 'the API rejected your edited transcript (HTTP 400); the last accepted transcript was restored' "restore note in transcript"
check_file_not_has "$SD/transcript.json" 'BAD_EDIT_MARKER' "rejected edit removed from saved transcript"
check_file_has "$SD/log/journal.jsonl" '"kind":"transcript_revert"' "revert journal event"
stop_server

# ------------------------------------------------------------------ 18. 继续、分叉、列表、导出、删除
new_case sessions basic
run_resp "first task"
SD="$(sd)"
FIRST_ID="$(basename "$SD")"
stop_server
client sessions
check_eq "$RC" "0" "sessions list exit code"
check_has "$(cat "$CASE/stdout")" "$FIRST_ID" "sessions lists the session"
check_has "$(cat "$CASE/stdout")" "first task" "session title comes from the user's text"
check_not_has "$(cat "$CASE/stdout")" "<context>" "session title hides the context block"
start_server final_only "$CASE/req2.log"
run_resp "second question" -c
check_eq "$RC" "0" "continue exit code"
check_file_eq "$CASE/stdout" "Responses reply." "continue stdout"
REQ="$(req_chunk 1 "$CASE/req2.log")"
check_has "$REQ" 'first task' "continued session keeps earlier messages"
check_has "$REQ" 'second question' "continued session adds the new message"
check_file_has "$SD/.state/meta.json" '"turn": 3' "continued session kept turn numbering"
stop_server
start_server final_only "$CASE/req3.log"
run_resp "fork follow-up" -c --fork
check_eq "$RC" "0" "fork exit code"
check_has "$(cat "$CASE/stderr")" "Forked $FIRST_ID into" "fork message"
SD2="$(sd)"
SECOND_ID="$(basename "$SD2")"
check_ne "$SECOND_ID" "$FIRST_ID" "fork created a new session"
check_file_has "$SD2/transcript.json" 'fork follow-up' "fork contains the new message"
check_file_has "$SD2/transcript.json" 'first task' "fork copied earlier transcript"
check_file_not_has "$SD/transcript.json" 'fork follow-up' "original session untouched by fork"
stop_server
client sessions export "$FIRST_ID" -o "$CASE/export.md"
check_eq "$RC" "0" "markdown export exit code"
check_file_has "$CASE/export.md" '## User' "markdown export has user section"
check_file_has "$CASE/export.md" 'first task' "markdown export has user text"
check_file_not_has "$CASE/export.md" '<context>' "markdown export hides context block"
client export --html "$FIRST_ID" -o "$CASE/export.html"
check_eq "$RC" "0" "html export exit code"
check_file_has "$CASE/export.html" '<!DOCTYPE html>' "html export document"
check_file_has "$CASE/export.html" 'Responses reply.' "html export includes assistant reply"
client sessions delete "$SECOND_ID"
check_eq "$RC" "0" "delete exit code"
if [ -d "$HOME_DIR/sessions/.trash/$SECOND_ID" ]; then t_ok; else t_fail "deleted session moved to trash"; fi
client sessions
check_not_has "$(cat "$CASE/stdout")" "$SECOND_ID" "deleted session no longer listed"

# ------------------------------------------------------------------ 19. 信任与 AGENTS.md
new_case trust final_only
printf '# Rules\nProject rule: always mention PROJECT_RULE.\n' > "$WORK/AGENTS.md"
run_resp "headless check"
check_eq "$RC" "0" "untrusted headless exit code"
check_has "$(cat "$CASE/stderr")" "not trusted, so its AGENTS.md" "untrusted headless notice"
check_not_has "$(req_chunk 1 "$REQLOG")" 'PROJECT_RULE' "untrusted project instructions left out"
stop_server
start_server final_only "$CASE/req2.log"
run_pipe "y\nhello there\n/quit\n" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "trusted interactive exit code"
check_has "$(cat "$CASE/stderr")" "Trust this folder" "interactive trust prompt shown"
check_has "$(req_chunk 1 "$CASE/req2.log")" 'PROJECT_RULE' "trusted project instructions sent"
WORK_REAL="$(cd "$WORK" && pwd -P)"
check_file_has "$HOME_DIR/config.json" "$WORK_REAL" "trust decision saved in settings"
check_file_has "$HOME_DIR/config.json" '"trusted"' "trust value saved in settings"
check_file_has "$(sd)/config.json" '"project_instructions": true' "session config records trust"
check_has "$(cat "$CASE/stdout")" "Responses reply." "interactive turn completed"
stop_server

# ------------------------------------------------------------------ 20. 非流式 JSON（容器式会话目录）
new_case jsonapi basic --json
mkdir -p "$CASE/sess"
printf 'You are a coding agent. transcript={transcript_path} image={image_part}\n' > "$CASE/sess/prompt.md"
cat > "$CASE/sess/config.json" <<EOF
{"provider":"openai-responses","model":"fake-model","reasoning_effort":"high","workdir":"$WORK","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY","auth":"auto","stream":false,"status_line":true,"bash_timeout_s":120,"tool_output_max_chars":40000,"max_turns":1000,"context_window":500000,"parallel_tool_calls":true,"prompt_cache_key":true,"keep_reasoning_items":true,"send_reasoning":"auto"}
EOF
printf 'create proof.txt\n' > "$CASE/sess/task.md"
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/sess" SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy "$BIN" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "non-stream responses exit code"
check_file_eq "$CASE/stdout" "All done. Created proof.txt." "non-stream responses stdout"
check_file_eq "$WORK/proof.txt" "hello" "non-stream responses ran the tool"
check_file_has "$REQLOG" '"stream":false' "non-stream request flag"
check_file_has "$CASE/sess/transcript.json" '"type": "function_call_output"' "non-stream transcript kept"
stop_server
start_server basic "$CASE/req2.log" --json
mkdir -p "$CASE/sess2"
cp "$CASE/sess/prompt.md" "$CASE/sess2/prompt.md"
cat > "$CASE/sess2/config.json" <<EOF
{"provider":"anthropic","model":"claude-opus-5-5","reasoning_effort":"high","workdir":"$WORK","api_base":"http://127.0.0.1:$PORT","api_key_env":"ANTHROPIC_API_KEY","auth":"auto","stream":false,"status_line":true,"bash_timeout_s":120,"tool_output_max_chars":40000,"max_turns":1000,"context_window":1000000,"parallel_tool_calls":true,"prompt_cache_key":true,"keep_reasoning_items":true,"send_reasoning":"auto"}
EOF
printf 'create anth.txt\n' > "$CASE/sess2/task.md"
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/sess2" SHELLLOOM_HOME="$HOME_DIR" ANTHROPIC_API_KEY=dummy "$BIN" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "non-stream anthropic exit code"
check_file_eq "$CASE/stdout" "All done from Claude." "non-stream anthropic stdout"
check_exists "$WORK/anth.txt" "non-stream anthropic ran the tool"
stop_server
start_server basic "$CASE/req3.log" --json
mkdir -p "$CASE/sess3"
cp "$CASE/sess/prompt.md" "$CASE/sess3/prompt.md"
cat > "$CASE/sess3/config.json" <<EOF
{"provider":"openai-chat","model":"fake-chat","reasoning_effort":"high","workdir":"$WORK","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY","auth":"auto","stream":false,"status_line":true,"bash_timeout_s":120,"tool_output_max_chars":40000,"max_turns":1000,"parallel_tool_calls":true,"prompt_cache_key":true,"keep_reasoning_items":true,"send_reasoning":"auto"}
EOF
printf 'create chat.txt\n' > "$CASE/sess3/task.md"
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/sess3" SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy "$BIN" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "non-stream chat exit code"
check_file_eq "$CASE/stdout" "All done from chat." "non-stream chat stdout"
check_exists "$WORK/chat.txt" "non-stream chat ran the tool"
stop_server

# ------------------------------------------------------------------ 21. max_turns 停止条件
new_case maxturns basic
mkdir -p "$CASE/sess"
cp "$CASE/work/../sess/prompt.md" "$CASE/sess/prompt.md" 2>/dev/null || printf 'You are a coding agent. transcript={transcript_path} image={image_part}\n' > "$CASE/sess/prompt.md"
cat > "$CASE/sess/config.json" <<EOF
{"provider":"openai-responses","model":"fake-model","reasoning_effort":"high","workdir":"$WORK","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY","auth":"auto","stream":true,"status_line":true,"bash_timeout_s":120,"tool_output_max_chars":40000,"max_turns":1,"parallel_tool_calls":true}
EOF
printf 'budget one turn\n' > "$CASE/sess/task.md"
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/sess" SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy "$BIN" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "max_turns exit code"
check_file_has "$CASE/sess/log/result.md" '# stopped_max_turns' "max_turns status"
check_has "$(cat "$CASE/stdout")" "max_turns=1 reached" "max_turns summary"
check_eq "$(req_count "$REQLOG")" "1" "max_turns stopped before second model call"
stop_server

# ------------------------------------------------------------------ 22. 登录 / 状态 / 医生 / 登出
new_bare_case account
GRC=0
printf 'sk-test-123\n' | env SHELLLOOM_HOME="$HOME_DIR" "$BIN" login openai --default > "$CASE/stdout" 2> "$CASE/stderr" || GRC=$?
check_eq "$GRC" "0" "login exit code"
check_file_has "$HOME_DIR/config.json" '"gpt-6.1-sol"' "login set default model"
check_file_has "$HOME_DIR/config.json" '"openai-responses"' "login set default provider"
check_file_has "$HOME_DIR/auth.json" '"OPENAI_API_KEY": "sk-test-123"' "key saved in auth.json"
PERM=$(stat -c '%a' "$HOME_DIR/auth.json" 2>/dev/null || stat -f '%Lp' "$HOME_DIR/auth.json" 2>/dev/null)
check_eq "$PERM" "600" "auth.json is private (0600)"
( cd "$WORK" && env -u OPENAI_API_KEY -u ANTHROPIC_API_KEY SHELLLOOM_HOME="$HOME_DIR" "$BIN" status > "$CASE/stdout" 2> "$CASE/stderr" )
RC=$?
check_eq "$RC" "0" "status exit code"
check_has "$(cat "$CASE/stdout")" "openai-responses · gpt-6.1-sol · https://api.openai.com/v1" "status shows defaults"
check_has "$(cat "$CASE/stdout")" "saved in auth.json" "status shows saved key presence"
client doctor
check_eq "$RC" "0" "doctor exit code"
check_has "$(cat "$CASE/stdout")" "[ok] profile directory writable" "doctor home check"
check_has "$(cat "$CASE/stdout")" "[ok] bash available" "doctor bash check"
check_has "$(cat "$CASE/stdout")" "[ok] libcurl:" "doctor libcurl check"
client logout openai
check_eq "$RC" "0" "logout exit code"
check_not_has "$(cat "$HOME_DIR/auth.json")" "sk-test-123" "logout removed saved key"
client logout openai
check_has "$(cat "$CASE/stdout")" "No saved key" "second logout reports nothing saved"

new_bare_case deepseek_preset
GRC=0
printf 'sk-ds-123\n' | env SHELLLOOM_HOME="$HOME_DIR" "$BIN" login deepseek --default > "$CASE/stdout" 2> "$CASE/stderr" || GRC=$?
check_eq "$GRC" "0" "deepseek login exit code"
check_file_has "$HOME_DIR/config.json" '"openai-responses"' "deepseek preset uses Responses API"
check_file_has "$HOME_DIR/config.json" '"https://api.deepseek.com"' "deepseek preset uses official base URL"
check_file_has "$HOME_DIR/config.json" '"deepseek-flash"' "deepseek preset model"
check_file_has "$HOME_DIR/auth.json" '"DEEPSEEK_API_KEY": "sk-ds-123"' "deepseek key saved"
( cd "$WORK" && env -u DEEPSEEK_API_KEY SHELLLOOM_HOME="$HOME_DIR" "$BIN" status > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "deepseek status exit code"
check_has "$(cat "$CASE/stdout")" "openai-responses · deepseek-flash · https://api.deepseek.com" "deepseek status shows Responses defaults"

new_bare_case bedrock_preset
GRC=0
printf 'sk-br-123\n' | env SHELLLOOM_HOME="$HOME_DIR" "$BIN" login bedrock --region us-west-2 --default > "$CASE/stdout" 2> "$CASE/stderr" || GRC=$?
check_eq "$GRC" "0" "bedrock login exit code"
check_file_has "$HOME_DIR/config.json" '"anthropic"' "bedrock preset provider"
check_file_has "$HOME_DIR/config.json" '"https://bedrock-runtime.us-west-2.amazonaws.com/anthropic"' "bedrock region expanded"
check_file_has "$HOME_DIR/config.json" '"AWS_BEARER_TOKEN_BEDROCK"' "bedrock key variable"
check_file_has "$HOME_DIR/config.json" '"global.anthropic.claude-opus-5-5"' "bedrock preset model"
check_file_has "$HOME_DIR/auth.json" '"AWS_BEARER_TOKEN_BEDROCK": "sk-br-123"' "bedrock key saved"

new_bare_case azure_preset
GRC=0
printf 'sk-az-123\n' | env SHELLLOOM_HOME="$HOME_DIR" "$BIN" login azure --resource my-resource --deployment dep-1 --default > "$CASE/stdout" 2> "$CASE/stderr" || GRC=$?
check_eq "$GRC" "0" "azure login exit code"
check_file_has "$HOME_DIR/config.json" '"https://my-resource.openai.azure.com/openai/v1"' "azure resource expanded"
check_file_has "$HOME_DIR/config.json" '"dep-1"' "azure deployment used as model"
check_file_has "$HOME_DIR/config.json" '"AZURE_OPENAI_API_KEY"' "azure key variable"
GRC=0
printf '' | env SHELLLOOM_HOME="$HOME_DIR" "$BIN" login azure --default > "$CASE/stdout" 2> "$CASE/stderr" || GRC=$?
check_ne "$GRC" "0" "azure login without resource fails"
check_has "$(cat "$CASE/stderr")" "Enter a resource name like my-resource." "azure missing resource message"
GRC=0
printf '' | env SHELLLOOM_HOME="$HOME_DIR" "$BIN" login bedrock --region bad --default > "$CASE/stdout" 2> "$CASE/stderr" || GRC=$?
check_ne "$GRC" "0" "bedrock invalid region fails"
check_has "$(cat "$CASE/stderr")" '"bad" is not a region name like us-east-1.' "bedrock invalid region message"

new_case service_placeholders final_only
cat > "$HOME_DIR/config.json" <<EOF
{"profiles":{
  "placed":{"provider":"openai-responses","model":"fake-model","api_base":"http://127.0.0.1:$PORT/{resource}","resource":"v1","api_key_env":"OPENAI_API_KEY"},
  "missing":{"provider":"openai-responses","model":"fake-model","api_base":"https://{resource}.example/v1","api_key_env":"OPENAI_API_KEY"}
}}
EOF
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --profile placed -p "profile placeholder task" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "profile placeholder exit code"
check_file_eq "$CASE/stdout" "Responses reply." "profile placeholder stdout"
SD="$(sd)"
check_file_has "$SD/config.json" "\"api_base\": \"http://127.0.0.1:$PORT/v1\"" "profile placeholder expanded in session"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy \
    "$BIN" --profile missing -p "missing resource" > "$CASE/stdout" 2> "$CASE/stderr" )
check_ne "$?" "0" "profile missing placeholder fails"
check_has "$(cat "$CASE/stderr")" "Enter a resource name like my-resource." "profile missing placeholder message"
stop_server

# ------------------------------------------------------------------ 22e. ChatGPT OAuth 登录与刷新
new_case chatgpt_oauth final_only
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_AUTH_BASE="http://127.0.0.1:$PORT" \
    SHELLLOOM_NO_CATALOG_SYNC=1 "$BIN" login chatgpt --no-browser --port 0 --default \
    > "$CASE/login.out" 2> "$CASE/login.err" ) &
LOGIN_PID=$!
i=0
while [ "$i" -lt 100 ]; do grep -q '/api/accounts/authorize' "$CASE/login.out" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
AUTH_URL="$(grep '^http' "$CASE/login.out" | head -1)"
check_has "$AUTH_URL" "code_challenge_method=S256" "chatgpt login prints PKCE authorize URL"
check_has "$AUTH_URL" "agent_name_hint=ShellLoom" "chatgpt login authorizes ShellLoom"
curl -sL "$AUTH_URL" > /dev/null 2>&1
wait "$LOGIN_PID"
check_eq "$?" "0" "chatgpt login exit code"
check_has "$(cat "$CASE/login.out")" "Signed in with ChatGPT as test@example.com" "chatgpt login reports account"
check_file_has "$HOME_DIR/auth.json" '"chatgpt-access-1"' "chatgpt access token saved"
check_file_has "$HOME_DIR/auth.json" '"chatgpt-refresh-1"' "chatgpt refresh token saved"
check_file_has "$HOME_DIR/auth.json" '"active": "chatgpt-user-1"' "chatgpt active subject saved"
check_file_has "$HOME_DIR/config.json" '"auth": "chatgpt"' "chatgpt login sets default auth"
check_has "$(cat "$REQLOG")" 'GET /api/accounts/authorize' "chatgpt authorize endpoint called"
check_has "$(cat "$REQLOG")" 'POST /api/accounts/oauth/token' "chatgpt token endpoint called"
client status
check_has "$(cat "$CASE/stdout")" "ChatGPT sign-in: signed in as test@example.com" "status shows chatgpt sign-in"
run_resp "chatgpt task"
check_eq "$RC" "0" "chatgpt session exit code"
check_file_eq "$CASE/stdout" "Responses reply." "chatgpt session stdout"
REQ="$(req_chunk "$(req_count "$REQLOG")" "$REQLOG")"
check_has "$REQ" 'Authorization: Bearer chatgpt-access-1' "chatgpt access token sent"
SD="$(sd)"
check_file_has "$SD/.state/meta.json" '"auth": "chatgpt"' "chatgpt auth mode recorded"
# 使 token 过期以验证刷新
perl -pi -e 's/"expires_at": [0-9][^,]*/"expires_at": 1/' "$HOME_DIR/auth.json"
run_resp "chatgpt refresh task"
check_eq "$RC" "0" "chatgpt refresh exit code"
REQ="$(req_chunk "$(req_count "$REQLOG")" "$REQLOG")"
check_has "$REQ" 'Authorization: Bearer chatgpt-access-2' "chatgpt refreshed access token sent"
check_file_has "$HOME_DIR/auth.json" '"chatgpt-access-2"' "refreshed token saved"
client logout chatgpt
check_eq "$RC" "0" "chatgpt logout exit code"
check_file_not_has "$HOME_DIR/auth.json" '"chatgpt-access-2"' "chatgpt logout clears access token"
check_file_not_has "$HOME_DIR/auth.json" '"chatgpt-refresh-2"' "chatgpt logout clears refresh token"
client status
check_has "$(cat "$CASE/stdout")" "ChatGPT sign-in: not signed in" "status shows signed out"
stop_server

# ------------------------------------------------------------------ 22e2. Google ADC / Vertex 登录
new_case google_vertex final_only
cat > "$CASE/adc.json" <<'EOF'
{"type":"authorized_user","client_id":"cid","client_secret":"csecret","refresh_token":"grefresh"}
EOF
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_NO_CATALOG_SYNC=1 \
    GOOGLE_APPLICATION_CREDENTIALS="$CASE/adc.json" \
    SHELLLOOM_GOOGLE_TOKEN_URL="http://127.0.0.1:$PORT/google/token" \
    "$BIN" login vertex --project my-project --default > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "vertex login exit code"
check_has "$(cat "$CASE/stdout")" "New sessions use Google Vertex AI" "vertex login message"
check_file_has "$HOME_DIR/config.json" '"openai-chat"' "vertex preset provider"
check_file_has "$HOME_DIR/config.json" '"https://aiplatform.googleapis.com/v1/projects/my-project/locations/global/endpoints/openapi"' "vertex project expanded"
check_file_has "$HOME_DIR/config.json" '"auth": "google"' "vertex auth mode"
check_file_has "$HOME_DIR/config.json" '"google/gemini-4-neon"' "vertex preset model"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" GOOGLE_APPLICATION_CREDENTIALS="$CASE/adc.json" \
    "$BIN" status > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "google status exit code"
check_has "$(cat "$CASE/stdout")" "Google Cloud sign-in: available" "status shows google adc"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_NO_CATALOG_SYNC=1 OPENAI_API_KEY=dummy \
    GOOGLE_APPLICATION_CREDENTIALS="$CASE/adc.json" \
    SHELLLOOM_GOOGLE_TOKEN_URL="http://127.0.0.1:$PORT/google/token" SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --provider openai-chat --model fake-chat --api-base "http://127.0.0.1:$PORT/v1" \
    --api-key-env OPENAI_API_KEY -p "vertex task" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "vertex chat exit code"
check_file_eq "$CASE/stdout" "Chat reply." "vertex chat stdout"
REQ="$(req_chunk "$(req_count "$REQLOG")" "$REQLOG")"
check_has "$REQ" 'Authorization: Bearer google-access-1' "google access token sent"
SD="$(sd)"
check_file_has "$SD/.state/meta.json" '"auth": "google"' "google auth mode recorded"
check_has "$(cat "$REQLOG")" 'POST /google/token' "google token endpoint called"
GRC=0
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" GOOGLE_APPLICATION_CREDENTIALS="$CASE/missing.json" \
    "$BIN" login vertex --project my-project --default > "$CASE/stdout" 2> "$CASE/stderr" ) || GRC=$?
check_ne "$GRC" "0" "vertex login without adc fails"
check_has "$(cat "$CASE/stderr")" "No Google Cloud application default credentials" "vertex missing adc message"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_NO_CATALOG_SYNC=1 \
    GOOGLE_APPLICATION_CREDENTIALS="$CASE/adc.json" \
    SHELLLOOM_GOOGLE_TOKEN_URL="http://127.0.0.1:$PORT/google/token" \
    "$BIN" login vertex-claude --project my-project --default > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "vertex claude login exit code"
check_file_has "$HOME_DIR/config.json" '"anthropic"' "vertex claude provider"
check_file_has "$HOME_DIR/config.json" '"https://aiplatform.googleapis.com/v1/projects/my-project/locations/global"' "vertex claude base"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_NO_CATALOG_SYNC=1 ANTHROPIC_API_KEY=dummy \
    GOOGLE_APPLICATION_CREDENTIALS="$CASE/adc.json" \
    SHELLLOOM_GOOGLE_TOKEN_URL="http://127.0.0.1:$PORT/google/token" SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --provider anthropic --model fake-claude --api-base "http://127.0.0.1:$PORT" \
    --api-key-env ANTHROPIC_API_KEY -p "vertex claude task" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "vertex claude exit code"
check_file_eq "$CASE/stdout" "Anthropic reply." "vertex claude stdout"
REQ="$(req_chunk "$(req_count "$REQLOG")" "$REQLOG")"
check_has "$REQ" 'POST /publishers/anthropic/models/fake-claude:streamRawPredict' "vertex claude endpoint path"
check_has "$REQ" 'Authorization: Bearer google-access-1' "vertex claude bearer token"
check_has "$REQ" '"anthropic_version":"vertex-2023-10-16"' "vertex claude body version"
check_not_has "$REQ" '"model":' "vertex claude omits model from body"
stop_server

# ------------------------------------------------------------------ 22f. MCP 客户端（stdio 与 HTTP）
new_case mcp_cmd final_only
client mcp list
check_eq "$RC" "0" "mcp list empty exit code"
check_has "$(cat "$CASE/stdout")" "No MCP servers" "mcp list reports none"
client mcp add echo --env MCP_GREETING=hi -- "$ROOT/tests/fixtures/mcp_stub.sh"
check_eq "$RC" "0" "mcp add stdio exit code"
check_has "$(cat "$CASE/stdout")" "Added echo:" "mcp add stdio output"
check_file_has "$HOME_DIR/config.json" '"MCP_GREETING": "hi"' "mcp add stores env"
check_file_has "$HOME_DIR/config.json" '"command":' "mcp add stores command"
client mcp list
check_has "$(cat "$CASE/stdout")" "echo" "mcp list shows stdio server"
client mcp tools echo
check_eq "$RC" "0" "mcp tools exit code"
check_has "$(cat "$CASE/stdout")" "Echo text back (hi)" "mcp tools passes expanded env"
client mcp tools echo echo --json
check_eq "$RC" "0" "mcp tools json exit code"
check_has "$(cat "$CASE/stdout")" '"name": "echo"' "mcp tools json has tool"
check_has "$(cat "$CASE/stdout")" '"inputSchema"' "mcp tools json has schema"
client mcp tools echo echo
check_has "$(cat "$CASE/stdout")" "Input schema:" "mcp tools shows schema"
check_has "$(cat "$CASE/stdout")" '"text"' "mcp tools schema lists property"
client mcp call echo echo '{"text":"hello"}'
check_eq "$RC" "0" "mcp call exit code"
check_file_eq "$CASE/stdout" "echo:hello" "mcp call prints result text"
client mcp call echo fail '{}'
check_ne "$RC" "0" "mcp call isError exits nonzero"
check_file_eq "$CASE/stdout" "failed" "mcp call prints error text"
client mcp call echo missing '{}'
check_ne "$RC" "0" "mcp call unknown tool fails"
client mcp add docs --url "http://127.0.0.1:$PORT/mcp"
check_eq "$RC" "0" "mcp add http exit code"
client mcp tools docs
check_eq "$RC" "0" "mcp http tools exit code"
check_has "$(cat "$CASE/stdout")" "http_tool  HTTP tool" "mcp http tools lists tool"
client mcp call docs http_tool '{}'
check_eq "$RC" "0" "mcp http call exit code"
check_file_eq "$CASE/stdout" "http-ok" "mcp http call result"
client mcp resources echo
check_eq "$RC" "0" "mcp resources exit code"
check_has "$(cat "$CASE/stdout")" "file:///notes/todo.md" "mcp resources lists resource"
check_has "$(cat "$CASE/stdout")" "A todo list" "mcp resources shows description"
client mcp resources echo --templates --json
check_eq "$RC" "0" "mcp resource templates exit code"
check_has "$(cat "$CASE/stdout")" '"uriTemplate"' "mcp resources --templates json"
client mcp read-resource echo file:///notes/todo.md
check_eq "$RC" "0" "mcp read-resource exit code"
check_has "$(cat "$CASE/stdout")" 'ship it' "mcp read-resource prints content"
client mcp prompts echo
check_eq "$RC" "0" "mcp prompts exit code"
check_has "$(cat "$CASE/stdout")" "review" "mcp prompts lists prompt"
client mcp get-prompt echo review '{"path":"README.md"}'
check_eq "$RC" "0" "mcp get-prompt exit code"
check_has "$(cat "$CASE/stdout")" 'Please review the changes.' "mcp get-prompt shows messages"
client mcp remove echo
check_eq "$RC" "0" "mcp remove exit code"
check_file_not_has "$HOME_DIR/config.json" '"echo"' "mcp remove deletes server"
run_resp "use mcp"
check_eq "$RC" "0" "mcp context run exit code"
REQ="$(req_chunk "$(req_count "$REQLOG")" "$REQLOG")"
check_has "$REQ" '<mcp_servers>' "mcp servers injected into context"
check_has "$REQ" '- docs' "mcp context lists configured server"
check_not_has "$REQ" '- echo' "removed mcp server absent from context"
stop_server

# ------------------------------------------------------------------ 22g. ACP v1（stdio JSON-RPC）
new_case acp_basic basic
ACP_IN="$CASE/acp.in"
mkfifo "$ACP_IN"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_NO_CATALOG_SYNC=1 OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY \
    acp < "$ACP_IN" > "$CASE/stdout" 2> "$CASE/stderr" ) &
ACP_PID=$!
exec 3> "$ACP_IN"
printf '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientCapabilities":{}}}\n' >&3
i=0
while [ "$i" -lt 100 ]; do grep -qF '"id":1' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
check_has "$(cat "$CASE/stdout")" '"protocolVersion":1' "acp initialize protocolVersion"
check_has "$(cat "$CASE/stdout")" '"name":"shellloom"' "acp initialize agentInfo"
check_has "$(cat "$CASE/stdout")" '"loadSession":true' "acp initialize capabilities"
WORK_REAL="$(cd "$WORK" && pwd -P)"
printf '{"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":"%s","mcpServers":[]}}\n' "$WORK_REAL" >&3
i=0
while [ "$i" -lt 100 ]; do grep -qF '"id":2' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
SID="$(sed -n 's/.*"id":2,"result":{"sessionId":"\([^"]*\)".*/\1/p' "$CASE/stdout" | tail -1)"
if [ -n "$SID" ]; then t_ok; else t_fail "acp session/new returned sessionId"; fi
check_has "$(cat "$CASE/stdout")" '"sessionId":"' "acp session/new response"
printf '{"jsonrpc":"2.0","id":3,"method":"session/prompt","params":{"sessionId":"%s","prompt":[{"type":"text","text":"Create proof.txt"}]}}\n' "$SID" >&3
i=0
while [ "$i" -lt 150 ]; do grep -qF '"id":3' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
ACP_OUT="$(cat "$CASE/stdout")"
check_has "$ACP_OUT" '"sessionUpdate":"agent_message_chunk"' "acp streams assistant text"
check_has "$ACP_OUT" '"sessionUpdate":"tool_call"' "acp streams tool call start"
check_has "$ACP_OUT" '"kind":"execute"' "acp tool call kind"
check_has "$ACP_OUT" '"sessionUpdate":"tool_call_update"' "acp streams tool call end"
check_has "$ACP_OUT" '"status":"completed"' "acp tool call completed"
check_has "$ACP_OUT" '"id":3,"result":{"stopReason":"end_turn"}' "acp prompt stop reason"
check_file_eq "$WORK/proof.txt" "hello" "acp prompt ran bash tool"
printf '{"jsonrpc":"2.0","id":4,"method":"session/load","params":{"sessionId":"%s","cwd":"%s","mcpServers":[]}}\n' "$SID" "$WORK_REAL" >&3
i=0
while [ "$i" -lt 100 ]; do grep -qF '"id":4' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
ACP_OUT="$(cat "$CASE/stdout")"
check_has "$ACP_OUT" '"id":4,"result":{}' "acp session/load response"
check_has "$ACP_OUT" '"sessionUpdate":"user_message_chunk"' "acp session/load replays user message"
exec 3>&-
wait "$ACP_PID"
check_eq "$?" "0" "acp exit code"
check_file_eq "$CASE/stderr" "" "acp keeps stderr clean"
stop_server

# ------------------------------------------------------------------ 22h. Web UI（仅本机 HTTP + SSE）
new_case web_ui basic
printf '{"model":"fake-model","api_base":"http://127.0.0.1:%s/v1","api_key_env":"OPENAI_API_KEY"}\n' "$PORT" > "$HOME_DIR/config.json"
( cd "$WORK" && exec env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_NO_CATALOG_SYNC=1 OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" web --no-open --json > "$CASE/web.out" 2> "$CASE/web.err" ) &
WEB_PID=$!
i=0
while [ "$i" -lt 100 ]; do grep -q '"url"' "$CASE/web.out" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
WEB_URL="$(sed -n 's/.*"url":"\([^"]*\)".*/\1/p' "$CASE/web.out")"
check_has "$WEB_URL" "http://127.0.0.1:" "web prints local URL"
curl -sS "$WEB_URL" > "$CASE/page.html" 2>/dev/null
check_has "$(cat "$CASE/page.html")" "<title>ShellLoom</title>" "web serves HTML interface"
curl -sS "${WEB_URL}api/state" > "$CASE/state.json" 2>/dev/null
check_has "$(cat "$CASE/state.json")" '"model":"fake-model"' "web state shows default model"
curl -sS -X POST -H 'Content-Type: application/json' -d '{}' "${WEB_URL}api/sessions" > "$CASE/created.json" 2>/dev/null
WEB_SID="$(sed -n 's/.*"sessionId":"\([^"]*\)".*/\1/p' "$CASE/created.json")"
if [ -n "$WEB_SID" ]; then t_ok; else t_fail "web creates a session"; fi
curl -sS -N -X POST -H 'Content-Type: application/json' -d '{"text":"Create proof.txt"}' \
    "${WEB_URL}api/sessions/$WEB_SID/prompt" > "$CASE/sse.txt" 2>/dev/null
SSE="$(cat "$CASE/sse.txt")"
check_has "$SSE" '"type":"delta"' "web SSE streams assistant text"
check_has "$SSE" '"type":"tool_start"' "web SSE streams tool start"
check_has "$SSE" '"type":"tool_end"' "web SSE streams tool end"
check_has "$SSE" '"type":"done"' "web SSE emits done"
check_has "$SSE" 'All done. Created proof.txt.' "web SSE final reply"
check_file_eq "$WORK/proof.txt" "hello" "web prompt ran bash tool"
curl -sS "${WEB_URL}api/sessions/$WEB_SID" > "$CASE/detail.json" 2>/dev/null
check_has "$(cat "$CASE/detail.json")" '"role":"user"' "web session detail has user message"
check_has "$(cat "$CASE/detail.json")" '"role":"tool"' "web session detail has tool message"
check_has "$(cat "$CASE/detail.json")" "All done. Created proof.txt." "web session detail has final reply"
curl -sS -X POST -H 'Content-Type: application/json' -d '{"save":"webprofile"}' \
    "${WEB_URL}api/sessions/$WEB_SID/profile" > "$CASE/profile.json" 2>/dev/null
check_file_has "$HOME_DIR/config.json" '"webprofile"' "web saves connection profile"
curl -sS "${WEB_URL}api/sessions?all=1" > "$CASE/list.json" 2>/dev/null
check_has "$(cat "$CASE/list.json")" "$WEB_SID" "web lists sessions"
curl -sS -X POST -H 'Content-Type: application/json' -d '{}' \
    "${WEB_URL}api/sessions/$WEB_SID/undo" > "$CASE/undo.json" 2>/dev/null
check_has "$(cat "$CASE/undo.json")" '"ok":true' "web undo endpoint works"
if [ ! -e "$WORK/proof.txt" ]; then t_ok; else t_fail "web undo removed created file"; fi
curl -sS -X DELETE "${WEB_URL}api/sessions/$WEB_SID" > "$CASE/delete.json" 2>/dev/null
check_has "$(cat "$CASE/delete.json")" '"ok":true' "web delete endpoint works"
if [ ! -d "$HOME_DIR/sessions/$WEB_SID" ]; then t_ok; else t_fail "web delete trashed session"; fi
kill "$WEB_PID" 2>/dev/null
wait "$WEB_PID" 2>/dev/null
check_file_eq "$CASE/web.err" "" "web keeps stderr clean"
stop_server

# ------------------------------------------------------------------ 22h1. Web UI 后续问题建议（next_question）
new_case web_suggestion suggest_once
printf '{"model":"fake-model","api_base":"http://127.0.0.1:%s/v1","api_key_env":"OPENAI_API_KEY","next_question":true}\n' "$PORT" > "$HOME_DIR/config.json"
( cd "$WORK" && exec env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_NO_CATALOG_SYNC=1 OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" web --no-open --json > "$CASE/web.out" 2> "$CASE/web.err" ) &
WEB_PID=$!
i=0
while [ "$i" -lt 100 ]; do grep -q '"url"' "$CASE/web.out" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
WEB_URL="$(sed -n 's/.*"url":"\([^"]*\)".*/\1/p' "$CASE/web.out")"
curl -sS "${WEB_URL}api/state" > "$CASE/state.json" 2>/dev/null
check_has "$(cat "$CASE/state.json")" '"next_question":true' "web state exposes next_question"
curl -sS -X POST -H 'Content-Type: application/json' -d '{}' "${WEB_URL}api/sessions" > "$CASE/created.json" 2>/dev/null
WEB_SID="$(sed -n 's/.*"sessionId":"\([^"]*\)".*/\1/p' "$CASE/created.json")"
curl -sS -N -X POST -H 'Content-Type: application/json' -d '{"text":"hello"}' \
    "${WEB_URL}api/sessions/$WEB_SID/prompt" > "$CASE/sse.txt" 2>/dev/null
check_has "$(cat "$CASE/sse.txt")" 'First reply.' "web suggestion main reply"
curl -sS -X POST -H 'Content-Type: application/json' -d '{}' \
    "${WEB_URL}api/sessions/$WEB_SID/suggestion" > "$CASE/suggestion.json" 2>/dev/null
SUG_OUT="$(cat "$CASE/suggestion.json")"
check_has "$SUG_OUT" '"suggestion":"Follow up?"' "web suggestion endpoint returns text"
check_eq "$(req_count "$REQLOG")" "2" "suggestion makes one extra request"
REQ="$(req_chunk 2 "$REQLOG")"
check_has "$REQ" 'Predict the person' "suggestion prompt sent"
check_has "$REQ" '"tools":[]' "suggestion has no tools"
check_file_has "$HOME_DIR/sessions/$WEB_SID/.state/suggestion.json" '"text": "Follow up?"' "suggestion cached in session state"
curl -sS -X POST -H 'Content-Type: application/json' -d '{}' \
    "${WEB_URL}api/sessions/$WEB_SID/suggestion" > "$CASE/suggestion2.json" 2>/dev/null
check_has "$(cat "$CASE/suggestion2.json")" '"cached":true' "second suggestion cached"
check_eq "$(req_count "$REQLOG")" "2" "cached suggestion makes no request"
kill "$WEB_PID" 2>/dev/null
wait "$WEB_PID" 2>/dev/null
stop_server

# ------------------------------------------------------------------ 22i. 更新命令（源码构建说明）
new_bare_case update_cmd
client update
check_eq "$RC" "1" "update outside source checkout fails"
check_has "$(cat "$CASE/stderr")" "source" "update explains source build"

# ------------------------------------------------------------------ 23. 交互式（管道输入）
new_case repl basic
run_pipe "/help\n/status\nplease create proof.txt\n/export out.md\n/export out.html\n/cost\n/quit\n" \
    --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "repl pipe exit code"
OUT="$(cat "$CASE/stdout")"
check_has "$OUT" "Commands:" "repl help"
check_has "$OUT" "model:" "repl status"
check_has "$OUT" '$ echo hello > proof.txt && cat proof.txt' "repl shows tool command"
check_has "$OUT" "All done. Created proof.txt." "repl streams final reply"
check_has "$OUT" "model calls: 2" "repl cost command"
check_has "$(req_chunk 1 "$REQLOG")" '<context>' "fresh interactive first message carries context"
check_has "$(req_chunk 1 "$REQLOG")" 'please create proof.txt' "interactive user text sent"
check_exists "$WORK/out.md" "repl /export markdown"
check_file_has "$WORK/out.md" '## Assistant' "exported markdown has assistant section"
check_file_has "$WORK/out.md" 'All done. Created proof.txt.' "exported markdown has final reply"
check_exists "$WORK/out.html" "repl /export html"
check_file_has "$WORK/out.html" '<!DOCTYPE html>' "exported html document"
check_file_has "$(sd)/session.json" '"interactive": true' "interactive session recorded"
stop_server

# 位置参数作为首条交互消息
new_case initial final_only
run_pipe "/quit\n" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY "hello from argv"
check_eq "$RC" "0" "positional initial message exit code"
check_has "$(req_chunk 1 "$REQLOG")" 'hello from argv' "positional initial message sent"
check_has "$(cat "$CASE/stdout")" "Responses reply." "positional initial reply shown"
stop_server

# ------------------------------------------------------------------ 24. 中断（SIGINT 终止子进程组并收尾 transcript）
new_case interrupt long_command
( cd "$WORK" && exec env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY -p "sleep long" ) \
    > "$CASE/stdout" 2> "$CASE/stderr" &
CPID=$!
sleep 1.2
kill -INT "$CPID" 2>/dev/null
wait "$CPID"
IRC=$?
check_eq "$IRC" "130" "interrupted headless exit code"
check_file_has "$(sd)/transcript.json" '[interrupted by the user before this finished]' "open tool call closed on interrupt"
check_file_has "$(sd)/transcript.json" 'the user interrupted your previous turn' "interrupt note for the model"
check_file_has "$(sd)/log/result.md" '# cancelled' "interrupt result status"
if pgrep -f '^sleep 30$' >/dev/null 2>&1; then t_fail "child sleep process survived interrupt"; else t_ok; fi
stop_server

# ------------------------------------------------------------------ 24b. 正在运行的会话拒绝被删除
new_case delete_locked long_command
( cd "$WORK" && exec env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY -p "sleep locked" ) \
    > "$CASE/stdout" 2> "$CASE/stderr.agent" &
DPID=$!
sleep 1.0
SD="$(sd)"
DID="$(basename "$SD")"
client sessions delete "$DID"
check_ne "$RC" "0" "delete active session refused"
check_has "$(cat "$CASE/stderr")" "in use" "delete active session explains lock"
check_exists "$SD/transcript.json" "active session not moved to trash"
kill -INT "$DPID" 2>/dev/null
wait "$DPID" 2>/dev/null
stop_server

# ------------------------------------------------------------------ 25. --json 事件流
new_case json_events basic
run_resp "Create proof.txt" --json
check_eq "$RC" "0" "json events exit code"
JSONOUT="$CASE/stdout"
check_eq "$(grep -vc '^{' "$JSONOUT")" "0" "json stdout is one object per line"
check_file_has "$JSONOUT" '"type":"session","schema":1,"id":"' "json session event"
check_file_has "$JSONOUT" '"version":"0.1.0"' "json session version"
check_file_has "$JSONOUT" '"model":"fake-model"' "json session model"
check_file_has "$JSONOUT" '"resumed":false' "json session resumed flag"
check_file_has "$JSONOUT" '"type":"model_call","turn":1' "json model_call event"
check_file_has "$JSONOUT" '"type":"text","delta":"I will create the file."' "json text delta event"
check_file_has "$JSONOUT" '"type":"usage","turn":1,"context_tokens":100,"input_tokens":100,"cached_tokens":20' "json usage event"
check_file_has "$JSONOUT" '"model_latency_s":' "json usage carries model latency"
check_file_has "$JSONOUT" '"last_first_token_s":' "json usage carries first token timing"
check_file_has "$JSONOUT" '"tool_failures":' "json usage carries tool failure count"
check_file_has "$JSONOUT" '"type":"tool_start","name":"bash","args":{"command":"echo hello > proof.txt && cat proof.txt","timeout_s":10}' "json tool_start event"
check_file_has "$JSONOUT" '"output_path":"'"$(sd)"'/log/outputs/t001_c1.txt"' "json tool_start output path"
check_file_has "$JSONOUT" '"type":"tool_end","name":"bash"' "json tool_end event"
check_file_has "$JSONOUT" '"result":"hello\n[exit 0, ' "json tool_end carries result"
check_file_has "$JSONOUT" '"type":"result","status":"done","summary":"All done. Created proof.txt.","session":"' "json result fields"
check_file_has "$JSONOUT" '"model":"fake-model","usage":{"model_calls":2,"tool_calls":1,"input_tokens":250,"cached_tokens":50' "json result usage"
check_file_eq "$CASE/stderr" "" "json mode keeps stderr clean"
check_file_has "$(sd)/log/result.md" '# done' "json mode still writes result.md"
stop_server

new_case json_retry retry_429
run_resp "Retry me" --json
check_eq "$RC" "0" "json retry exit code"
check_file_has "$CASE/stdout" '"type":"retry"' "json retry event"
check_file_has "$CASE/stdout" '"attempt":1' "json retry attempt"
check_file_has "$CASE/stdout" '"type":"result"' "json retry result event"
stop_server

new_case json_error auth_fail
run_resp "Fail me" --json
check_eq "$RC" "1" "json error exit code"
check_eq "$(grep -vc '^{' "$CASE/stdout")" "0" "json error stdout is one object per line"
check_file_has "$CASE/stdout" '"type":"result"' "json error result event"
check_file_has "$CASE/stdout" '"status":"error"' "json error status"
check_file_has "$CASE/stdout" '"model":"fake-model","usage":' "json error result usage"
stop_server

new_case json_container final_only
mkdir -p "$CASE/sess"
printf 'You are a coding agent. transcript={transcript_path} image={image_part}\n' > "$CASE/sess/prompt.md"
cat > "$CASE/sess/config.json" <<EOF
{"provider":"openai-responses","model":"fake-model","reasoning_effort":"high","workdir":"$WORK","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY","auth":"auto","stream":true,"status_line":true,"bash_timeout_s":120,"tool_output_max_chars":40000,"max_turns":1000,"context_window":500000,"parallel_tool_calls":true}
EOF
printf 'say hello\n' > "$CASE/sess/task.md"
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/sess" SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy "$BIN" --json > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "json container exit code"
check_eq "$(grep -vc '^{' "$CASE/stdout")" "0" "json container stdout is one object per line"
check_file_has "$CASE/stdout" '"type":"session"' "json container session event"
check_file_has "$CASE/stdout" '"type":"result","status":"done"' "json container result event"
check_file_has "$CASE/stdout" '"session":"'"$CASE"'/sess"' "json container result session"
check_file_has "$CASE/stdout" '"status":"done"' "json container status"
check_file_eq "$CASE/stderr" "" "json container keeps stderr clean"
stop_server

new_bare_case json_interactive
client --json
check_eq "$RC" "2" "json interactive rejected"
check_has "$(cat "$CASE/stderr")" "headless mode" "json interactive error message"

new_case utf8_title final_only
ZH_LONG="这是一个很长的中文任务标题用来测试会话列表是否会在多字节字符中间截断导致乱码以及显示问题需要超过二十一个汉字才能触发字节截断"
run_resp "$ZH_LONG"
check_eq "$RC" "0" "utf8 title run exit code"
stop_server
client sessions
check_eq "$RC" "0" "utf8 title sessions exit code"
LC_ALL=C tail -n 1 "$CASE/stdout" | LC_ALL=C cut -b57- > "$CASE/title.txt"
printf '%s' "$ZH_LONG" | LC_ALL=C head -c 63 > "$CASE/title.expected"
printf '\n' >> "$CASE/title.expected"
if cmp -s "$CASE/title.txt" "$CASE/title.expected"; then t_ok; else t_fail "session title is valid UTF-8 and cut at a character boundary"; fi

new_case json_fork final_only
run_resp "first task" --json
check_eq "$RC" "0" "json fork setup exit code"
FIRST_JSON_SD="$(sd)"
stop_server
start_server final_only "$CASE/req2.log"
run_resp "fork follow-up" -c --fork --json --model forked-model --api-base "http://127.0.0.1:1/v1"
check_eq "$RC" "0" "json fork exit code"
check_file_eq "$CASE/stderr" "" "json fork keeps stderr clean"
check_file_has "$CASE/stdout" '"type":"session"' "json resumed/forked run has session event"
check_file_has "$CASE/stdout" '"model":"forked-model"' "json session event reflects --model override"
check_file_has "$CASE/stdout" '"resumed":true' "json session event marks resumed"
check_file_has "$CASE/stdout" '"status":"replied"' "json fork result status"
check_file_has "$(sd)/config.json" '"api_base": "http://127.0.0.1:'"$PORT"'/v1"' "resume keeps saved api_base"
check_file_has "$(sd)/config.json" '"model": "forked-model"' "resume saves --model override"
check_ne "$FIRST_JSON_SD" "$(sd)" "json fork created a new session"
stop_server

new_bare_case json_bad_container
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/missing" SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy "$BIN" --json > "$CASE/stdout" 2> "$CASE/stderr" )
RC=$?
check_eq "$RC" "1" "missing SHELLLOOM_SESSION exit code"
check_file_eq "$CASE/stderr" "" "missing SHELLLOOM_SESSION keeps stderr clean in json mode"
check_file_has "$CASE/stdout" '"type":"result","status":"error"' "missing SHELLLOOM_SESSION emits result event"
check_file_has "$CASE/stdout" '"error_code":"invalid_session"' "missing SHELLLOOM_SESSION error code"
check_file_has "$CASE/stdout" 'not a session directory' "missing SHELLLOOM_SESSION result summary"
if [ ! -e "$CASE/missing" ]; then t_ok; else t_fail "missing SHELLLOOM_SESSION directory was created"; fi
mkdir -p "$CASE/empty_sess"
( cd "$WORK" && env SHELLLOOM_SESSION="$CASE/empty_sess" SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy "$BIN" --json > "$CASE/stdout" 2> "$CASE/stderr" )
RC=$?
check_eq "$RC" "1" "incomplete container session exit code"
check_file_eq "$CASE/stderr" "" "incomplete container session keeps stderr clean"
check_file_has "$CASE/stdout" 'missing config.json' "incomplete container session names missing file"
check_file_has "$CASE/stdout" '"type":"result"' "incomplete container session emits result event"
if [ ! -e "$CASE/empty_sess/log" ]; then t_ok; else t_fail "invalid container session created log directory"; fi

new_bare_case json_early_model
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" "$BIN" --provider openai-chat --api-base "http://127.0.0.1:1/v1" \
    --api-key-env OPENAI_API_KEY --json -p "hello" > "$CASE/stdout" 2> "$CASE/stderr" )
RC=$?
check_eq "$RC" "1" "json missing model exit code"
check_file_eq "$CASE/stderr" "" "json missing model keeps stderr clean"
check_file_has "$CASE/stdout" '"type":"result","status":"error"' "json missing model emits result event"
check_file_has "$CASE/stdout" '"error_code":"missing_model"' "json missing model error code"
check_file_has "$CASE/stdout" 'needs a model' "json missing model result summary"

new_case repl_model final_only
run_pipe "/model switched-model\n/quit\n" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "repl /model exit code"
check_has "$(cat "$CASE/stdout")" "model set to switched-model" "repl /model confirmation"
check_file_has "$(sd)/log/journal.jsonl" '"kind":"api_switch"' "repl /model journal kind"
check_file_has "$(sd)/log/journal.jsonl" '"model":"switched-model","before":"fake-model","after":"switched-model"' "repl /model journal before/after"
check_file_has "$(sd)/config.json" '"model": "switched-model"' "repl /model saved to session config"
stop_server

# ------------------------------------------------------------------ 25a. models / check 子命令
new_bare_case models_cmd
client models
check_eq "$RC" "0" "models exit code"
MODELS_OUT="$(cat "$CASE/stdout")"
check_has "$MODELS_OUT" "Default: openai-responses · gpt-6.1-sol" "models shows default"
check_has "$MODELS_OUT" "deepseek-v4-pro" "models lists built-in catalog"
client models --provider anthropic
check_eq "$RC" "0" "models anthropic exit code"
check_has "$(cat "$CASE/stdout")" "Default: anthropic · claude-opus-5-5" "models provider default"
new_case models_sync final_only
client models --sync --catalog-url "http://127.0.0.1:$PORT/catalog"
check_eq "$RC" "0" "models sync exit code"
check_has "$(cat "$CASE/stdout")" "Synced 1 model entries" "models sync count"
check_file_has "$HOME_DIR/models.json" '"new-catalog-model"' "models sync writes catalog cache"
check_file_has "$HOME_DIR/models.json" '"context_window": 777000' "models sync stores context window"
check_file_has "$HOME_DIR/models.json" '"catalog_synced"' "models sync records sync time"
printf '{"model":"new-catalog-model"}\n' > "$HOME_DIR/config.json"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY -p "catalog model" \
    > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "catalog model run exit code"
check_file_eq "$CASE/stdout" "Responses reply." "catalog model run stdout"
SD="$(sd)"
check_file_has "$SD/config.json" '"context_window": 777000' "catalog model fills session context window"
check_file_has "$SD/.state/meta.json" '"cost_known": true' "catalog model pricing known"
client models
check_has "$(cat "$CASE/stdout")" "Catalog cache: 1 model(s)" "models listing shows catalog cache"
stop_server

new_case catalog_auto final_only
printf '{"model_catalog_url":"http://127.0.0.1:%s/catalog"}\n' "$PORT" > "$HOME_DIR/config.json"
( cd "$WORK" && printf '/quit\n' | env -u SHELLLOOM_NO_CATALOG_SYNC SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy \
    "$BIN" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY \
    > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "catalog auto interactive exit code"
i=0
while [ "$i" -lt 80 ]; do
    if grep -q catalog_synced "$HOME_DIR/models.json" 2>/dev/null; then break; fi
    sleep 0.05
    i=$((i + 1))
done
check_file_has "$HOME_DIR/models.json" '"new-catalog-model"' "catalog auto sync fetches models in background"
check_file_has "$HOME_DIR/models.json" '"catalog_synced"' "catalog auto sync records time"
check_has "$(cat "$REQLOG")" 'GET /catalog' "catalog auto sync requested configured URL"
stop_server

new_case catalog_disabled final_only
printf '{"model_catalog_url":null}\n' > "$HOME_DIR/config.json"
( cd "$WORK" && printf '/quit\n' | env -u SHELLLOOM_NO_CATALOG_SYNC SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy \
    "$BIN" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY \
    > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "catalog disabled exit code"
sleep 0.2
if [ ! -e "$HOME_DIR/models.json" ]; then t_ok; else t_fail "disabled catalog sync writes nothing"; fi
check_eq "$(req_count "$REQLOG")" "0" "disabled catalog sync makes no request"
stop_server

new_case model_options final_only
client models --sync --catalog-url "http://127.0.0.1:$PORT/catalog"
check_eq "$RC" "0" "model options sync exit code"
cat > "$HOME_DIR/config.json" <<EOF
{"model":"new-catalog-model","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY",
 "model_options":{"new-catalog-model":{"context_window":555000,"max_output_tokens":1234,"reasoning_effort":"max"}}}
EOF
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" -p "options model" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "model options run exit code"
SD="$(sd)"
check_file_has "$SD/config.json" '"context_window": 555000' "model_options overrides catalog context window"
check_file_has "$SD/config.json" '"max_output_tokens": 1234' "model_options sets max_output_tokens"
check_file_has "$SD/config.json" '"reasoning_effort": "high"' "effort fits to nearest supported level"
check_has "$(req_chunk 2 "$REQLOG")" '"reasoning":{"effort":"high"}' "fitted effort sent to provider"
check_file_has "$HOME_DIR/models.json" '"efforts"' "models sync stores effort metadata"
check_file_has "$HOME_DIR/models.json" '"new-catalog-model": "low high"' "efforts metadata contains levels"
stop_server

new_case repl_model_options final_only
cat > "$HOME_DIR/config.json" <<'EOF'
{"model_options":{"switched-model":{"context_window":444000,"reasoning_effort":"low"}}}
EOF
run_pipe "/model switched-model\n/quit\n" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "repl model options exit code"
SD="$(sd)"
check_file_has "$SD/config.json" '"context_window": 444000' "repl /model applies model_options context window"
check_file_has "$SD/config.json" '"reasoning_effort": "low"' "repl /model applies model_options effort"
stop_server

new_case check_cmd basic
client check --provider openai-responses --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY --model fake-model
check_eq "$RC" "0" "check exit code"
CHECK_OUT="$(cat "$CASE/stdout")"
check_has "$CHECK_OUT" "ShellLoom 0.1.0 check: openai-responses" "check header"
check_has "$CHECK_OUT" "OK agent run: status done after 2 model calls" "check agent run"
check_has "$CHECK_OUT" "OK function tool call (bash) accepted and executed" "check tool call"
check_has "$CHECK_OUT" "tokens: input 250 (cached 50), output 35" "check tokens"
check_has "$CHECK_OUT" "All checks passed." "check summary"
stop_server

# ------------------------------------------------------------------ 25b. skills / stats / gc 子命令
new_bare_case skills_cmd
mkdir -p "$HOME_DIR/skills/release" "$WORK/.shellloom/skills/project"
cat > "$HOME_DIR/skills/release/SKILL.md" <<'EOF'
---
name: release
description: Cut a release
---
body
EOF
cat > "$WORK/.shellloom/skills/project/SKILL.md" <<'EOF'
---
name: project-skill
description: Project only
---
body
EOF
client skills
check_eq "$RC" "0" "skills exit code"
check_has "$(cat "$CASE/stdout")" "release  Cut a release" "skills lists user skill"
check_has "$(cat "$CASE/stdout")" "$HOME_DIR/skills/release/SKILL.md" "skills prints path"
check_not_has "$(cat "$CASE/stdout")" "project-skill" "untrusted project skill left out"
check_has "$(cat "$CASE/stdout")" "not trusted" "skills explains trust"

new_case stats_cmd basic
run_resp "Create proof.txt"
check_eq "$RC" "0" "stats setup exit code"
stop_server
client stats
check_eq "$RC" "0" "stats exit code"
check_has "$(cat "$CASE/stdout")" "Sessions: 1" "stats counts sessions"
check_has "$(cat "$CASE/stdout")" "Model calls: 2" "stats counts model calls"
check_has "$(cat "$CASE/stdout")" "input 250 (cached 50), output 35" "stats token totals"
check_has "$(cat "$CASE/stdout")" "Latency: model avg " "stats latency summary"
check_has "$(cat "$CASE/stdout")" "| tool avg " "stats tool latency summary"
check_has "$(cat "$CASE/stdout")" "Reliability: retries 0 | tool failures 0/1 | compactions 0" "stats reliability summary"
client stats --by-model
check_eq "$RC" "0" "stats by-model exit code"
check_has "$(cat "$CASE/stdout")" "fake-model" "stats by-model row"
check_has "$(cat "$CASE/stdout")" "avg " "stats by-model latency column"

new_case stats_retry retry_429
run_resp "retry please"
check_eq "$RC" "0" "stats retry setup exit code"
stop_server
client stats
check_eq "$RC" "0" "stats retry exit code"
check_has "$(cat "$CASE/stdout")" "Reliability: retries 1 (wait " "stats counts retries"
check_has "$(cat "$CASE/stdout")" "Latency: model avg " "stats retry latency summary"

new_bare_case gc_cmd
mkdir -p "$HOME_DIR/sessions/.trash/old-session" "$HOME_DIR/sessions/.trash/new-session" \
         "$HOME_DIR/trace/ghost" "$HOME_DIR/sessions/live-session"
printf 'old' > "$HOME_DIR/sessions/.trash/old-session/data"
printf 'new' > "$HOME_DIR/sessions/.trash/new-session/data"
printf 'trace' > "$HOME_DIR/trace/ghost/data"
touch -t 202001010000 "$HOME_DIR/sessions/.trash/old-session"
client gc --days nope
check_ne "$RC" "0" "gc rejects invalid days"
check_exists "$HOME_DIR/sessions/.trash/new-session" "gc invalid days deletes nothing"
client gc --days 30 --dry-run
check_eq "$RC" "0" "gc dry-run exit code"
check_has "$(cat "$CASE/stdout")" "would remove trash" "gc dry-run reports trash"
check_has "$(cat "$CASE/stdout")" "would remove orphan trace" "gc dry-run reports orphan trace"
check_exists "$HOME_DIR/sessions/.trash/old-session" "gc dry-run keeps old trash"
check_exists "$HOME_DIR/trace/ghost" "gc dry-run keeps orphan trace"
client gc --days 30
check_eq "$RC" "0" "gc exit code"
if [ ! -e "$HOME_DIR/sessions/.trash/old-session" ]; then t_ok; else t_fail "gc removed old trash"; fi
check_exists "$HOME_DIR/sessions/.trash/new-session" "gc keeps recent trash"
if [ ! -e "$HOME_DIR/trace/ghost" ]; then t_ok; else t_fail "gc removed orphan trace"; fi
check_exists "$HOME_DIR/sessions/live-session" "gc keeps live session"

# ------------------------------------------------------------------ 25b2. 畸形工具调用与损坏元数据
new_case malformed_tool malformed_tool
run_resp "bad response"
check_eq "$RC" "1" "malformed function_call ends with error"
check_eq "$(req_count "$REQLOG")" "3" "malformed function_call does not loop to max_turns"
check_file_has "$(sd)/.state/meta.json" '"status": "error"' "malformed function_call status error"
check_file_not_has "$(sd)/transcript.json" '"type": "function_call"' "malformed function_call not appended"
stop_server

new_case prune_reasoning prune_reasoning
run_resp "prune reasoning"
check_eq "$RC" "0" "input_transformations exit code"
check_file_eq "$CASE/stdout" "Pruned reasoning done." "input_transformations final reply"
check_has "$(req_chunk 2 "$REQLOG")" 'enc_1' "reasoning sent before the API removes it"
check_not_has "$(req_chunk 3 "$REQLOG")" 'enc_1' "removed reasoning pruned from the next request"
SD="$(sd)"
check_file_not_has "$SD/transcript.json" 'enc_1' "removed reasoning pruned from transcript"
check_file_not_has "$SD/transcript.json" '"id": "rs_1"' "removed reasoning id pruned from transcript"
check_file_has "$SD/log/journal.jsonl" '"kind":"input_transformations"' "input_transformations journal event"
check_file_has "$SD/log/journal.jsonl" '"id":"rs_1"' "journal records removed reasoning id"
stop_server

new_case persistent_once persistent_once
run_resp "verify persistent" --model gpt-6.3-astra --effort persistent
check_eq "$RC" "0" "persistent exit code"
check_file_eq "$CASE/stdout" "Persistent done." "persistent final reply"
REQ="$(req_chunk 1 "$REQLOG")"
check_has "$REQ" '"reasoning":{"experimental":{"persistent":{"deadline":"24h"}}}' "persistent reasoning body"
check_has "$REQ" '"type":"clock"' "persistent adds clock tool"
check_not_has "$REQ" '"type":"reasoning_deadline"' "timing items absent before first response"
REQ="$(req_chunk 2 "$REQLOG")"
check_has "$REQ" '"type":"reasoning_deadline"' "reasoning_deadline replayed in next input"
check_has "$REQ" '"deadline":"24h"' "persistent mode persists across tool calls"
check_has "$REQ" '"type":"clock"' "clock tool remains in later calls"
check_file_eq "$WORK/persistent.txt" "persistent" "persistent tool call ran"
SD="$(sd)"
check_file_has "$SD/transcript.json" '"type": "reasoning_deadline"' "reasoning_deadline stored in transcript"
stop_server

new_case persistent_unsupported final_only
run_resp "task" --effort persistent
check_ne "$RC" "0" "persistent on unsupported model fails"
check_has "$(cat "$CASE/stderr")" "Persistent requires a supported model" "persistent unsupported message"
check_eq "$(req_count "$REQLOG")" "0" "persistent unsupported sends no request"
stop_server

new_case persistent_expired persistent_expired
run_resp "task" --model gpt-6.3-astra --effort persistent
check_ne "$RC" "0" "persistent deadline expiry fails"
check_has "$(cat "$CASE/stderr")" "Persistent reasoning deadline expired" "persistent expiry message"
check_eq "$(req_count "$REQLOG")" "1" "persistent deadline expiry does not retry"
SD="$(sd)"
check_file_has "$SD/.state/meta.json" '"tool_calls": 0' "persistent expiry runs no tools"
stop_server

new_case effort_persistent final_only
run_pipe "/effort persistent\n/quit\n" \
    --model gpt-6.3-astra --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "interactive persistent effort exit code"
check_has "$(cat "$CASE/stdout")" "reasoning effort set to persistent" "interactive persistent effort message"
check_file_has "$(sd)/config.json" '"reasoning_effort": "persistent"' "interactive persistent effort saved"
stop_server

new_bare_case stats_weird
mkdir -p "$HOME_DIR/sessions/weirdmeta/.state"
printf '{"provider":"openai-responses","model":"fake-model"}' > "$HOME_DIR/sessions/weirdmeta/config.json"
printf '{"t0":9999999999,"model_calls":1e308,"input_tokens":1e308,"cached_tokens":1e308,"output_tokens":-5,"cost_known":true,"cost_usd":1e308}' > "$HOME_DIR/sessions/weirdmeta/.state/meta.json"
client stats --days 1
check_eq "$RC" "0" "stats tolerates corrupted numeric fields"
check_not_has "$(cat "$CASE/stdout")" "-9223372036854775808" "stats clamps overflowing token totals"
check_not_has "$(cat "$CASE/stdout")" "nan" "stats rejects NaN costs"
client stats --days nope
check_ne "$RC" "0" "stats rejects invalid days"
client stats --days -1
check_ne "$RC" "0" "stats rejects negative days"

# ------------------------------------------------------------------ 25c. sessions show / 用户命令 / 技能 / !command
new_case sessions_show final_only
run_resp "first task"
check_eq "$RC" "0" "sessions show setup exit code"
SD="$(sd)"
SID="$(basename "$SD")"
stop_server
client sessions show "$SID"
check_eq "$RC" "0" "sessions show exit code"
OUT="$(cat "$CASE/stdout")"
check_has "$OUT" "id: $SID" "sessions show id"
check_has "$OUT" "directory: $SD" "sessions show directory"
check_has "$OUT" "turn: 1" "sessions show turn"
check_has "$OUT" "model_calls: 1" "sessions show model_calls"
check_has "$OUT" "status: done" "sessions show status"
check_has "$OUT" "cost_usd:" "sessions show cost_usd"
client sessions show no-such-session
check_ne "$RC" "0" "sessions show missing id is an error"

new_case usercmd final_only
mkdir -p "$HOME_DIR/commands" "$HOME_DIR/skills/echoer"
cat > "$HOME_DIR/commands/custom.md" <<'EOF'
---
description: my custom command
---
Custom body for $ARGUMENTS
EOF
cat > "$HOME_DIR/skills/echoer/SKILL.md" <<'EOF'
---
name: echoer
description: echo things
---
Skill body.
EOF
run_resp "/custom alpha beta"
check_eq "$RC" "0" "user command headless exit code"
REQ="$(req_chunk 1 "$REQLOG")"
check_has "$REQ" 'Custom body for alpha beta' "user command expands and fills arguments"
check_not_has "$REQ" 'Custom body for \$ARGUMENTS' "user command replaces placeholder"
run_resp "/echoer do it"
REQ="$(req_chunk 2 "$REQLOG")"
check_has "$REQ" 'Use the `echoer` skill: read' "skill slash command adds skill note"
check_has "$REQ" 'do it' "skill slash command keeps arguments"
run_resp "please use /echoer now"
REQ="$(req_chunk 3 "$REQLOG")"
check_has "$REQ" 'Use the `echoer` skill: read' "inline skill mention adds skill note"
check_has "$REQ" 'please use /echoer now' "inline skill keeps the original message"
run_resp "/init keep it short"
REQ="$(req_chunk 4 "$REQLOG")"
check_has "$REQ" 'write an AGENTS.md at its root' "builtin /init expands to its prompt"
check_has "$REQ" 'keep it short' "builtin /init keeps arguments"
stop_server

new_case repl_images final_only
printf '\211PNG\r\n\032\nfakepngdata' > "$WORK/pic.png"
printf '\377\330\377fakejpg' > "$WORK/my pic.jpg"
run_pipe "look at pic.png and \"my pic.jpg\" please\n/quit\n" \
    --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "image attach exit code"
check_has "$(cat "$CASE/stderr")" '[image]' "repl reports attached image"
SD="$(sd)"
check_file_has "$SD/transcript.json" '"type": "input_image"' "transcript has image part"
check_file_has "$SD/transcript.json" '"image_url": "shellloom-image:' "transcript freezes image ref"
BLOBS="$(ls "$SD/image-blobs" 2>/dev/null | wc -l | tr -d ' ')"
check_eq "$BLOBS" "2" "two images frozen to image-blobs"
REQ="$(req_chunk 1 "$REQLOG")"
check_has "$REQ" 'data:image/png;base64,' "png expanded on the wire"
check_has "$REQ" 'data:image/jpeg;base64,' "jpeg expanded on the wire"
check_file_has "$SD/log/journal.jsonl" '"images":2' "journal records attached image count"
check_file_has "$SD/.state/meta.json" '"images": 2' "meta counts frozen images"
stop_server

new_case bang final_only
mkdir -p "$HOME_DIR/commands"
cat > "$HOME_DIR/commands/custom.md" <<'EOF'
---
description: my custom command
---
Interactive body for $ARGUMENTS
EOF
run_pipe "/no-such-command\n!echo shared-marker\n!!echo hidden-marker\n/custom interactive-body\n/quit\n" \
    --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "bang command exit code"
OUT="$(cat "$CASE/stdout")"
ERR="$(cat "$CASE/stderr")"
check_has "$OUT" 'shared-marker' "!command prints its output"
check_has "$OUT" 'hidden-marker' "!!command prints its output"
check_has "$ERR" 'No command /no-such-command.' "unknown slash command warns"
check_has "$ERR" 'with your next message' "shared shell output explains when the model sees it"
REQ="$(req_chunk 1 "$REQLOG")"
check_has "$REQ" 'I ran this command myself:' "!command output added to transcript"
check_has "$REQ" 'shared-marker' "!command output reaches the model"
check_not_has "$REQ" 'hidden-marker' "!!command output is not shared"
check_has "$REQ" 'Interactive body for interactive-body' "interactive user command expands"
check_not_has "$REQ" '/custom interactive-body' "interactive user command text is not sent literally"
check_file_has "$(sd)/log/journal.jsonl" '"context_only":true' "journal marks !command context message"
stop_server

# ------------------------------------------------------------------ 25d. 文件快照与 /undo
if command -v git >/dev/null 2>&1; then
    new_case undo_edit edit_once
    printf 'original\n' > "$WORK/existing.txt"
    printf 'keep\n' > "$WORK/doomed.txt"
    run_pipe "edit files\n/undo\n/undo\n/quit\n" \
        --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
    check_eq "$RC" "0" "undo exit code"
    check_file_eq "$WORK/existing.txt" "original" "undo restores modified file"
    check_file_eq "$WORK/doomed.txt" "keep" "undo restores deleted file"
    if [ ! -e "$WORK/added.txt" ]; then t_ok; else t_fail "undo removes file added during turn"; fi
    check_has "$(cat "$CASE/stdout")" "Undone: 3 file(s) restored" "undo prints summary"
    check_has "$(cat "$CASE/stdout")" "Nothing to undo" "second undo reports nothing to undo"
    SD="$(sd)"
    check_file_has "$SD/transcript.json" 'the user undid the file changes' "undo adds a harness note for the model"
    check_file_has "$SD/log/journal.jsonl" '"kind":"snapshot_undo"' "undo journal event"
    check_exists "$SD/.state/snapshots.git/HEAD" "snapshot git repository exists"
    check_file_eq "$SD/.state/snapshots.json" "[]" "snapshot checkpoint index emptied after undo"
    stop_server

    new_case rewind_edit edit_once
    printf 'original\n' > "$WORK/existing.txt"
    printf 'keep\n' > "$WORK/doomed.txt"
    run_pipe "edit files\n/rewind\n/quit\n" \
        --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
    check_eq "$RC" "0" "rewind exit code"
    check_file_eq "$WORK/existing.txt" "original" "rewind restores modified file"
    check_file_eq "$WORK/doomed.txt" "keep" "rewind restores deleted file"
    if [ ! -e "$WORK/added.txt" ]; then t_ok; else t_fail "rewind removes file added during turn"; fi
    check_has "$(cat "$CASE/stdout")" "Rewound files and conversation" "rewind prints summary"
    SD="$(sd)"
    check_file_has "$SD/transcript.json" '"items": []' "rewind empties transcript back to before message"
    check_file_not_has "$SD/transcript.json" 'edit files' "rewind removes the user message from transcript"
    check_file_has "$SD/log/journal.jsonl" '"kind":"rewind"' "rewind journal event"
    check_file_eq "$SD/.state/snapshots.json" "[]" "rewind drops snapshot checkpoint"
    stop_server

    new_case undo_conflict edit_once
    printf 'original\n' > "$WORK/existing.txt"
    printf 'keep\n' > "$WORK/doomed.txt"
    run_pipe "edit files\n!!echo external > existing.txt\n/undo\n/quit\n" \
        --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
    check_eq "$RC" "0" "undo conflict exit code"
    check_has "$(cat "$CASE/stderr")" "Undo refused: 1 file(s) changed after the turn ended" "undo refuses external edits"
    check_file_eq "$WORK/existing.txt" "external" "refused undo keeps external edit"
    if [ ! -e "$WORK/doomed.txt" ] && [ -e "$WORK/added.txt" ]; then t_ok; else t_fail "refused undo leaves other files as the turn left them"; fi
    SD="$(sd)"
    check_file_has "$SD/log/journal.jsonl" '"kind":"snapshot_undo_conflict"' "undo conflict journal event"
    stop_server

    new_case undo_conflict_force edit_once
    printf 'original\n' > "$WORK/existing.txt"
    printf 'keep\n' > "$WORK/doomed.txt"
    run_pipe "edit files\n!!echo external > existing.txt\n/undo --force\n/quit\n" \
        --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
    check_eq "$RC" "0" "forced undo exit code"
    check_file_eq "$WORK/existing.txt" "original" "forced undo overwrites external edit"
    check_file_eq "$WORK/doomed.txt" "keep" "forced undo restores deleted file"
    if [ ! -e "$WORK/added.txt" ]; then t_ok; else t_fail "forced undo removes added file"; fi
    stop_server

    new_case rewind_conflict edit_once
    printf 'original\n' > "$WORK/existing.txt"
    printf 'keep\n' > "$WORK/doomed.txt"
    run_pipe "edit files\n!!echo external > existing.txt\n/rewind\n/quit\n" \
        --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
    check_eq "$RC" "0" "rewind conflict exit code"
    check_has "$(cat "$CASE/stderr")" "changed after the turn ended" "rewind refuses external edits"
    SD="$(sd)"
    check_file_has "$SD/transcript.json" 'edit files' "refused rewind keeps transcript"
    check_file_eq "$WORK/existing.txt" "external" "refused rewind keeps external edit"
    stop_server
fi

# ------------------------------------------------------------------ 25d2. Git worktree 会话
if command -v git >/dev/null 2>&1; then
    new_case worktree_headless basic
    git -C "$WORK" init -q
    git -C "$WORK" symbolic-ref HEAD refs/heads/main
    git -C "$WORK" config user.email test@example.com
    git -C "$WORK" config user.name Test
    printf 'base\n' > "$WORK/base.txt"
    git -C "$WORK" add base.txt
    git -C "$WORK" commit -q -m initial
    WORK_REAL="$(cd "$WORK" && pwd -P)"
    run_resp "Create proof.txt" --worktree=feature-wt
    check_eq "$RC" "0" "worktree headless exit code"
    check_file_eq "$CASE/stdout" "All done. Created proof.txt." "worktree headless stdout"
    check_has "$(cat "$CASE/stderr")" "Worktree:" "worktree headless reports worktree"
    if [ ! -e "$WORK/proof.txt" ]; then t_ok; else t_fail "main repo stays clean when running in worktree"; fi
    WT="$(ls -d "$HOME_DIR"/worktrees/*/feature-wt-* 2>/dev/null | head -1)"
    WT_REAL="$(cd "$WT" 2>/dev/null && pwd -P)"
    if [ -n "$WT" ] && [ -f "$WT/proof.txt" ]; then t_ok; else t_fail "worktree contains agent-created file"; fi
    check_eq "$(git -C "$WORK" branch --show-current)" "main" "main repo stays on its branch"
    if git -C "$WORK" show-ref --verify --quiet refs/heads/feature-wt; then t_ok; else t_fail "worktree branch created"; fi
    SD="$(sd)"
    check_file_has "$SD/config.json" "\"workdir\": \"$WT_REAL\"" "session workdir points to worktree"
    check_file_has "$SD/session.json" "\"branch\": \"feature-wt\"" "session metadata records branch"
    check_file_has "$SD/session.json" "\"project\": \"$WORK_REAL\"" "session metadata records project"
    SID="$(basename "$SD")"
    client sessions show "$SID"
    check_eq "$RC" "0" "sessions show worktree exit code"
    check_has "$(cat "$CASE/stdout")" "worktree: feature-wt" "sessions show displays worktree"
    check_has "$(cat "$CASE/stdout")" "project: $WORK_REAL" "sessions show displays project"
    client sessions
    check_has "$(cat "$CASE/stdout")" "$SID" "sessions lists worktree session under project"
    stop_server

    new_case worktree_cli basic
    git -C "$WORK" init -q
    git -C "$WORK" symbolic-ref HEAD refs/heads/main
    git -C "$WORK" config user.email test@example.com
    git -C "$WORK" config user.name Test
    printf 'base\n' > "$WORK/base.txt"
    git -C "$WORK" add base.txt
    git -C "$WORK" commit -q -m initial
    run_resp "Create proof.txt" --worktree=merge-wt
    check_eq "$RC" "0" "worktree cli setup exit code"
    WT="$(ls -d "$HOME_DIR"/worktrees/*/merge-wt-* 2>/dev/null | head -1)"
    SID="$(basename "$(sd)")"
    printf 'dirty\n' >> "$WT/base.txt"
    client worktree merge "$SID"
    check_ne "$RC" "0" "worktree merge refuses dirty worktree"
    check_has "$(cat "$CASE/stderr")" "Commit the worktree's changes first" "dirty worktree refusal message"
    git -C "$WT" add -A
    git -C "$WT" commit -q -m "worktree change"
    client worktree merge "$SID"
    check_eq "$RC" "0" "worktree merge exit code"
    check_has "$(cat "$CASE/stdout")" "Merged branch merge-wt" "worktree merge message"
    check_file_eq "$WORK/proof.txt" "hello" "merged file appears in main repo"
    check_file_has "$WORK/base.txt" "dirty" "merged change appears in main repo"
    if git -C "$WORK" show-ref --verify --quiet refs/heads/merge-wt; then t_ok; else t_fail "worktree branch kept after merge"; fi
    client worktree merge "$SID"
    check_eq "$RC" "0" "second worktree merge exit code"
    check_has "$(cat "$CASE/stdout")" "already merged" "second merge reports already merged"
    client worktree remove "$SID"
    check_eq "$RC" "0" "worktree remove exit code"
    check_has "$(cat "$CASE/stdout")" "Removed worktree" "worktree remove message"
    if [ ! -e "$WT" ]; then t_ok; else t_fail "worktree directory removed"; fi
    if git -C "$WORK" show-ref --verify --quiet refs/heads/merge-wt; then t_ok; else t_fail "worktree branch kept after remove"; fi
    stop_server

    new_case worktree_conflict final_only
    git -C "$WORK" init -q
    git -C "$WORK" symbolic-ref HEAD refs/heads/main
    git -C "$WORK" config user.email test@example.com
    git -C "$WORK" config user.name Test
    printf 'base\n' > "$WORK/base.txt"
    git -C "$WORK" add base.txt
    git -C "$WORK" commit -q -m initial
    run_resp "noop" --worktree=conflict-wt
    check_eq "$RC" "0" "conflict worktree setup exit code"
    WT="$(ls -d "$HOME_DIR"/worktrees/*/conflict-wt-* 2>/dev/null | head -1)"
    SID="$(basename "$(sd)")"
    printf 'main\n' > "$WORK/base.txt"
    git -C "$WORK" commit -q -am main-change
    printf 'worktree\n' > "$WT/base.txt"
    git -C "$WT" commit -q -am worktree-change
    client worktree merge "$SID"
    check_ne "$RC" "0" "conflicting worktree merge fails"
    check_has "$(cat "$CASE/stderr")" "conflicts, so it was undone" "conflict merge reports abort"
    check_file_eq "$WORK/base.txt" "main" "main folder unchanged after aborted merge"
    stop_server

    new_case worktree_repl basic
    git -C "$WORK" init -q
    git -C "$WORK" symbolic-ref HEAD refs/heads/main
    git -C "$WORK" config user.email test@example.com
    git -C "$WORK" config user.name Test
    printf 'base\n' > "$WORK/base.txt"
    git -C "$WORK" add base.txt
    git -C "$WORK" commit -q -m initial
    run_pipe "Create proof.txt\n!echo work >> base.txt\n/worktree merge\n!git add -A && git commit -q -m work\n/worktree merge\n/worktree\n/status\n/quit\n" \
        --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY --worktree=wt-repl
    check_eq "$RC" "0" "worktree repl exit code"
    OUT="$(cat "$CASE/stdout")"
    ERR="$(cat "$CASE/stderr")"
    check_has "$OUT" "Merged branch wt-repl" "repl merge reports success"
    check_has "$ERR" "Commit the worktree's changes first" "repl merge refuses dirty worktree"
    check_has "$OUT" "branch  wt-repl" "repl banner shows worktree branch"
    check_has "$OUT" "worktree: " "repl /worktree shows info"
    check_has "$OUT" "branch:   wt-repl" "repl /status shows worktree branch"
    check_file_eq "$WORK/proof.txt" "hello" "repl merge brings file into main repo"
    check_file_has "$WORK/base.txt" "work" "repl merge brings tracked edit into main repo"
    SD="$(sd)"
    check_file_has "$SD/log/journal.jsonl" '"kind":"worktree_merge"' "repl merge journal event"
    stop_server

    new_case worktree_errors final_only
    run_resp "task" --worktree
    check_ne "$RC" "0" "worktree outside git repo fails"
    check_has "$(cat "$CASE/stderr")" "Not inside a Git repository" "worktree outside git repo message"
    git -C "$WORK" init -q
    git -C "$WORK" symbolic-ref HEAD refs/heads/main
    git -C "$WORK" config user.email test@example.com
    git -C "$WORK" config user.name Test
    printf 'base\n' > "$WORK/base.txt"
    git -C "$WORK" add base.txt
    git -C "$WORK" commit -q -m initial
    run_resp "task" --worktree=main
    check_ne "$RC" "0" "worktree on existing branch fails"
    check_has "$(cat "$CASE/stderr")" "already exists" "existing branch error message"
    run_resp "task" --worktree=bad..name
    check_ne "$RC" "0" "worktree invalid branch fails"
    check_has "$(cat "$CASE/stderr")" "Invalid branch name" "invalid branch error message"
    run_resp "task" --worktree=
    check_eq "$RC" "2" "empty worktree branch option fails"
    run_resp "task" --worktree -c
    check_eq "$RC" "2" "worktree with continue fails"
    check_has "$(cat "$CASE/stderr")" "cannot be combined" "worktree combination error message"
    run_resp "auto worktree task" --worktree
    check_eq "$RC" "0" "auto worktree exit code"
    check_file_eq "$CASE/stdout" "Responses reply." "auto worktree stdout"
    AUTO_BRANCH="$(git -C "$WORK" branch --list 'shellloom-*' | tr -d ' *' | head -1)"
    check_has "$AUTO_BRANCH" "shellloom-" "auto worktree branch name"
    N_SD="$(ls "$HOME_DIR/sessions" 2>/dev/null | wc -l | tr -d ' ')"
    check_eq "$N_SD" "1" "failed worktree runs leave only one session"
    stop_server
fi

# ------------------------------------------------------------------ 25e. 连接 profiles（--profile 与 /profile）
new_case profiles final_only
cat > "$HOME_DIR/config.json" <<EOF
{"profiles":{
  "chatp":{"provider":"openai-chat","model":"fake-chat","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY"},
  "anthp":{"provider":"anthropic","model":"claude-opus-5-5","api_base":"http://127.0.0.1:$PORT","api_key_env":"ANTHROPIC_API_KEY"}
},"active_profile":"chatp"}
EOF
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy ANTHROPIC_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" -p "active profile task" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "active profile run exit code"
check_file_eq "$CASE/stdout" "Chat reply." "active profile selects chat provider"
SD="$(sd)"
check_file_has "$SD/config.json" '"provider": "openai-chat"' "active profile provider saved"
check_file_has "$SD/config.json" '"model": "fake-chat"' "active profile model saved"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy ANTHROPIC_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --profile anthp -p "explicit profile task" > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "explicit profile run exit code"
check_file_eq "$CASE/stdout" "Anthropic reply." "explicit profile selects anthropic"
SD="$(sd)"
check_file_has "$SD/config.json" '"provider": "anthropic"' "explicit profile provider saved"
check_file_has "$SD/config.json" '"model": "claude-opus-5-5"' "explicit profile model saved"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --profile missing -p "no profile task" > "$CASE/stdout" 2> "$CASE/stderr" )
PROFILE_RC=$?
check_ne "$PROFILE_RC" "0" "missing profile exits nonzero"
check_has "$(cat "$CASE/stderr")" 'Profile "missing" was not found' "missing profile reports error"
stop_server

new_case profiles_repl final_only
cat > "$HOME_DIR/config.json" <<EOF
{"profiles":{"switchp":{"provider":"openai-chat","model":"fake-chat","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY","reasoning_effort":"low"}}}
EOF
run_pipe "/profile list\n/profile switchp\n/profile save savedp\n/profile\n/quit\n" \
    --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY
check_eq "$RC" "0" "profile repl exit code"
OUT="$(cat "$CASE/stdout")"
check_has "$OUT" "switchp" "profile list shows profile"
check_has "$OUT" "profile set to switchp" "profile switch confirmation"
check_has "$OUT" "profile saved as savedp" "profile save confirmation"
SD="$(sd)"
check_file_has "$SD/config.json" '"provider": "openai-chat"' "profile switch updates session provider"
check_file_has "$SD/config.json" '"model": "fake-chat"' "profile switch updates session model"
check_file_has "$SD/config.json" '"reasoning_effort": "low"' "profile switch updates effort"
check_file_has "$HOME_DIR/config.json" '"savedp"' "profile saved in settings"
check_file_has "$HOME_DIR/config.json" '"active_profile": "savedp"' "profile save sets active profile"
check_file_has "$SD/log/journal.jsonl" '"kind":"profile_switch"' "profile switch journal event"
stop_server

# ------------------------------------------------------------------ 25f. Schema 校验 /doctor
new_bare_case doctor_schema
printf '{"theme":"neon","bash_timeout_s":"bad"}\n' > "$HOME_DIR/config.json"
client doctor
check_eq "$RC" "1" "doctor returns nonzero for invalid settings"
check_has "$(cat "$CASE/stdout")" "[FAIL] settings schema" "doctor reports schema failure"
check_has "$(cat "$CASE/stdout")" "/theme" "doctor reports theme path"
check_has "$(cat "$CASE/stdout")" "/bash_timeout_s" "doctor reports bash_timeout_s path"
printf '{"theme":"light","bash_timeout_s":120}\n' > "$HOME_DIR/config.json"
client doctor
check_eq "$RC" "0" "doctor passes valid settings"
check_has "$(cat "$CASE/stdout")" "settings schema valid" "doctor schema ok line"

# ------------------------------------------------------------------ 25g. auth check / print-api-key / print-bearer-token
new_bare_case auth_cmd
( cd "$WORK" && env -u ANTHROPIC_API_KEY SHELLLOOM_HOME="$HOME_DIR" HOME="$HOME_DIR" "$BIN" auth check --provider anthropic --json > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "1" "auth check missing key exits 1"
check_has "$(cat "$CASE/stdout")" '"status": "not_ready"' "auth check reports not_ready"
( cd "$WORK" && env -u ANTHROPIC_API_KEY SHELLLOOM_HOME="$HOME_DIR" HOME="$HOME_DIR" "$BIN" auth check --provider anthropic > "$CASE/stdout" 2> "$CASE/stderr" )
check_file_eq "$CASE/stdout" "not_ready" "auth check text status"
( cd "$WORK" && env ANTHROPIC_API_KEY=sk-ant-test SHELLLOOM_HOME="$HOME_DIR" HOME="$HOME_DIR" "$BIN" auth check --provider anthropic --json > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "auth check env key exits 0"
check_has "$(cat "$CASE/stdout")" '"status": "ready"' "auth check reports ready"
check_has "$(cat "$CASE/stdout")" '"authType": "api_key"' "auth check authType"
( cd "$WORK" && env ANTHROPIC_API_KEY=sk-ant-test SHELLLOOM_HOME="$HOME_DIR" HOME="$HOME_DIR" "$BIN" auth print-api-key --provider anthropic > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "0" "auth print-api-key exit code"
check_file_eq "$CASE/stdout" "sk-ant-test" "auth print-api-key output"
( cd "$WORK" && env -u ANTHROPIC_API_KEY SHELLLOOM_HOME="$HOME_DIR" HOME="$HOME_DIR" "$BIN" auth print-api-key --provider anthropic > "$CASE/stdout" 2> "$CASE/stderr" )
check_ne "$?" "0" "auth print-api-key missing fails"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" HOME="$HOME_DIR" "$BIN" auth check --provider nope --json > "$CASE/stdout" 2> "$CASE/stderr" )
check_eq "$?" "2" "auth check unknown provider exits 2"
check_has "$(cat "$CASE/stdout")" '"status": "invalid"' "auth check unknown provider invalid"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" HOME="$HOME_DIR" "$BIN" auth print-bearer-token --provider chatgpt > "$CASE/stdout" 2> "$CASE/stderr" )
check_ne "$?" "0" "auth print-bearer-token missing chatgpt fails"

# ------------------------------------------------------------------ 25h. models --json / 搜索
new_bare_case models_json
client models --json
check_eq "$RC" "0" "models --json exit code"
check_has "$(cat "$CASE/stdout")" '"priced_models"' "models --json has priced_models"
check_has "$(cat "$CASE/stdout")" '"context_windows"' "models --json has context_windows"
check_has "$(cat "$CASE/stdout")" '"gpt-6.1-sol"' "models --json contains gpt-6.1-sol"
check_has "$(cat "$CASE/stdout")" '"input_per_million"' "models --json pricing fields"
client models --json opus
check_eq "$RC" "0" "models --json search exit code"
check_has "$(cat "$CASE/stdout")" '"claude-opus-5-5"' "models --json search matches opus"
check_not_has "$(cat "$CASE/stdout")" '"id": "gpt-6.1-sol"' "models --json search filters out others"
client models opus
check_eq "$RC" "0" "models search text exit code"
check_has "$(cat "$CASE/stdout")" "claude-opus-5-5" "models text search lists opus"
check_not_has "$(cat "$CASE/stdout")" "  gpt-6.1-sol" "models text search filters"

# ------------------------------------------------------------------ 25i. eval 套件
new_case eval_suite final_only
cat > "$CASE/suite.json" <<EOF
{"name":"smoke","cases":[{"name":"hello","task":"hi","expected":"Responses reply."},{"name":"contains","task":"hi","expect_contains":["Responses"]}],"variants":[{"name":"v1","model":"fake-model","provider":"openai-responses","api_base":"http://127.0.0.1:$PORT/v1","api_key_env":"OPENAI_API_KEY"}]}
EOF
client eval --suite "$CASE/suite.json" --out "$CASE/report.json"
check_eq "$RC" "0" "eval exit code"
check_has "$(cat "$CASE/stdout")" "v1/hello: 1.00 (1/1)" "eval prints case score"
check_has "$(cat "$CASE/stdout")" "average score: 1.000" "eval summary average"
check_file_has "$CASE/report.json" '"average_score": 1' "eval report json"
check_file_has "$CASE/report.json" '"passed_runs": 2' "eval report passed runs"
stop_server

# ------------------------------------------------------------------ 25j. RPC JSONL 模式
new_case rpc_basic final_only
RPC_IN="$CASE/rpc.in"
mkfifo "$RPC_IN"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_NO_CATALOG_SYNC=1 OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY \
    rpc < "$RPC_IN" > "$CASE/stdout" 2> "$CASE/stderr" ) &
RPC_PID=$!
exec 3> "$RPC_IN"
printf 'not json\n' >&3
printf '{"id":1,"command":"get_state"}\n' >&3
i=0
while [ "$i" -lt 100 ]; do grep -qF '"id":1' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
RPC_OUT="$(cat "$CASE/stdout")"
check_has "$RPC_OUT" '"type":"rpc_response","id":null' "rpc parse error response"
check_has "$RPC_OUT" 'parse error' "rpc parse error message"
check_has "$RPC_OUT" '"command":"get_state","success":true' "rpc get_state response"
check_has "$RPC_OUT" '"model":"fake-model"' "rpc state has model"
printf '{"id":2,"command":"prompt","text":"hi"}\n' >&3
i=0
while [ "$i" -lt 150 ]; do grep -qF '"type":"agent_end"' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
RPC_OUT="$(cat "$CASE/stdout")"
check_has "$RPC_OUT" '"type":"user","text":"hi"' "rpc emits user event"
check_has "$RPC_OUT" '"type":"agent_start"' "rpc emits agent_start"
check_has "$RPC_OUT" '"type":"result","status":"replied","summary":"Responses reply."' "rpc emits result event"
check_has "$RPC_OUT" '"type":"agent_end","status":"replied"' "rpc emits agent_end"
printf '{"id":3,"command":"get_last_assistant_text"}\n' >&3
i=0
while [ "$i" -lt 100 ]; do grep -qF '"id":3' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
check_has "$(cat "$CASE/stdout")" '"text":"Responses reply."' "rpc last assistant text"
printf '{"id":4,"command":"set_thinking_level","level":"low"}\n' >&3
i=0
while [ "$i" -lt 100 ]; do grep -qF '"id":4' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
check_has "$(cat "$CASE/stdout")" '"thinking_level":"low"' "rpc set_thinking_level"
printf '{"id":5,"command":"bash","command_text":"echo rpc-bash"}\n' >&3
i=0
while [ "$i" -lt 100 ]; do grep -qF '"id":5' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
check_has "$(cat "$CASE/stdout")" '"output":"rpc-bash' "rpc bash command output"
printf '{"id":6,"command":"export_html"}\n' >&3
i=0
while [ "$i" -lt 100 ]; do grep -qF '"id":6' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
check_has "$(cat "$CASE/stdout")" '"html":"<!DOCTYPE html>' "rpc export_html"
printf '{"id":7,"command":"switch_session","sessionId":"missing"}\n' >&3
i=0
while [ "$i" -lt 100 ]; do grep -qF '"id":7' "$CASE/stdout" 2>/dev/null && break; sleep 0.05; i=$((i + 1)); done
check_has "$(cat "$CASE/stdout")" '"command":"switch_session","success":false' "rpc switch missing session fails"
exec 3>&-
wait "$RPC_PID"
check_eq "$?" "0" "rpc exit code"
check_file_eq "$CASE/stderr" "" "rpc keeps stderr clean"
stop_server

new_case rpc_queue slow_output
RPC_IN="$CASE/rpc.in"
mkfifo "$RPC_IN"
( cd "$WORK" && env SHELLLOOM_HOME="$HOME_DIR" SHELLLOOM_NO_CATALOG_SYNC=1 OPENAI_API_KEY=dummy SHELLLOOM_RETRY_BASE_MS=2 \
    "$BIN" --model fake-model --api-base "http://127.0.0.1:$PORT/v1" --api-key-env OPENAI_API_KEY \
    rpc < "$RPC_IN" > "$CASE/stdout" 2> "$CASE/stderr" ) &
RPC_PID=$!
exec 3> "$RPC_IN"
printf '{"id":1,"command":"prompt","text":"start task"}\n' >&3
sleep 0.3
printf '{"id":2,"command":"get_state"}\n' >&3
printf '{"id":3,"command":"steer","text":"steer please"}\n' >&3
printf '{"id":4,"command":"follow_up","text":"after done"}\n' >&3
i=0
while [ "$i" -lt 200 ]; do
    n=$(grep -c '"type":"agent_end"' "$CASE/stdout" 2>/dev/null || true)
    [ "${n:-0}" -ge 2 ] && break
    sleep 0.05; i=$((i + 1))
done
RPC_OUT="$(cat "$CASE/stdout")"
check_has "$RPC_OUT" '"running":true' "rpc get_state reports running"
check_has "$RPC_OUT" '"type":"queue_update"' "rpc emits queue_update"
check_has "$RPC_OUT" '"followUp":["after done"]' "rpc queue_update lists follow-up"
check_has "$RPC_OUT" '"type":"tool_output"' "rpc streams bash tool_output"
check_has "$RPC_OUT" '"summary":"Output done."' "rpc steer turn result"
check_file_has "$REQLOG" 'steer please' "rpc steer delivered to next model step"
check_file_has "$REQLOG" 'after done' "rpc follow-up delivered as next turn"
exec 3>&-
wait "$RPC_PID"
check_eq "$?" "0" "rpc queue exit code"
stop_server

# ------------------------------------------------------------------ 25k. 远程执行环境（framed protocol + --remote-env）
new_case remote_env basic
run_resp "Create proof.txt" --remote-env "$BIN env serve"
check_eq "$RC" "0" "remote env run exit code"
check_file_eq "$CASE/stdout" "All done. Created proof.txt." "remote env stdout"
check_file_eq "$WORK/proof.txt" "hello" "remote env bash created proof.txt"
SD="$(sd)"
check_file_has "$SD/config.json" '"remote_env":' "remote env stored in session config"
check_file_has "$SD/log/outputs/t001_c1.txt" 'hello' "remote env full output saved"
check_file_has "$SD/transcript.json" '[exit 0, ' "remote env result includes exit status"
stop_server

new_case remote_env_fail basic
run_resp "Create proof.txt" --remote-env "false"
check_eq "$RC" "0" "failed remote env still lets model see tool error"
SD="$(sd)"
check_file_has "$SD/transcript.json" 'remote environment unavailable' "failed remote env error returned to model"
check_file_not_has "$SD/transcript.json" '"output": "hello' "failed remote env did not run command"
stop_server

# ------------------------------------------------------------------ 26. 可选：真实 PTY 行编辑测试
if command -v python3 >/dev/null 2>&1 && [ -f "$ROOT/tests/e2e/test_pty.py" ]; then
    CASE_NAME="pty"
    if python3 "$ROOT/tests/e2e/test_pty.py" "$BIN" "$SRV" "$TMPBASE/pty" > "$TMPBASE/pty.out" 2>&1; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        echo "FAIL [pty] see output:" >&2
        cat "$TMPBASE/pty.out" >&2
    fi
fi

if command -v python3 >/dev/null 2>&1 && [ -f "$ROOT/tests/e2e/test_mcp_oauth.py" ]; then
    CASE_NAME="mcp_oauth"
    if python3 "$ROOT/tests/e2e/test_mcp_oauth.py" "$BIN" "$SRV" "$TMPBASE/mcp-oauth" > "$TMPBASE/mcp-oauth.out" 2>&1; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        echo "FAIL [mcp_oauth] see output:" >&2
        cat "$TMPBASE/mcp-oauth.out" >&2
    fi
fi

echo
echo "passed: $PASS, failed: $FAIL"
if [ "$FAIL" -ne 0 ]; then exit 1; fi
exit 0
