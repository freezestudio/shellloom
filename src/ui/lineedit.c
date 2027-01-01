#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "lineedit.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define HIST_MAX 200

static char *g_hist[HIST_MAX];
static int g_hist_len = 0;
static LeCompleter g_completer = NULL;
static void *g_completer_ud = NULL;
static LePasteProvider g_paste_provider = NULL;
static void *g_paste_ud = NULL;

void le_set_completer(LeCompleter completer, void *ud) {
    g_completer = completer;
    g_completer_ud = ud;
}

void le_set_paste_provider(LePasteProvider provider, void *ud) {
    g_paste_provider = provider;
    g_paste_ud = ud;
}

static void buf_insert(StrBuf *buf, size_t *cursor, const char *s, size_t n) {
    if (!s || n == 0) return;
    StrBuf nb;
    sb_init(&nb);
    if (*cursor > 0 && buf->data) sb_addn(&nb, buf->data, *cursor);
    sb_addn(&nb, s, n);
    if (buf->data && *cursor < buf->len) sb_addn(&nb, buf->data + *cursor, buf->len - *cursor);
    sb_reset(buf);
    sb_addn(buf, nb.data ? nb.data : "", nb.len);
    sb_free(&nb);
    *cursor += n;
}

void le_add_history(const char *line) {
    if (!line || !*line) return;
    if (g_hist_len > 0 && strcmp(g_hist[g_hist_len - 1], line) == 0) return;
    if (g_hist_len == HIST_MAX) {
        free(g_hist[0]);
        memmove(&g_hist[0], &g_hist[1], (HIST_MAX - 1) * sizeof(char *));
        g_hist_len--;
    }
    g_hist[g_hist_len++] = xstrdup(line);
}

void le_clear_history(void) {
    for (int i = 0; i < g_hist_len; i++) free(g_hist[i]);
    g_hist_len = 0;
}

static void redraw(const char *prompt, const StrBuf *buf, size_t cursor) {
    fputs("\r\033[K", stdout);
    fputs(prompt, stdout);
    if (buf->data) fwrite(buf->data, 1, buf->len, stdout);
    if (cursor < buf->len) fprintf(stdout, "\033[%zuD", buf->len - cursor);
    fflush(stdout);
}

static int word_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* Tab 补全：唯一候选直接替换并补空格；多候选先补公共前缀，再按 Tab 列出候选。 */
static void complete_line(const char *prompt, StrBuf *buf, size_t *cursor_pos) {
    if (!g_completer) return;
    char *cur = buf->data ? buf->data : "";
    char **items = g_completer(cur, *cursor_pos, g_completer_ud);
    if (!items || !items[0]) {
        if (items) free(items);
        return;
    }
    int count = 0;
    while (items[count]) count++;
    size_t cursor = *cursor_pos;
    size_t start = cursor;
    while (start > 0 && !word_space(cur[start - 1])) start--;
    size_t end = cursor;
    while (end < buf->len && !word_space(cur[end])) end++;
    if (count == 1) {
        const char *cand = items[0];
        StrBuf nb;
        sb_init(&nb);
        if (start > 0) sb_addn(&nb, cur, start);
        sb_add(&nb, cand);
        size_t new_cursor = start + strlen(cand);
        if (end < buf->len) {
            sb_addn(&nb, cur + end, buf->len - end);
        } else {
            sb_addch(&nb, ' ');
            new_cursor++;
        }
        sb_reset(buf);
        sb_addn(buf, nb.data ? nb.data : "", nb.len);
        sb_free(&nb);
        *cursor_pos = new_cursor;
        redraw(prompt, buf, *cursor_pos);
    } else {
        size_t lcp = strlen(items[0]);
        for (int i = 1; i < count; i++) {
            size_t k = 0;
            while (k < lcp && items[0][k] && items[i][k] && items[0][k] == items[i][k]) k++;
            lcp = k;
        }
        size_t typed = end - start;
        if (lcp > typed) {
            StrBuf nb;
            sb_init(&nb);
            if (start > 0) sb_addn(&nb, cur, start);
            sb_addn(&nb, items[0], lcp);
            if (end < buf->len) sb_addn(&nb, cur + end, buf->len - end);
            sb_reset(buf);
            sb_addn(buf, nb.data ? nb.data : "", nb.len);
            sb_free(&nb);
            *cursor_pos = start + lcp;
            redraw(prompt, buf, *cursor_pos);
        } else {
            fputc('\n', stdout);
            int col = 0;
            for (int i = 0; i < count; i++) {
                fputs("  ", stdout);
                fputs(items[i], stdout);
                if (++col % 4 == 0) fputc('\n', stdout);
            }
            if (col % 4 != 0) fputc('\n', stdout);
            redraw(prompt, buf, *cursor_pos);
        }
    }
    for (int i = 0; i < count; i++) free(items[i]);
    free(items);
}

static size_t utf8_prev(const char *s, size_t pos) {
    if (pos == 0) return 0;
    pos--;
    while (pos > 0 && ((unsigned char)s[pos] & 0xC0) == 0x80) pos--;
    return pos;
}

static size_t utf8_next(const char *s, size_t len, size_t pos) {
    if (pos >= len) return len;
    pos++;
    while (pos < len && ((unsigned char)s[pos] & 0xC0) == 0x80) pos++;
    return pos;
}

static LeStatus readline_raw(const char *prompt, char **out) {
    struct termios oldt, newt;
    tcgetattr(STDIN_FILENO, &oldt);
    newt = oldt;
    newt.c_lflag &= (tcflag_t)~(ICANON | ECHO | ISIG | IEXTEN);
    newt.c_iflag &= (tcflag_t)~(IXON | ICRNL | INLCR);
    newt.c_cc[VMIN] = 1;
    newt.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &newt);
    fputs("\033[?2004h", stdout); /* 启用 bracketed paste */

    StrBuf buf;
    sb_init(&buf);
    size_t cursor = 0;
    int hist_pos = g_hist_len;
    char *saved_cur = NULL;
    fputs(prompt, stdout);
    fflush(stdout);
    LeStatus status = LE_LINE;
    int done = 0;
    while (!done) {
        unsigned char c;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n <= 0) {
            status = LE_EOF;
            break;
        }
        if (c == '\r' || c == '\n') {
            fputs("\r\n", stdout);
            fflush(stdout);
            done = 1;
        } else if (c == 3) { /* Ctrl-C */
            fputs("^C\r\n", stdout);
            fflush(stdout);
            sb_free(&buf);
            status = LE_INTERRUPT;
            done = 1;
        } else if (c == 4) { /* Ctrl-D */
            if (buf.len == 0) {
                fputs("\r\n", stdout);
                fflush(stdout);
                status = LE_EOF;
                done = 1;
            }
        } else if (c == 9) { /* Tab 补全 */
            complete_line(prompt, &buf, &cursor);
        } else if (c == 22) { /* Ctrl-V 粘贴剪贴板图片路径 */
            if (g_paste_provider) {
                char *ins = g_paste_provider(g_paste_ud);
                if (ins && *ins) buf_insert(&buf, &cursor, ins, strlen(ins));
                free(ins);
                redraw(prompt, &buf, cursor);
            }
        } else if (c == 127 || c == 8) {
            if (cursor > 0) {
                size_t prev = utf8_prev(buf.data, cursor);
                size_t rem = cursor - prev;
                memmove(buf.data + prev, buf.data + cursor, buf.len - cursor);
                buf.len -= rem;
                buf.data[buf.len] = '\0';
                cursor = prev;
                redraw(prompt, &buf, cursor);
            }
        } else if (c == 1 || c == 5) { /* Ctrl-A / Ctrl-E */
            cursor = (c == 1) ? 0 : buf.len;
            redraw(prompt, &buf, cursor);
        } else if (c == 11) { /* Ctrl-K 删除到行尾 */
            buf.len = cursor;
            if (buf.data) buf.data[buf.len] = '\0';
            redraw(prompt, &buf, cursor);
        } else if (c == 21) { /* Ctrl-U 删除到行首 */
            if (cursor > 0) {
                memmove(buf.data, buf.data + cursor, buf.len - cursor);
                buf.len -= cursor;
                buf.data[buf.len] = '\0';
                cursor = 0;
                redraw(prompt, &buf, cursor);
            }
        } else if (c == 27) { /* ESC / CSI 序列与 bracketed paste */
            unsigned char kind = 0;
            if (read(STDIN_FILENO, &kind, 1) != 1) continue;
            if (kind != '[' && kind != 'O') continue;
            char param[16];
            size_t plen = 0;
            unsigned char final = 0;
            while (read(STDIN_FILENO, &final, 1) == 1) {
                if (final >= 0x40 && final <= 0x7e) break;
                if (plen < sizeof(param) - 1) param[plen++] = (char)final;
            }
            if (!(final >= 0x40 && final <= 0x7e)) continue;
            param[plen] = '\0';
            if (final == '~') {
                int code = atoi(param);
                if (code == 200) { /* 粘贴开始：读到 ESC[201~ 为止，换行转空格以保持单行编辑 */
                    StrBuf pasted;
                    sb_init(&pasted);
                    int ended = 0;
                    while (!ended) {
                        unsigned char ch;
                        if (read(STDIN_FILENO, &ch, 1) != 1) break;
                        if (ch == 27) {
                            unsigned char rest[5];
                            size_t got = 0;
                            while (got < 5) {
                                if (read(STDIN_FILENO, &rest[got], 1) != 1) break;
                                got++;
                            }
                            if (got == 5 && rest[0] == '[' && rest[1] == '2' && rest[2] == '0' &&
                                rest[3] == '1' && rest[4] == '~') {
                                ended = 1;
                                break;
                            }
                            if (got == 0) break;
                            sb_addch(&pasted, (char)ch);
                            for (size_t k = 0; k < got; k++) sb_addch(&pasted, (char)rest[k]);
                            continue;
                        }
                        if (ch == '\r' || ch == '\n' || ch == '\t') sb_addch(&pasted, ' ');
                        else sb_addch(&pasted, (char)ch);
                    }
                    if (pasted.len > 0) {
                        buf_insert(&buf, &cursor, pasted.data, pasted.len);
                        redraw(prompt, &buf, cursor);
                    }
                    sb_free(&pasted);
                } else if (code == 3 && cursor < buf.len) { /* Delete */
                    size_t next = utf8_next(buf.data ? buf.data : "", buf.len, cursor);
                    memmove(buf.data + cursor, buf.data + next, buf.len - next);
                    buf.len -= next - cursor;
                    buf.data[buf.len] = '\0';
                    redraw(prompt, &buf, cursor);
                } else if (code == 1 || code == 7) {
                    cursor = 0;
                    redraw(prompt, &buf, cursor);
                } else if (code == 4 || code == 8) {
                    cursor = buf.len;
                    redraw(prompt, &buf, cursor);
                }
            } else {
                switch (final) {
                    case 'A':
                        if (g_hist_len > 0 && hist_pos > 0) {
                            if (hist_pos == g_hist_len) { free(saved_cur); saved_cur = xstrdup(buf.data ? buf.data : ""); }
                            hist_pos--;
                            sb_reset(&buf);
                            sb_add(&buf, g_hist[hist_pos]);
                            cursor = buf.len;
                            redraw(prompt, &buf, cursor);
                        }
                        break;
                    case 'B':
                        if (hist_pos < g_hist_len) {
                            hist_pos++;
                            sb_reset(&buf);
                            sb_add(&buf, hist_pos == g_hist_len ? (saved_cur ? saved_cur : "") : g_hist[hist_pos]);
                            cursor = buf.len;
                            redraw(prompt, &buf, cursor);
                        }
                        break;
                    case 'C':
                        cursor = utf8_next(buf.data ? buf.data : "", buf.len, cursor);
                        redraw(prompt, &buf, cursor);
                        break;
                    case 'D':
                        cursor = utf8_prev(buf.data ? buf.data : "", cursor);
                        redraw(prompt, &buf, cursor);
                        break;
                    case 'H': cursor = 0; redraw(prompt, &buf, cursor); break;
                    case 'F': cursor = buf.len; redraw(prompt, &buf, cursor); break;
                    default: break;
                }
            }
        } else if (c >= 32) {
            sb_reserve(&buf, 1);
            memmove(buf.data + cursor + 1, buf.data + cursor, buf.len - cursor);
            buf.data[cursor] = (char)c;
            buf.len++;
            buf.data[buf.len] = '\0';
            cursor++;
            redraw(prompt, &buf, cursor);
        }
    }
    fputs("\033[?2004l", stdout); /* 关闭 bracketed paste */
    fflush(stdout);
    tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
    free(saved_cur);
    if (status == LE_LINE) {
        *out = sb_detach(&buf);
    } else {
        sb_free(&buf);
        *out = NULL;
    }
    return status;
}

LeStatus le_readline(const char *prompt, char **out) {
    *out = NULL;
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fputs(prompt, stderr);
        fflush(stderr);
        char *line = NULL;
        size_t cap = 0;
        ssize_t n = getline(&line, &cap, stdin);
        if (n < 0) {
            free(line);
            return LE_EOF;
        }
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        *out = line;
        return LE_LINE;
    }
    return readline_raw(prompt, out);
}
