/* shellloom — 极简终端行编辑器：历史、左右移动、退格、Ctrl-C/Ctrl-D。非 TTY 时退回 getline。 */
#ifndef SHELLLOOM_LINEEDIT_H
#define SHELLLOOM_LINEEDIT_H

typedef enum { LE_LINE = 0, LE_EOF = 1, LE_INTERRUPT = 2 } LeStatus;

LeStatus le_readline(const char *prompt, char **out);
void le_add_history(const char *line);
void le_clear_history(void);

#endif
