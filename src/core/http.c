#define _GNU_SOURCE
#include "http.h"

#include <ctype.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int g_initialized = 0;
static int (*g_cancel_check)(void) = NULL;
static int g_cancel_hit = 0;

void http_set_cancel_check(int (*check)(void)) { g_cancel_check = check; }

typedef struct {
    HttpResult *res;
    HttpChunkFn chunk_fn;
    void *chunk_ud;
    int write_aborted;
} WriteCtx;

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    WriteCtx *ctx = ud;
    size_t n = size * nmemb;
    /* 总是保留一份原始响应体：HTTP 200 的流内错误或 4xx 的错误详情都在里面。 */
    char *nb = realloc(ctx->res->body, ctx->res->body_len + n + 1);
    if (!nb) return 0;
    ctx->res->body = nb;
    memcpy(nb + ctx->res->body_len, ptr, n);
    ctx->res->body_len += n;
    nb[ctx->res->body_len] = '\0';
    if (ctx->chunk_fn) {
        size_t used = ctx->chunk_fn(ptr, n, ctx->chunk_ud);
        if (used < n) {
            ctx->write_aborted = 1;
            return used;
        }
    }
    return n;
}

static size_t header_cb(char *buffer, size_t size, size_t nitems, void *ud) {
    HttpResult *res = ud;
    size_t n = size * nitems;
    char *line = malloc(n + 1);
    if (!line) return n;
    memcpy(line, buffer, n);
    line[n] = '\0';
    /* 去掉行尾 */
    while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n')) line[--n] = '\0';
    {
        char *nh = realloc(res->headers, res->headers_len + n + 2);
        if (nh) {
            res->headers = nh;
            memcpy(nh + res->headers_len, line, n);
            nh[res->headers_len + n] = '\n';
            res->headers_len += n + 1;
            nh[res->headers_len] = '\0';
        }
    }
    if (strncasecmp(line, "HTTP/", 5) == 0) {
        const char *sp = strchr(line, ' ');
        if (sp) res->status = atoi(sp + 1);
    } else if (strncasecmp(line, "Retry-After:", 12) == 0) {
        const char *v = line + 12;
        while (*v == ' ' || *v == '\t') v++;
        char *end = NULL;
        double d = strtod(v, &end);
        if (end && end != v) res->retry_after = d;
    }
    free(line);
    return size * nitems;
}

static int progress_cb(void *ud, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)ud; (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    if (g_cancel_check && g_cancel_check()) {
        g_cancel_hit = 1;
        return 1;
    }
    return 0;
}

void http_global_init(void) {
    if (!g_initialized) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        g_initialized = 1;
    }
}

void http_global_cleanup(void) {
    if (g_initialized) {
        curl_global_cleanup();
        g_initialized = 0;
    }
}

void http_result_free(HttpResult *res) {
    if (!res) return;
    free(res->body);
    res->body = NULL;
    res->body_len = 0;
    free(res->headers);
    res->headers = NULL;
    res->headers_len = 0;
}

int http_post(const char *url, const char *const *headers, const char *body, size_t body_len,
              const char *user_agent, long idle_timeout_s, HttpChunkFn stream_fn, void *stream_ud,
              HttpResult *res) {
    memset(res, 0, sizeof(*res));
    res->retry_after = -1;
    http_global_init();
    CURL *curl = curl_easy_init();
    if (!curl) {
        snprintf(res->error, sizeof(res->error), "could not initialize HTTP client");
        return -1;
    }
    WriteCtx wctx = {.res = res, .chunk_fn = stream_fn, .chunk_ud = stream_ud, .write_aborted = 0};
    struct curl_slist *hdrs = NULL;
    if (headers) {
        for (int i = 0; headers[i]; i++) hdrs = curl_slist_append(hdrs, headers[i]);
    }
    char errbuf[CURL_ERROR_SIZE];
    errbuf[0] = '\0';
    g_cancel_hit = 0;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body_len);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent ? user_agent : "shellloom");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    if (idle_timeout_s > 0) {
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, idle_timeout_s);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, res);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
#ifdef CURLOPT_HTTP_VERSION
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
#endif
    CURLcode rc = curl_easy_perform(curl);
    res->curl_code = (int)rc;
    if (rc != CURLE_OK) {
        if (g_cancel_hit || wctx.write_aborted) {
            res->aborted = 1;
            snprintf(res->error, sizeof(res->error), "cancelled");
        } else {
            if (rc == CURLE_OPERATION_TIMEDOUT) res->timed_out = 1;
            snprintf(res->error, sizeof(res->error), "%s", errbuf[0] ? errbuf : curl_easy_strerror(rc));
        }
        if (res->status == 0) res->status = 0;
    }
    if (rc == CURLE_OK && res->status == 0) res->status = 200;
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return rc == CURLE_OK ? 0 : -1;
}

int http_get(const char *url, const char *const *headers, const char *user_agent, long idle_timeout_s,
             HttpResult *res) {
    memset(res, 0, sizeof(*res));
    res->retry_after = -1;
    http_global_init();
    CURL *curl = curl_easy_init();
    if (!curl) {
        snprintf(res->error, sizeof(res->error), "could not initialize HTTP client");
        return -1;
    }
    WriteCtx wctx = {.res = res, .chunk_fn = NULL, .chunk_ud = NULL, .write_aborted = 0};
    struct curl_slist *hdrs = NULL;
    if (headers) for (int i = 0; headers[i]; i++) hdrs = curl_slist_append(hdrs, headers[i]);
    char errbuf[CURL_ERROR_SIZE];
    errbuf[0] = '\0';
    g_cancel_hit = 0;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent ? user_agent : "shellloom");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    if (idle_timeout_s > 0) curl_easy_setopt(curl, CURLOPT_TIMEOUT, idle_timeout_s);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, res);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
#ifdef CURLOPT_HTTP_VERSION
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
#endif
    CURLcode rc = curl_easy_perform(curl);
    res->curl_code = (int)rc;
    if (rc != CURLE_OK) {
        if (g_cancel_hit || wctx.write_aborted) {
            res->aborted = 1;
            snprintf(res->error, sizeof(res->error), "cancelled");
        } else {
            if (rc == CURLE_OPERATION_TIMEDOUT) res->timed_out = 1;
            snprintf(res->error, sizeof(res->error), "%s", errbuf[0] ? errbuf : curl_easy_strerror(rc));
        }
    }
    if (rc == CURLE_OK && res->status == 0) res->status = 200;
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    return rc == CURLE_OK ? 0 : -1;
}
