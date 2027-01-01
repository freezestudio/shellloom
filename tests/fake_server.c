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
#include <unistd.h>

static const char *g_scenario = "basic";
static const char *g_log = NULL;
static int g_count = 0;
static int g_stream = 1;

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

static int is_anth(const char *path) { return strstr(path, "/v1/messages") != NULL; }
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
    if (strcmp(method, "GET") == 0) {
        send_json(fd, 200, NULL,
                  "{\"testprov\":{\"api\":\"http://127.0.0.1/v1\",\"models\":{\"new-catalog-model\":{"
                  "\"cost\":{\"input\":1.5,\"output\":6,\"cache_read\":0.3},"
                  "\"limit\":{\"context\":777000,\"output\":8000},"
                  "\"reasoning_options\":[{\"type\":\"effort\",\"values\":[\"low\",\"high\"]}]}}}}");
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
