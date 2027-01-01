/* shellloom — ACP v1 智能体：通过 stdio 的换行分隔 JSON-RPC 供编辑器连接。 */
#ifndef SHELLLOOM_ACP_H
#define SHELLLOOM_ACP_H

#include "json.h"

/* 运行 ACP stdio 服务循环，直到 stdin 关闭；overrides 为全局选项（--model/--provider/--api-base/--profile 等），
 * 用于新建会话。返回进程退出码。 */
int acp_run(const Json *overrides);

#endif
