/* shellloom — 极简终端行编辑器：历史、左右移动、退格、Ctrl-C/Ctrl-D。非 TTY 时退回 getline。 */
#ifndef SHELLLOOM_LINEEDIT_H
#define SHELLLOOM_LINEEDIT_H

#include <stddef.h>

typedef enum { LE_LINE = 0, LE_EOF = 1, LE_INTERRUPT = 2 } LeStatus;

/* Tab 补全回调：返回以 NULL 结尾的候选字符串数组（由 lineedit 释放），或 NULL 表示无候选。 */
typedef char **(*LeCompleter)(const char *line, size_t cursor, void *ud);
void le_set_completer(LeCompleter completer, void *ud);
/* Ctrl-V 粘贴回调：返回要插入到行中的文本（malloc，可为 NULL）。 */
typedef char *(*LePasteProvider)(void *ud);
void le_set_paste_provider(LePasteProvider provider, void *ud);
LeStatus le_readline(const char *prompt, char **out);
void le_add_history(const char *line);
void le_clear_history(void);

#endif
