/* shellloom — 基于 libcurl 的 HTTPS POST 客户端，支持流式回调与取消。 */
#ifndef SHELLLOOM_HTTP_H
#define SHELLLOOM_HTTP_H

#include <stddef.h>

typedef struct {
    int status;                 /* HTTP 状态码；0 表示没有收到 HTTP 响应 */
    char *body;                 /* 非流式调用的完整响应体；流式调用为 NULL */
    size_t body_len;
    char *headers;              /* 原始响应头（含换行），供 MCP 会话等读取；可为 NULL */
    size_t headers_len;
    double retry_after;         /* 秒；未提供为 -1 */
    int curl_code;              /* CURLE_*；0 表示传输完成 */
    char error[512];            /* curl 错误或取消说明 */
    int aborted;                /* 被取消回调中断 */
    int timed_out;
} HttpResult;

/* 返回已消费字节数；返回 0 会中止传输。 */
typedef size_t (*HttpChunkFn)(const char *data, size_t len, void *ud);

/* curl 全局初始化 / 清理 */
void http_global_init(void);
void http_global_cleanup(void);

/* 设置取消检查：返回非 0 时中止当前传输。 */
void http_set_cancel_check(int (*check)(void));

/* POST JSON。成功完成传输返回 0（包括 HTTP 4xx/5xx，此时 status 有值）；传输层失败返回 -1。
 * headers 为 NULL 结尾的字符串数组。stream_fn 非 NULL 时每个数据块交给它且不保存 body。 */
int http_post(const char *url, const char *const *headers, const char *body, size_t body_len,
              const char *user_agent, long idle_timeout_s, HttpChunkFn stream_fn, void *stream_ud,
              HttpResult *res);

/* GET（用于模型目录等只读接口）。成功完成传输返回 0；HTTP 错误仍返回 0 且 status 有值。 */
int http_get(const char *url, const char *const *headers, const char *user_agent, long idle_timeout_s,
             HttpResult *res);

void http_result_free(HttpResult *res);

#endif
