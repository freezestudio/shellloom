/* shellloom — 远程执行环境协议：帧协议、daemon（shellloom env serve）与客户端。 */
#ifndef SHELLLOOM_ENV_H
#define SHELLLOOM_ENV_H

#include "json.h"

typedef struct EnvClient EnvClient;

typedef struct {
    char *out;
    int exit_code;
    int timed_out;
} EnvExecResult;

typedef void (*EnvChunkFn)(const char *data, size_t len, void *ud);

/* 启动远程环境命令（通过 sh -c，例如 "shellloom env serve" 或 "ssh host shellloom env serve"）
 * 并完成 HELLO 握手；失败返回 NULL 并写 err_out。 */
EnvClient *env_client_spawn(const char *command, const char *cwd, double timeout_s, char **err_out);
void env_client_close(EnvClient *c);
/* 在远程环境执行 shell 命令；流式回调输出并返回退出码/超时。成功返回 0。 */
int env_client_exec(EnvClient *c, const char *command, const char *cwd, long timeout_s,
                    EnvChunkFn on_chunk, void *ud, EnvExecResult *res, char **err_out);
/* 通用请求：params 为 JSON 对象，op 字段指定操作（exec/stat/read_file/write_file/mkdir/remove/rename/list_files）。 */
int env_client_request(EnvClient *c, const Json *params, const char *payload, size_t payload_len,
                       Json **result_out, char **result_payload, size_t *result_payload_len,
                       EnvChunkFn on_chunk, void *ud, char **err_out);

/* daemon 主循环（stdio 帧协议）；args 为 `env serve` 之后的参数。 */
int env_daemon_main(int argc, char **argv);

#endif
