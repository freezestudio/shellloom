/* 测试用假模型服务：在本机监听端口，按场景回放 Responses / Chat / Anthropic 的 SSE 或 JSON。 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static const char *g_scenario = "basic";
static const char *g_log = NULL;
static int g_count = 0;
static int g_stream = 1;
static char g_oauth_nonce[256];
static char g_oauth_state[256];
static char g_oauth_redirect[1024];
static char g_oauth_client[128];
static char g_host[256] = "127.0.0.1";

static void url_decode_into(const char *s, char *out, size_t n) {
    size_t o = 0;
    for (size_t i = 0; s && s[i] && o + 1 < n; i++) {
        char c = s[i];
        if (c == '+') out[o++] = ' ';
        else if (c == '%' && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            char h[3] = {s[i + 1], s[i + 2], 0};
            out[o++] = (char)strtol(h, NULL, 16);
            i += 2;
        } else out[o++] = c;
    }
    out[o] = '\0';
}

static void query_get(const char *path, const char *name, char *out, size_t n) {
    out[0] = '\0';
    const char *q = strchr(path, '?');
    if (!q) return;
    size_t nl = strlen(name);
    const char *p = q + 1;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        if (len > nl && strncmp(p, name, nl) == 0 && p[nl] == '=') {
            char raw[1024];
            size_t rl = len - nl - 1;
            if (rl >= sizeof(raw)) rl = sizeof(raw) - 1;
            memcpy(raw, p + nl + 1, rl);
            raw[rl] = '\0';
            url_decode_into(raw, out, n);
            return;
        }
        if (!amp) break;
        p = amp + 1;
    }
}

static void b64url_enc(const char *data, char *out, size_t out_sz) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t len = strlen(data), o = 0;
    for (size_t i = 0; i < len; i += 3) {
        unsigned int v = (unsigned char)data[i] << 16;
        int rem = (int)(len - i);
        if (i + 1 < len) v |= (unsigned char)data[i + 1] << 8;
        if (i + 2 < len) v |= (unsigned char)data[i + 2];
        if (o + 1 < out_sz) out[o++] = tbl[(v >> 18) & 63];
        if (o + 1 < out_sz) out[o++] = tbl[(v >> 12) & 63];
        if (rem > 1 && o + 1 < out_sz) out[o++] = tbl[(v >> 6) & 63];
        if (rem > 2 && o + 1 < out_sz) out[o++] = tbl[v & 63];
    }
    out[o < out_sz ? o : out_sz - 1] = '\0';
}

static void send_all(int fd, const char *s);

static void send_redirect(int fd, const char *location) {
    char hdr[2048];
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.1 302 Found\r\nLocation: %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", location);
    send_all(fd, hdr);
}

static void log_request(const char *buf, size_t len) {
    if (!g_log) return;
    FILE *f = fopen(g_log, "ab");
    if (!f) return;
    fprintf(f, "\n=====REQUEST %d=====\n", g_count);
    fwrite(buf, 1, len, f);
    fputc('\n', f);
    fclose(f);
}

static void send_all(int fd, const char *s) {
    size_t len = strlen(s), off = 0;
    while (off < len) {
        ssize_t n = send(fd, s + off, len - off, 0);
        if (n <= 0) break;
        off += (size_t)n;
    }
}

static void send_json(int fd, int status, const char *extra_headers, const char *body) {
    char hdr[1024];
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n%s\r\n",
             status, status == 200 ? "OK" : "Error", strlen(body), extra_headers ? extra_headers : "");
    send_all(fd, hdr);
    send_all(fd, body);
}

static void sse_start(int fd) {
    send_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n");
}

static void sse_data(int fd, const char *event, const char *data) {
    if (event) {
        send_all(fd, "event: ");
        send_all(fd, event);
        send_all(fd, "\n");
    }
    send_all(fd, "data: ");
    send_all(fd, data);
    send_all(fd, "\n\n");
}


static void responses_final(int fd, const char *text) {
    char ev[4096];
    if (!g_stream) {
        snprintf(ev, sizeof(ev),
                 "{\"id\":\"resp_final\",\"model\":\"fake-model\",\"status\":\"completed\",\"output\":[{\"type\":\"message\","
                 "\"role\":\"assistant\",\"id\":\"msg_final\",\"content\":[{\"type\":\"output_text\",\"text\":\"%s\"}]}],"
                 "\"usage\":{\"input_tokens\":150,\"input_tokens_details\":{\"cached_tokens\":30},\"output_tokens\":20}}", text);
        send_json(fd, 200, NULL, ev);
        return;
    }
    sse_start(fd);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"message\",\"role\":\"assistant\","
             "\"id\":\"msg_final\",\"content\":[{\"type\":\"output_text\",\"text\":\"%s\"}]}}", text);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_final\",\"model\":\"fake-model\",\"status\":\"completed\","
             "\"output\":[{\"type\":\"message\",\"role\":\"assistant\",\"id\":\"msg_final\",\"content\":[{\"type\":\"output_text\","
             "\"text\":\"%s\"}]}],\"usage\":{\"input_tokens\":150,\"input_tokens_details\":{\"cached_tokens\":30},"
             "\"output_tokens\":20}}}", text);
    sse_data(fd, NULL, ev);
}

static void responses_persistent_turn(int fd) {
    const char *deadline = "{\"type\":\"reasoning_deadline\",\"id\":\"rd_1\",\"deadline\":\"2026-12-08T14:00:00Z\",\"reason\":\"activated\"}";
    const char *msg = "{\"type\":\"message\",\"role\":\"assistant\",\"id\":\"msg_p1\","
                      "\"content\":[{\"type\":\"output_text\",\"text\":\"Checking\"}]}";
    const char *call = "{\"type\":\"function_call\",\"id\":\"fc_p1\",\"call_id\":\"call_p1\",\"name\":\"bash\","
                       "\"arguments\":\"{\\\"command\\\":\\\"echo persistent > persistent.txt\\\"}\"}";
    if (!g_stream) {
        char body[4096];
        snprintf(body, sizeof(body),
                 "{\"id\":\"resp_p1\",\"model\":\"gpt-6.3-astra\",\"status\":\"completed\",\"output\":[%s,%s,%s],"
                 "\"usage\":{\"input_tokens\":50,\"output_tokens\":10}}", deadline, msg, call);
        send_json(fd, 200, NULL, body);
        return;
    }
    sse_start(fd);
    char ev[4096];
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":%s}", deadline);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":%s}", msg);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":2,\"item\":%s}", call);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_p1\",\"model\":\"gpt-6.3-astra\","
             "\"status\":\"completed\",\"output\":[%s,%s,%s],\"usage\":{\"input_tokens\":50,\"output_tokens\":10}}}",
             deadline, msg, call);
    sse_data(fd, NULL, ev);
}

static void responses_persistent_incomplete(int fd) {
    const char *deadline = "{\"type\":\"reasoning_deadline\",\"id\":\"rd_x\",\"deadline\":\"2026-12-08T14:00:00Z\",\"reason\":\"activated\"}";
    const char *msg = "{\"type\":\"message\",\"role\":\"assistant\",\"id\":\"msg_x\","
                      "\"content\":[{\"type\":\"output_text\",\"text\":\"partial\"}]}";
    if (!g_stream) {
        char body[4096];
        snprintf(body, sizeof(body),
                 "{\"id\":\"resp_x\",\"model\":\"gpt-6.3-astra\",\"status\":\"incomplete\","
                 "\"incomplete_details\":{\"reason\":\"reasoning_deadline_exceeded\"},"
                 "\"output\":[%s,%s],\"usage\":{\"input_tokens\":50,\"output_tokens\":5}}", deadline, msg);
        send_json(fd, 200, NULL, body);
        return;
    }
    sse_start(fd);
    char ev[4096];
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":%s}", deadline);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":%s}", msg);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.incomplete\",\"response\":{\"id\":\"resp_x\",\"model\":\"gpt-6.3-astra\","
             "\"status\":\"incomplete\",\"incomplete_details\":{\"reason\":\"reasoning_deadline_exceeded\"},"
             "\"output\":[%s,%s],\"usage\":{\"input_tokens\":50,\"output_tokens\":5}}}", deadline, msg);
    sse_data(fd, NULL, ev);
}

static void responses_malformed_tool(int fd) {
    if (!g_stream) {
        send_json(fd, 200, NULL,
                  "{\"id\":\"resp_bad\",\"model\":\"fake-model\",\"status\":\"completed\","
                  "\"output\":[{\"type\":\"function_call\"}],\"usage\":{\"input_tokens\":10,\"output_tokens\":1}}");
        return;
    }
    sse_start(fd);
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"function_call\"}}");
    sse_data(fd, "response.completed",
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_bad\",\"model\":\"fake-model\","
             "\"status\":\"completed\",\"output\":[{\"type\":\"function_call\"}],"
             "\"usage\":{\"input_tokens\":10,\"output_tokens\":1}}}");
}

static void responses_tool_once(int fd) {
    char ev[4096];
    if (!g_stream) {
        snprintf(ev, sizeof(ev),
                 "{\"id\":\"resp_1\",\"model\":\"fake-model\",\"status\":\"completed\",\"output\":["
                 "{\"type\":\"message\",\"role\":\"assistant\",\"id\":\"msg_1\",\"content\":[{\"type\":\"output_text\",\"text\":\"I will create the file.\"}]},"
                 "{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":\"call_1\",\"name\":\"bash\",\"arguments\":\"%s\"}],"
                 "\"usage\":{\"input_tokens\":100,\"input_tokens_details\":{\"cached_tokens\":20},\"output_tokens\":15}}",
                 "{\\\"command\\\":\\\"echo hello > proof.txt && cat proof.txt\\\",\\\"timeout_s\\\":10}");
        send_json(fd, 200, NULL, ev);
        return;
    }
    sse_start(fd);
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"message\",\"role\":\"assistant\","
             "\"id\":\"msg_1\",\"content\":[{\"type\":\"output_text\",\"text\":\"I will create the file.\"}]}}");
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":{\"type\":\"function_call\",\"id\":\"fc_1\","
             "\"call_id\":\"call_1\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo hello > proof.txt && cat proof.txt\\\","
             "\\\"timeout_s\\\":10}\"}}");
    sse_data(fd, "response.completed",
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_1\",\"model\":\"fake-model\",\"status\":\"completed\","
             "\"output\":[{\"type\":\"message\",\"role\":\"assistant\",\"id\":\"msg_1\",\"content\":[{\"type\":\"output_text\","
             "\"text\":\"I will create the file.\"}]},{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":\"call_1\","
             "\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo hello > proof.txt && cat proof.txt\\\",\\\"timeout_s\\\":10}\"}],"
             "\"usage\":{\"input_tokens\":100,\"input_tokens_details\":{\"cached_tokens\":20},\"output_tokens\":15}}}");
    (void)ev;
}

static void responses_prune_first(int fd) {
    const char *reason = "{\"type\":\"reasoning\",\"id\":\"rs_1\",\"summary\":[{\"type\":\"summary_text\","
                         "\"text\":\"thinking\"}],\"encrypted_content\":\"enc_1\"}";
    const char *call = "{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":\"call_1\",\"name\":\"bash\","
                       "\"arguments\":\"{\\\"command\\\":\\\"true\\\"}\"}";
    if (!g_stream) {
        char body[2048];
        snprintf(body, sizeof(body),
                 "{\"id\":\"resp_p1\",\"model\":\"fake-model\",\"status\":\"completed\",\"output\":[%s,%s],"
                 "\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}", reason, call);
        send_json(fd, 200, NULL, body);
        return;
    }
    sse_start(fd);
    char ev[2048];
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":%s}", reason);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":%s}", call);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_p1\",\"model\":\"fake-model\","
             "\"status\":\"completed\",\"output\":[%s,%s],\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}}",
             reason, call);
    sse_data(fd, NULL, ev);
}

static void responses_prune_second(int fd) {
    const char *call = "{\"type\":\"function_call\",\"id\":\"fc_2\",\"call_id\":\"call_2\",\"name\":\"bash\","
                       "\"arguments\":\"{\\\"command\\\":\\\"true\\\"}\"}";
    const char *xf = "[{\"type\":\"reasoning\",\"id\":\"rs_1\",\"action\":\"removed\",\"reason\":\"prefix_mismatch\"}]";
    if (!g_stream) {
        char body[2048];
        snprintf(body, sizeof(body),
                 "{\"id\":\"resp_p2\",\"model\":\"fake-model\",\"status\":\"completed\",\"output\":[%s],"
                 "\"input_transformations\":%s,\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}", call, xf);
        send_json(fd, 200, NULL, body);
        return;
    }
    sse_start(fd);
    char ev[2048];
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":%s}", call);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_p2\",\"model\":\"fake-model\","
             "\"status\":\"completed\",\"output\":[%s],\"input_transformations\":%s,"
             "\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}}", call, xf);
    sse_data(fd, NULL, ev);
}

static void responses_multi_tool(int fd) {
    sse_start(fd);
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"function_call\",\"id\":\"fc_a\","
             "\"call_id\":\"call_a\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo one > one.txt\\\"}\"}}");
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":{\"type\":\"function_call\",\"id\":\"fc_b\","
             "\"call_id\":\"call_b\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo two > two.txt\\\"}\"}}");
    sse_data(fd, "response.completed",
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_m\",\"model\":\"fake-model\",\"status\":\"completed\","
             "\"output\":[{\"type\":\"function_call\",\"id\":\"fc_a\",\"call_id\":\"call_a\",\"name\":\"bash\","
             "\"arguments\":\"{\\\"command\\\":\\\"echo one > one.txt\\\"}\"},{\"type\":\"function_call\",\"id\":\"fc_b\","
             "\"call_id\":\"call_b\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo two > two.txt\\\"}\"}],"
             "\"usage\":{\"input_tokens\":80,\"output_tokens\":12}}}");
}

static void responses_empty_once(int fd) {
    if (!g_stream) {
        send_json(fd, 200, NULL, "{\"id\":\"resp_e\",\"model\":\"fake-model\",\"status\":\"completed\",\"output\":[],"
                                 "\"usage\":{\"input_tokens\":50,\"output_tokens\":0}}");
        return;
    }
    sse_start(fd);
    sse_data(fd, "response.completed",
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_e\",\"model\":\"fake-model\",\"status\":\"completed\","
             "\"output\":[],\"usage\":{\"input_tokens\":50,\"output_tokens\":0}}}");
}

static void responses_refusal(int fd) {
    sse_start(fd);
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"message\",\"role\":\"assistant\","
             "\"id\":\"msg_r\",\"content\":[{\"type\":\"refusal\",\"refusal\":\"I cannot help with that.\"}]}}");
    sse_data(fd, "response.completed",
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_r\",\"model\":\"fake-model\",\"status\":\"completed\","
             "\"refusal\":{\"type\":\"refusal\",\"category\":\"cyber\"},\"output\":[{\"type\":\"message\",\"role\":\"assistant\","
             "\"id\":\"msg_r\",\"content\":[{\"type\":\"refusal\",\"refusal\":\"I cannot help with that.\"}]}],"
             "\"usage\":{\"input_tokens\":60,\"output_tokens\":7}}}");
}

static void responses_context_full(int fd) {
    send_json(fd, 400, NULL, "{\"error\":{\"type\":\"invalid_request_error\",\"code\":\"context_length_exceeded\","
                             "\"message\":\"prompt is too long: 999999 tokens\"}}");
}

static void responses_auth_fail(int fd) {
    send_json(fd, 401, NULL, "{\"error\":{\"type\":\"authentication_error\",\"message\":\"Incorrect API key provided\"}}");
}

static void responses_stream_fail_once(int fd) {
    sse_start(fd);
    sse_data(fd, "error", "{\"type\":\"error\",\"code\":\"server_error\",\"message\":\"stream blew up\",\"param\":null}");
}

static void chat_final(int fd, const char *text) {
    if (!g_stream) {
        char body[1024];
        snprintf(body, sizeof(body),
                 "{\"id\":\"chatcmpl-final\",\"model\":\"fake-chat\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
                 "\"content\":\"%s\"},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":70,\"completion_tokens\":9,"
                 "\"prompt_tokens_details\":{\"cached_tokens\":5}}}", text);
        send_json(fd, 200, NULL, body);
        return;
    }
    sse_start(fd);
    char ev[1024];
    snprintf(ev, sizeof(ev),
             "{\"id\":\"chatcmpl-final\",\"model\":\"fake-chat\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"%s\"},"
             "\"finish_reason\":null}]}", text);
    sse_data(fd, NULL, ev);
    sse_data(fd, NULL, "{\"id\":\"chatcmpl-final\",\"model\":\"fake-chat\",\"choices\":[{\"index\":0,\"delta\":{},"
                       "\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":70,\"completion_tokens\":9,"
                       "\"prompt_tokens_details\":{\"cached_tokens\":5}}}");
    sse_data(fd, NULL, "[DONE]");
}

static void chat_tool_once(int fd) {
    if (!g_stream) {
        send_json(fd, 200, NULL,
                  "{\"id\":\"chatcmpl-1\",\"model\":\"fake-chat\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
                  "\"content\":null,\"reasoning_content\":\"Let me think.\",\"tool_calls\":[{\"id\":\"call_1\",\"type\":\"function\","
                  "\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo chat-ok > chat.txt\\\"}\"}}]},"
                  "\"finish_reason\":\"tool_calls\"}],\"usage\":{\"prompt_tokens\":50,\"completion_tokens\":5,"
                  "\"prompt_tokens_details\":{\"cached_tokens\":10}}}");
        return;
    }
    sse_start(fd);
    sse_data(fd, NULL,
             "{\"id\":\"chatcmpl-1\",\"model\":\"fake-chat\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
             "\"reasoning_content\":\"Let me think.\",\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\","
             "\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo chat-ok > chat.txt\\\"}\"}}]},"
             "\"finish_reason\":null}]}");
    sse_data(fd, NULL,
             "{\"id\":\"chatcmpl-1\",\"model\":\"fake-chat\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_calls\"}],"
             "\"usage\":{\"prompt_tokens\":50,\"completion_tokens\":5,\"prompt_tokens_details\":{\"cached_tokens\":10}}}");
    sse_data(fd, NULL, "[DONE]");
}

static void anth_final(int fd, const char *text) {
    if (!g_stream) {
        char body[1024];
        snprintf(body, sizeof(body),
                 "{\"id\":\"msg_final\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"fake-claude\",\"content\":[{\"type\":\"text\","
                 "\"text\":\"%s\"}],\"stop_reason\":\"end_turn\",\"usage\":{\"input_tokens\":45,\"cache_read_input_tokens\":8,"
                 "\"output_tokens\":11}}", text);
        send_json(fd, 200, NULL, body);
        return;
    }
    sse_start(fd);
    sse_data(fd, "message_start",
             "{\"type\":\"message_start\",\"message\":{\"id\":\"msg_final\",\"type\":\"message\",\"role\":\"assistant\","
             "\"model\":\"fake-claude\",\"content\":[],\"usage\":{\"input_tokens\":45,\"cache_read_input_tokens\":8,"
             "\"cache_creation_input_tokens\":0,\"output_tokens\":1}}}");
    sse_data(fd, "content_block_start", "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}");
    char ev[1024];
    snprintf(ev, sizeof(ev),
             "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"%s\"}}", text);
    sse_data(fd, "content_block_delta", ev);
    sse_data(fd, "content_block_stop", "{\"type\":\"content_block_stop\",\"index\":0}");
    sse_data(fd, "message_delta", "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":11}}");
    sse_data(fd, "message_stop", "{\"type\":\"message_stop\"}");
}

static void anth_tool_once(int fd) {
    if (!g_stream) {
        send_json(fd, 200, NULL,
                  "{\"id\":\"msg_tool\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"fake-claude\",\"content\":["
                  "{\"type\":\"thinking\",\"thinking\":\"I should run a command.\",\"signature\":\"sig_abc\"},"
                  "{\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"bash\",\"input\":{\"command\":\"echo anth-ok > anth.txt\"}}],"
                  "\"stop_reason\":\"tool_use\",\"usage\":{\"input_tokens\":40,\"cache_read_input_tokens\":10,"
                  "\"cache_creation_input_tokens\":0,\"output_tokens\":12}}");
        return;
    }
    sse_start(fd);
    sse_data(fd, "message_start",
             "{\"type\":\"message_start\",\"message\":{\"id\":\"msg_tool\",\"type\":\"message\",\"role\":\"assistant\","
             "\"model\":\"fake-claude\",\"content\":[],\"usage\":{\"input_tokens\":40,\"cache_read_input_tokens\":10,"
             "\"cache_creation_input_tokens\":0,\"output_tokens\":1}}}");
    sse_data(fd, "content_block_start", "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}");
    sse_data(fd, "content_block_delta", "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"I should run a command.\"}}");
    sse_data(fd, "content_block_delta", "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"signature_delta\",\"signature\":\"sig_abc\"}}");
    sse_data(fd, "content_block_stop", "{\"type\":\"content_block_stop\",\"index\":0}");
    sse_data(fd, "content_block_start",
             "{\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_1\","
             "\"name\":\"bash\",\"input\":{}}}");
    sse_data(fd, "content_block_delta",
             "{\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":"
             "\"{\\\"command\\\":\\\"echo anth-ok > anth.txt\\\"}\"}}");
    sse_data(fd, "content_block_stop", "{\"type\":\"content_block_stop\",\"index\":1}");
    sse_data(fd, "message_delta", "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":12}}");
    sse_data(fd, "message_stop", "{\"type\":\"message_stop\"}");
}

static int is_anth(const char *path) {
    return strstr(path, "/v1/messages") != NULL || strstr(path, "/publishers/anthropic/models/") != NULL;
}
static int is_chat(const char *path) { return strstr(path, "/chat/completions") != NULL; }

static void responses_single_call(int fd, const char *name, const char *args_escaped) {
    char ev[4096];
    sse_start(fd);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"function_call\",\"id\":\"fc_x\","
             "\"call_id\":\"call_x\",\"name\":\"%s\",\"arguments\":\"%s\"}}", name, args_escaped);
    sse_data(fd, NULL, ev);
    snprintf(ev, sizeof(ev),
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_x\",\"model\":\"fake-model\",\"status\":\"completed\","
             "\"output\":[{\"type\":\"function_call\",\"id\":\"fc_x\",\"call_id\":\"call_x\",\"name\":\"%s\",\"arguments\":\"%s\"}],"
             "\"usage\":{\"input_tokens\":90,\"output_tokens\":11}}}", name, args_escaped);
    sse_data(fd, NULL, ev);
}

static void responses_reasoning_once(int fd) {
    sse_start(fd);
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"reasoning\",\"id\":\"rs_1\","
             "\"summary\":[{\"type\":\"summary_text\",\"text\":\"Let me think about it.\"}],\"encrypted_content\":\"enc_abc\"}}");
    sse_data(fd, "response.reasoning_summary_text.delta", "{\"type\":\"response.reasoning_summary_text.delta\",\"delta\":\"Let me think about it.\"}");
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":{\"type\":\"function_call\",\"id\":\"fc_r\","
             "\"call_id\":\"call_r\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo reasoned > reasoned.txt\\\"}\"}}");
    sse_data(fd, "response.completed",
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_reason\",\"model\":\"fake-model\",\"status\":\"completed\","
             "\"output\":[{\"type\":\"reasoning\",\"id\":\"rs_1\",\"summary\":[{\"type\":\"summary_text\",\"text\":\"Let me think about it.\"}],"
             "\"encrypted_content\":\"enc_abc\"},{\"type\":\"function_call\",\"id\":\"fc_r\",\"call_id\":\"call_r\",\"name\":\"bash\","
             "\"arguments\":\"{\\\"command\\\":\\\"echo reasoned > reasoned.txt\\\"}\"}],\"usage\":{\"input_tokens\":88,\"output_tokens\":13}}}");
}

static void responses_deepseek_reasoning_once(int fd) {
    char ev[4096];
    if (!g_stream) {
        send_json(fd, 200, NULL,
                  "{\"id\":\"resp_ds\",\"model\":\"deepseek-flash\",\"status\":\"completed\","
                  "\"output\":[{\"type\":\"reasoning\",\"id\":\"rs_ds\",\"content\":[{\"type\":\"reasoning_text\","
                  "\"text\":\"DeepSeek thinking.\"}]},{\"type\":\"message\",\"id\":\"msg_ds\",\"role\":\"assistant\","
                  "\"phase\":\"final_answer\",\"content\":[{\"type\":\"output_text\",\"text\":\"Running a command.\","
                  "\"annotations\":[],\"logprobs\":[]}]},{\"type\":\"function_call\",\"id\":\"fc_ds\",\"call_id\":\"call_ds\","
                  "\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo ds-reasoned > ds.txt\\\"}\"}],"
                  "\"usage\":{\"input_tokens\":70,\"input_tokens_details\":{\"cached_tokens\":10},\"output_tokens\":12,"
                  "\"output_tokens_details\":{\"reasoning_tokens\":5}}}");
        return;
    }
    sse_start(fd);
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":0,\"item\":{\"type\":\"reasoning\",\"id\":\"rs_ds\","
             "\"content\":[{\"type\":\"reasoning_text\",\"text\":\"DeepSeek thinking.\"}]}}");
    sse_data(fd, "response.reasoning_text.delta",
             "{\"type\":\"response.reasoning_text.delta\",\"delta\":\"DeepSeek thinking.\"}");
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":1,\"item\":{\"type\":\"message\",\"id\":\"msg_ds\","
             "\"role\":\"assistant\",\"phase\":\"final_answer\",\"content\":[{\"type\":\"output_text\",\"text\":\"Running a command.\","
             "\"annotations\":[],\"logprobs\":[]}]}}");
    sse_data(fd, "response.output_item.done",
             "{\"type\":\"response.output_item.done\",\"output_index\":2,\"item\":{\"type\":\"function_call\",\"id\":\"fc_ds\","
             "\"call_id\":\"call_ds\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo ds-reasoned > ds.txt\\\"}\"}}");
    sse_data(fd, "response.completed",
             "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_ds\",\"model\":\"deepseek-flash\",\"status\":\"completed\","
             "\"output\":[{\"type\":\"reasoning\",\"id\":\"rs_ds\",\"content\":[{\"type\":\"reasoning_text\",\"text\":\"DeepSeek thinking.\"}]},"
             "{\"type\":\"message\",\"id\":\"msg_ds\",\"role\":\"assistant\",\"phase\":\"final_answer\",\"content\":[{\"type\":\"output_text\","
             "\"text\":\"Running a command.\",\"annotations\":[],\"logprobs\":[]}]},{\"type\":\"function_call\",\"id\":\"fc_ds\","
             "\"call_id\":\"call_ds\",\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo ds-reasoned > ds.txt\\\"}\"}],"
             "\"usage\":{\"input_tokens\":70,\"input_tokens_details\":{\"cached_tokens\":10},\"output_tokens\":12,"
             "\"output_tokens_details\":{\"reasoning_tokens\":5}}}}");
    (void)ev;
}

static void anth_slow_tool_once(int fd) {
    sse_start(fd);
    sse_data(fd, "message_start",
             "{\"type\":\"message_start\",\"message\":{\"id\":\"msg_slow\",\"type\":\"message\",\"role\":\"assistant\","
             "\"model\":\"fake-claude\",\"content\":[],\"usage\":{\"input_tokens\":40,\"cache_read_input_tokens\":10,"
             "\"cache_creation_input_tokens\":0,\"output_tokens\":1}}}");
    sse_data(fd, "content_block_start", "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}");
    sse_data(fd, "content_block_delta", "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"Running.\"}}");
    sse_data(fd, "content_block_stop", "{\"type\":\"content_block_stop\",\"index\":0}");
    sse_data(fd, "content_block_start",
             "{\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_slow\","
             "\"name\":\"bash\",\"input\":{}}}");
    sse_data(fd, "content_block_delta",
             "{\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":"
             "\"{\\\"command\\\":\\\"sleep 1.2\\\"}\"}}");
    sse_data(fd, "content_block_stop", "{\"type\":\"content_block_stop\",\"index\":1}");
    sse_data(fd, "message_delta", "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":12}}");
    sse_data(fd, "message_stop", "{\"type\":\"message_stop\"}");
}

static void handle(int fd, const char *req, size_t reqlen) {
    /* 解析请求行与 body */
    const char *line_end = strstr(req, "\r\n");
    char method[16] = "", path[512] = "";
    if (line_end) sscanf(req, "%15s %511s", method, path);
    const char *body = strstr(req, "\r\n\r\n");
    body = body ? body + 4 : req + reqlen;
    g_count++;
    log_request(req, reqlen);
    if (strcmp(g_scenario, "drop_many") == 0 && g_count <= 4) return;
    {
        const char *hp = strstr(req, "\r\nHost: ");
        if (hp) {
            hp += 8;
            size_t i = 0;
            while (hp[i] && hp[i] != '\r' && hp[i] != '\n' && i + 1 < sizeof(g_host)) {
                g_host[i] = hp[i];
                i++;
            }
            g_host[i] = '\0';
        }
    }
    if (strcmp(method, "GET") == 0 && strstr(path, "/api/accounts/authorize") != NULL) {
        query_get(path, "nonce", g_oauth_nonce, sizeof(g_oauth_nonce));
        query_get(path, "state", g_oauth_state, sizeof(g_oauth_state));
        query_get(path, "redirect_uri", g_oauth_redirect, sizeof(g_oauth_redirect));
        query_get(path, "client_id", g_oauth_client, sizeof(g_oauth_client));
        if (strcmp(g_oauth_client, "dynamic_agent_client") == 0) {
            snprintf(g_oauth_client, sizeof(g_oauth_client), "issued-client-1");
        }
        char loc[2048];
        snprintf(loc, sizeof(loc), "%s?code=test-code&state=%s&client_id=%s",
                 g_oauth_redirect, g_oauth_state, g_oauth_client);
        send_redirect(fd, loc);
        return;
    }
    if (strcmp(method, "POST") == 0 && strstr(path, "/api/accounts/oauth/token") != NULL) {
        if (strstr(body, "grant_type=authorization_code")) {
            char payload[2048];
            snprintf(payload, sizeof(payload),
                     "{\"iss\":\"http://%s\",\"aud\":\"%s\",\"exp\":%ld,\"nonce\":\"%s\","
                     "\"sub\":\"chatgpt-user-1\",\"email\":\"test@example.com\"}",
                     g_host, g_oauth_client[0] ? g_oauth_client : "dynamic_agent_client",
                     (long)time(NULL) + 3600, g_oauth_nonce);
            char enc[4096];
            b64url_enc(payload, enc, sizeof(enc));
            char resp[8192];
            snprintf(resp, sizeof(resp),
                     "{\"access_token\":\"chatgpt-access-1\",\"refresh_token\":\"chatgpt-refresh-1\","
                     "\"expires_in\":3600,\"token_type\":\"Bearer\","
                     "\"id_token\":\"eyJhbGciOiJub25lIn0.%s.sig\"}", enc);
            send_json(fd, 200, NULL, resp);
        } else {
            send_json(fd, 200, NULL,
                      "{\"access_token\":\"chatgpt-access-2\",\"refresh_token\":\"chatgpt-refresh-2\","
                      "\"expires_in\":3600,\"token_type\":\"Bearer\"}");
        }
        return;
    }
    if (strcmp(method, "POST") == 0 && strstr(path, "/google/token") != NULL) {
        send_json(fd, 200, NULL,
                  "{\"access_token\":\"google-access-1\",\"expires_in\":3600,\"token_type\":\"Bearer\"}");
        return;
    }
    if (strcmp(method, "GET") == 0 && strstr(path, "/.well-known/oauth-protected-resource") != NULL) {
        char body[1024];
        snprintf(body, sizeof(body),
                 "{\"resource\":\"http://%s/mcp_oauth\",\"authorization_servers\":[\"http://%s\"]}",
                 g_host, g_host);
        send_json(fd, 200, NULL, body);
        return;
    }
    if (strcmp(method, "GET") == 0 && (strstr(path, "/.well-known/oauth-authorization-server") != NULL ||
                                       strstr(path, "/.well-known/openid-configuration") != NULL)) {
        char body[2048];
        snprintf(body, sizeof(body),
                 "{\"issuer\":\"http://%s\",\"authorization_endpoint\":\"http://%s/oauth/authorize\","
                 "\"token_endpoint\":\"http://%s/oauth/token\",\"registration_endpoint\":\"http://%s/oauth/register\","
                 "\"scopes_supported\":[\"mcp\"]}",
                 g_host, g_host, g_host, g_host);
        send_json(fd, 200, NULL, body);
        return;
    }
    if (strcmp(method, "POST") == 0 && strstr(path, "/oauth/register") != NULL) {
        send_json(fd, 200, NULL,
                  "{\"client_id\":\"mcp-client-1\",\"client_secret\":\"mcp-secret-1\","
                  "\"redirect_uris\":[\"http://127.0.0.1/callback\"]}");
        return;
    }
    if (strcmp(method, "GET") == 0 && strstr(path, "/oauth/authorize") != NULL) {
        char redirect[1024] = "", state[256] = "";
        query_get(path, "redirect_uri", redirect, sizeof(redirect));
        query_get(path, "state", state, sizeof(state));
        char loc[2048];
        snprintf(loc, sizeof(loc), "%s?code=mcp-code-1&state=%s", redirect, state);
        send_redirect(fd, loc);
        return;
    }
    if (strcmp(method, "POST") == 0 && strstr(path, "/oauth/token") != NULL) {
        if (strstr(body, "grant_type=authorization_code")) {
            send_json(fd, 200, NULL,
                      "{\"access_token\":\"mcp-access-1\",\"refresh_token\":\"mcp-refresh-1\","
                      "\"expires_in\":3600,\"token_type\":\"Bearer\"}");
        } else {
            send_json(fd, 200, NULL,
                      "{\"access_token\":\"mcp-access-2\",\"refresh_token\":\"mcp-refresh-2\","
                      "\"expires_in\":3600,\"token_type\":\"Bearer\"}");
        }
        return;
    }
    if (strcmp(method, "GET") == 0) {
        send_json(fd, 200, NULL,
                  "{\"testprov\":{\"api\":\"http://127.0.0.1/v1\",\"models\":{\"new-catalog-model\":{"
                  "\"cost\":{\"input\":1.5,\"output\":6,\"cache_read\":0.3},"
                  "\"limit\":{\"context\":777000,\"output\":8000},"
                  "\"reasoning_options\":[{\"type\":\"effort\",\"values\":[\"low\",\"high\"]}]}}}}");
        return;
    }
    if (strstr(path, "/mcp") != NULL) {
        if (strstr(path, "/mcp_oauth") != NULL &&
            !strstr(req, "Authorization: Bearer mcp-access-1") &&
            !strstr(req, "Authorization: Bearer mcp-access-2")) {
            char hdr[1024];
            snprintf(hdr, sizeof(hdr),
                     "WWW-Authenticate: Bearer resource_metadata=\"http://%s/.well-known/oauth-protected-resource\"\r\n",
                     g_host);
            send_json(fd, 401, hdr, "{\"error\":\"unauthorized\"}");
            return;
        }
        int rid = 0;
        const char *idp = body ? strstr(body, "\"id\":") : NULL;
        if (idp) sscanf(idp, "\"id\":%d", &rid);
        char resp[4096];
        if (body && strstr(body, "initialize")) {
            snprintf(resp, sizeof(resp),
                     "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":{\"protocolVersion\":\"2025-06-18\","
                     "\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"http-stub\",\"version\":\"1\"}}}", rid);
            send_json(fd, 200, "Mcp-Session-Id: sess-1\r\n", resp);
        } else if (body && strstr(body, "notifications/initialized")) {
            send_json(fd, 200, "Mcp-Session-Id: sess-1\r\n", "{}");
        } else if (body && strstr(body, "tools/list")) {
            snprintf(resp, sizeof(resp),
                     "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":{\"tools\":[{\"name\":\"http_tool\","
                     "\"description\":\"HTTP tool\",\"inputSchema\":{\"type\":\"object\"}}]}}", rid);
            send_json(fd, 200, "Mcp-Session-Id: sess-1\r\n", resp);
        } else if (body && strstr(body, "tools/call")) {
            snprintf(resp, sizeof(resp),
                     "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"http-ok\"}]}}", rid);
            send_json(fd, 200, "Mcp-Session-Id: sess-1\r\n", resp);
        } else {
            snprintf(resp, sizeof(resp),
                     "{\"jsonrpc\":\"2.0\",\"id\":%d,\"error\":{\"code\":-32601,\"message\":\"unknown\"}}", rid);
            send_json(fd, 200, "Mcp-Session-Id: sess-1\r\n", resp);
        }
        return;
    }
    if (body && strstr(body, "\"max_tokens\":0")) {
        send_json(fd, 200, NULL,
                  "{\"id\":\"msg_keep\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"fake-claude\","
                  "\"content\":[],\"stop_reason\":\"max_tokens\",\"usage\":{\"input_tokens\":40,"
                  "\"cache_read_input_tokens\":10,\"cache_creation_input_tokens\":0,\"output_tokens\":0}}");
        return;
    }

    /* 按请求路径选择协议：/responses、/chat/completions、/v1/messages */
    int chat = is_chat(path);
    int anth = is_anth(path);

    if (strcmp(g_scenario, "basic") == 0) {
        if (g_count == 1) { if (anth) anth_tool_once(fd); else if (chat) chat_tool_once(fd); else responses_tool_once(fd); }
        else { if (anth) anth_final(fd, "All done from Claude."); else if (chat) chat_final(fd, "All done from chat."); else responses_final(fd, "All done. Created proof.txt."); }
    } else if (strcmp(g_scenario, "multi") == 0) {
        if (g_count == 1) responses_multi_tool(fd);
        else responses_final(fd, "Both commands ran.");
    } else if (strcmp(g_scenario, "empty_once") == 0) {
        if (g_count == 1) responses_empty_once(fd);
        else responses_final(fd, "Recovered from empty reply.");
    } else if (strcmp(g_scenario, "malformed_tool") == 0) {
        responses_malformed_tool(fd);
    } else if (strcmp(g_scenario, "edit_once") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"echo changed > existing.txt; rm -f doomed.txt; echo new > added.txt\\\"}");
        else responses_final(fd, "Edited files.");
    } else if (strcmp(g_scenario, "prune_reasoning") == 0) {
        if (g_count == 1) responses_prune_first(fd);
        else if (g_count == 2) responses_prune_second(fd);
        else responses_final(fd, "Pruned reasoning done.");
    } else if (strcmp(g_scenario, "retry_429") == 0) {
        if (g_count == 1) send_json(fd, 429, "Retry-After: 0\r\n", "{\"error\":{\"type\":\"rate_limit_error\",\"message\":\"slow down\"}}");
        else responses_final(fd, "Retried and done.");
    } else if (strcmp(g_scenario, "retry_500") == 0) {
        if (g_count == 1) send_json(fd, 500, NULL, "{\"error\":{\"type\":\"server_error\",\"message\":\"boom\"}}");
        else responses_final(fd, "Recovered from 500.");
    } else if (strcmp(g_scenario, "drop_many") == 0) {
        responses_final(fd, "Recovered from dropped connections.");
    } else if (strcmp(g_scenario, "stream_fail_once") == 0) {
        if (g_count == 1) responses_stream_fail_once(fd);
        else responses_final(fd, "Recovered from a failed stream.");
    } else if (strcmp(g_scenario, "refusal") == 0) {
        responses_refusal(fd);
    } else if (strcmp(g_scenario, "context_full") == 0) {
        responses_context_full(fd);
    } else if (strcmp(g_scenario, "auth_fail") == 0) {
        responses_auth_fail(fd);
    } else if (strcmp(g_scenario, "reject_400_once") == 0) {
        if (g_count == 1) send_json(fd, 400, NULL, "{\"error\":{\"type\":\"invalid_request_error\",\"message\":\"No tool output found for function call call_x.\"}}");
        else responses_final(fd, "Restored and answered.");
    } else if (strcmp(g_scenario, "timeout") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"sleep 5\\\",\\\"timeout_s\\\":1}");
        else responses_final(fd, "Command timed out.");
    } else if (strcmp(g_scenario, "bad_args_json") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{not json");
        else responses_final(fd, "Handled bad JSON.");
    } else if (strcmp(g_scenario, "missing_command") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"timeout_s\\\":5}");
        else responses_final(fd, "Handled missing command.");
    } else if (strcmp(g_scenario, "unknown_tool") == 0) {
        if (g_count == 1) responses_single_call(fd, "web_search", "{}");
        else responses_final(fd, "Handled unknown tool.");
    } else if (strcmp(g_scenario, "big_output") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"seq 1 20000\\\"}");
        else responses_final(fd, "Big output done.");
    } else if (strcmp(g_scenario, "non_zero") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"echo oops >&2; exit 7\\\"}");
        else responses_final(fd, "Handled failure.");
    } else if (strcmp(g_scenario, "long_command") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"sleep 30\\\"}");
        else responses_final(fd, "Long command finished.");
    } else if (strcmp(g_scenario, "reasoning_once") == 0) {
        if (g_count == 1) responses_reasoning_once(fd);
        else responses_final(fd, "Reasoning round trip done.");
    } else if (strcmp(g_scenario, "deepseek_reasoning_once") == 0) {
        if (g_count == 1) responses_deepseek_reasoning_once(fd);
        else responses_final(fd, "Reasoning round trip done.");
    } else if (strcmp(g_scenario, "env_once") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"echo me=$ME secret=$SECRET_TOKEN added=$ADDED\\\"}");
        else responses_final(fd, "Env checked.");
    } else if (strcmp(g_scenario, "silent_progress") == 0) {
        if (g_count <= 5) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"true\\\"}");
        else responses_final(fd, "Progress done.");
    } else if (strcmp(g_scenario, "compact_once") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"true\\\"}");
        else if (g_count == 2) responses_final(fd, "Summary of earlier work.");
        else responses_final(fd, "Compacted and done.");
    } else if (strcmp(g_scenario, "anth_slow") == 0) {
        if (g_count == 1) anth_slow_tool_once(fd);
        else anth_final(fd, "Keepalive done.");
    } else if (strcmp(g_scenario, "suggest_once") == 0) {
        if (g_count == 1) responses_final(fd, "First reply.");
        else responses_final(fd, "Follow up?");
    } else if (strcmp(g_scenario, "slow_tool") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"sleep 1.2\\\"}");
        else responses_final(fd, "Steered done.");
    } else if (strcmp(g_scenario, "markdown_final") == 0) {
        responses_final(fd, "## Heading\\n\\n**bold** and `code` and [link](https://example.com)\\n\\n```c\\nint main() { return 0; } // ok\\n```\\n\\n| Name | Value |\\n|---|---|\\n| one | 2 |");
    } else if (strcmp(g_scenario, "slow_output") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"for i in 1 2 3; do echo live-$i; sleep 0.35; done\\\"}");
        else responses_final(fd, "Output done.");
    } else if (strcmp(g_scenario, "persistent_once") == 0) {
        if (g_count == 1) responses_persistent_turn(fd);
        else responses_final(fd, "Persistent done.");
    } else if (strcmp(g_scenario, "persistent_expired") == 0) {
        responses_persistent_incomplete(fd);
    } else if (strcmp(g_scenario, "ask_once") == 0) {
        if (g_count == 1) responses_single_call(fd, "request_user_input", "{\\\"questions\\\":[{\\\"title\\\":\\\"Pick one?\\\",\\\"options\\\":[\\\"alpha\\\",\\\"beta\\\"]}]}");
        else responses_final(fd, "Question answered.");
    } else if (strcmp(g_scenario, "overflow_after_turn") == 0) {
        if (g_count == 1) responses_single_call(fd, "bash", "{\\\"command\\\":\\\"true\\\"}");
        else if (g_count == 2) send_json(fd, 400, NULL, "{\"error\":{\"type\":\"invalid_request_error\",\"code\":\"context_length_exceeded\",\"message\":\"context length exceeded\"}}");
        else if (g_count == 3) responses_final(fd, "Summary after overflow.");
        else responses_final(fd, "Recovered from overflow.");
    } else if (strcmp(g_scenario, "final_only") == 0) {
        if (anth) anth_final(fd, "Anthropic reply."); else if (chat) chat_final(fd, "Chat reply."); else responses_final(fd, "Responses reply.");
    } else {
        responses_final(fd, "Unknown scenario, but here is a reply.");
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s PORT SCENARIO [LOGFILE] [--json]\n", argv[0]);
        return 2;
    }
    int port = atoi(argv[1]);
    g_scenario = argv[2];
    g_log = argc > 3 ? argv[3] : NULL;
    for (int i = 3; i < argc; i++) if (strcmp(argv[i], "--json") == 0) g_stream = 0;
    signal(SIGPIPE, SIG_IGN);
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind"); return 1; }
    if (listen(srv, 16) != 0) { perror("listen"); return 1; }
    fprintf(stdout, "listening %d\n", port);
    fflush(stdout);
    while (1) {
        int fd = accept(srv, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        char *buf = calloc(1, 4 * 1024 * 1024);
        size_t len = 0;
        char tmp[65536];
        ssize_t n;
        size_t header_end = 0;
        long content_length = -1;
        while ((n = recv(fd, tmp, sizeof(tmp), 0)) > 0) {
            if (len + (size_t)n + 1 < 4 * 1024 * 1024) {
                memcpy(buf + len, tmp, (size_t)n);
                len += (size_t)n;
                buf[len] = '\0';
            }
            if (!header_end) {
                char *he = strstr(buf, "\r\n\r\n");
                if (he) {
                    header_end = (size_t)(he - buf) + 4;
                    char *cl = strcasestr(buf, "\r\nContent-Length:");
                    if (cl) content_length = atol(cl + 17);
                }
            }
            if (header_end && content_length >= 0 && len >= header_end + (size_t)content_length) break;
            if (header_end && content_length < 0) break;
        }
        if (n > 0 || len > 0) handle(fd, buf, len);
        close(fd);
        free(buf);
    }
    close(srv);
    return 0;
}
