/* shellloom — 交互式终端界面。 */
#ifndef SHELLLOOM_REPL_H
#define SHELLLOOM_REPL_H

#include "agent.h"

int repl_run(Agent *a, const char *initial_message);

/* 供 TUI 复用的命令/辅助入口（管道模式仍使用上面的 repl_run 内置流程）。 */
int repl_command_line(Agent *a, const char *line);
void repl_shell_line(Agent *a, const char *line);
int repl_session_trusted(Agent *a);
char **repl_extract_images(const char *cwd, const char *text, int *count_out);
char *repl_paste_image(Agent *a, char **err_out);

#endif
