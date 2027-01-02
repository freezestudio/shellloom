/* shellloom — JSON Lines RPC 模式（stdio 按行收发 JSON 命令与事件流）。 */
#ifndef SHELLLOOM_RPC_H
#define SHELLLOOM_RPC_H

#include "json.h"

/* 运行 RPC stdio 服务循环，直到 stdin 关闭。overrides 为全局选项（--model/--provider/--api-base/--profile 等），
 * 用于新建会话。返回进程退出码。 */
int rpc_run(const Json *overrides);

#endif
