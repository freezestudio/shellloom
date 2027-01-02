/* shellloom — 全屏终端 UI（TUI）。仅在 stdin/stdout 都是 TTY 时由 repl_run 分派。 */
#ifndef SHELLLOOM_TUI_H
#define SHELLLOOM_TUI_H

#include "agent.h"

int tui_run(Agent *a, const char *initial_message);

#endif
