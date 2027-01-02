#!/usr/bin/env bash
# 测试用最小 stdio MCP 服务器：回答 initialize / tools / resources / prompts。
while IFS= read -r line; do
    id="$(printf '%s\n' "$line" | sed -n 's/.*"id":\([0-9][0-9]*\).*/\1/p')"
    case "$line" in
        *'"method":"initialize"'*)
            printf '{"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{},"resources":{},"prompts":{}},"serverInfo":{"name":"stub","version":"1.0"}}}\n' "$id"
            ;;
        *'"method":"notifications/initialized"'*)
            ;;
        *'"method":"tools/list"'*)
            printf '{"jsonrpc":"2.0","id":%s,"result":{"tools":[{"name":"echo","description":"Echo text back (%s)","inputSchema":{"type":"object","properties":{"text":{"type":"string"}},"required":["text"]}},{"name":"fail","description":"Return failure","inputSchema":{"type":"object"}}]}}\n' "$id" "${MCP_GREETING:-none}"
            ;;
        *'"method":"resources/list"'*)
            printf '{"jsonrpc":"2.0","id":%s,"result":{"resources":[{"uri":"file:///notes/todo.md","name":"todo","description":"A todo list","mimeType":"text/markdown"}]}}\n' "$id"
            ;;
        *'"method":"resources/templates/list"'*)
            printf '{"jsonrpc":"2.0","id":%s,"result":{"resourceTemplates":[{"uriTemplate":"file:///notes/{name}","name":"note","description":"A note by name","mimeType":"text/markdown"}]}}\n' "$id"
            ;;
        *'"method":"resources/read"'*)
            printf '{"jsonrpc":"2.0","id":%s,"result":{"contents":[{"uri":"file:///notes/todo.md","mimeType":"text/markdown","text":"# Todo\\n- ship it"}]}}\n' "$id"
            ;;
        *'"method":"prompts/list"'*)
            printf '{"jsonrpc":"2.0","id":%s,"result":{"prompts":[{"name":"review","description":"Review changes","arguments":[{"name":"path","required":true}]}]}}\n' "$id"
            ;;
        *'"method":"prompts/get"'*)
            printf '{"jsonrpc":"2.0","id":%s,"result":{"description":"Review changes","messages":[{"role":"user","content":{"type":"text","text":"Please review the changes."}}]}}\n' "$id"
            ;;
        *'"method":"tools/call"'*)
            if [[ "$line" == *'"name":"fail"'* ]]; then
                printf '{"jsonrpc":"2.0","id":%s,"result":{"content":[{"type":"text","text":"failed"}],"isError":true}}\n' "$id"
            elif [[ "$line" == *'"name":"echo"'* ]]; then
                printf '{"jsonrpc":"2.0","id":%s,"result":{"content":[{"type":"text","text":"echo:hello"}]}}\n' "$id"
            else
                printf '{"jsonrpc":"2.0","id":%s,"result":{"content":[{"type":"text","text":"unknown tool"}],"isError":true}}\n' "$id"
            fi
            ;;
        *)
            if [ -n "$id" ]; then
                printf '{"jsonrpc":"2.0","id":%s,"error":{"code":-32601,"message":"unknown method"}}\n' "$id"
            fi
            ;;
    esac
done
