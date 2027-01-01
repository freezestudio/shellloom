/* shellloom — 仅本机访问的浏览器界面：HTTP + SSE 服务，复用同一套 Agent/Session。 */
#ifndef SHELLLOOM_WEB_H
#define SHELLLOOM_WEB_H

/* 运行 `shellloom web` 服务（参数：--port N、--no-open、--json）；返回进程退出码。 */
int web_run(int argc, char **argv);

#endif
