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
        } else if (c == 27) { /* ESC 序列 */
            unsigned char seq[2] = {0, 0};
            if (read(STDIN_FILENO, &seq[0], 1) != 1) continue;
            if (seq[0] != '[' && seq[0] != 'O') continue;
            if (read(STDIN_FILENO, &seq[1], 1) != 1) continue;
            if (seq[1] >= '0' && seq[1] <= '9') {
                unsigned char tilde = 0;
                if (read(STDIN_FILENO, &tilde, 1) == 1 && tilde == '~') {
                    if (seq[1] == '3' && cursor < buf.len) { /* Delete */
                        size_t next = utf8_next(buf.data, buf.len, cursor);
                        memmove(buf.data + cursor, buf.data + next, buf.len - next);
                        buf.len -= next - cursor;
                        buf.data[buf.len] = '\0';
                        redraw(prompt, &buf, cursor);
                    } else if (seq[1] == '1' || seq[1] == '7') { cursor = 0; redraw(prompt, &buf, cursor); }
                    else if (seq[1] == '4' || seq[1] == '8') { cursor = buf.len; redraw(prompt, &buf, cursor); }
                }
                continue;
            }
            switch (seq[1]) {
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
