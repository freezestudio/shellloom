/* shellloom — 无界面 JSON Lines 事件流（--json）。 */
#ifndef SHELLLOOM_EVENTS_H
#define SHELLLOOM_EVENTS_H

#include "agent.h"

typedef struct EventStream EventStream;

/* 给 Agent 挂上 JSON 事件回调，并关闭 stderr 上的人类可读日志。 */
EventStream *events_attach(Agent *a);
void events_free(EventStream *ev);
/* 输出最终 result 事件；a 可为 NULL（例如尚未创建会话就失败）。 */
void events_result(const Agent *a, const char *status, const char *summary, int exit_code);
void events_result_error(const char *summary, const char *error_code);

#endif
