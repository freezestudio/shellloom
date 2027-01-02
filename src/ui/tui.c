/* shellloom — 全屏终端 UI（TUI）。
 *
 * 布局：顶部标题栏、可滚动的对话区、分隔线、多行输入区、底部状态栏。
 * 特性：流式文本/推理、工具折叠与 Ctrl-O 展开、斜杠命令与 @ 文件补全弹窗、
 * 模型/effort/主题选择器、结构化提问卡片、运行中排队插话、历史搜索、会话内查找、
 * 外部编辑器输入、主题与 thinking 显示设置、窗口缩放重绘、Ctrl-Z 挂起等。 */
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "tui.h"
#include "config.h"
#include "fuzzy.h"
#include "repl.h"
#include "session.h"
#include "util.h"
#include "worktree.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ 样式与颜色 */

typedef enum {
    ST_DEFAULT = 0,
    ST_HEADER,
    ST_FOOTER,
    ST_USER,
    ST_ASSISTANT,
    ST_THINKING,
    ST_TOOL,
    ST_TOOL_OUT,
    ST_NOTICE,
    ST_ERROR,
    ST_RULE,
    ST_CODE,
    ST_HEADING,
    ST_BULLET,
    ST_DIM,
    ST_PROMPT,
    ST_SELECTED,
    ST_QUESTION,
    ST_OPTION,
    ST_OPTION_SEL,
    ST_COMMAND,
    ST_ACCENT,
    ST_BOLD,
    ST_ITALIC,
    ST_LINK,
    ST_MD_CODE,
    ST_SEARCH,
    ST_SYN_KEYWORD,
    ST_SYN_STRING,
    ST_SYN_COMMENT,
    ST_SYN_NUMBER,
    ST_SYN_TYPE,
    ST_COUNT
} Style;

typedef struct {
    const char *reset;
    char code[ST_COUNT][96];
    int colors;
} Palette;

/* ------------------------------------------------------------------ 数据结构 */

typedef enum { BK_USER, BK_ASSISTANT, BK_THINKING, BK_TOOL, BK_NOTICE, BK_ERROR, BK_COMMAND } BlockKind;

typedef struct {
    BlockKind kind;
    StrBuf text;
    char *command;     /* 工具块的命令文本 */
    char *call_id;     /* 历史加载时配对 function_call_output */
    char *out_path;
    int done;
    int viz_start;     /* 可视化行起始索引（由 rebuild 更新） */
    int viz_count;
} Block;

typedef struct {
    char *text;   /* 纯文本（用于搜索/宽度） */
    char *ansi;   /* 非 NULL 时为预渲染的多段样式行，已按当前宽度折行 */
    Style style;
    int block;
} VLine;

typedef struct {
    char *title;
    char **opts;
    int nopts;
} QItem;

typedef struct {
    int active;
    int start_pending;
    int nqs;
    int idx;
    int sel;
    QItem qs[3];
    Json *answers;
    char *result;
} QState;

typedef enum {
    K_NONE = 0,
    K_CHAR,
    K_ENTER,
    K_NEWLINE,
    K_ESC,
    K_TAB,
    K_BTAB,
    K_BACKSPACE,
    K_DELETE,
    K_UP,
    K_DOWN,
    K_LEFT,
    K_RIGHT,
    K_HOME,
    K_END,
    K_PGUP,
    K_PGDN,
    K_CTRL,
    K_ALT,
    K_ALT_UP,
    K_ALT_DOWN,
    K_CTRL_LEFT,
    K_CTRL_RIGHT,
    K_PASTE,
    K_ALT_ENTER,
    K_MOUSE
} KeyKind;

typedef struct {
    KeyKind kind;
    char ch[8];
    char *paste;
    int mouse_b;
    int mouse_x;
    int mouse_y;
    int mouse_release;
    int wheel;        /* >0 向上滚，<0 向下滚 */
} Key;

typedef struct {
    int valid;
    KeyKind kind;
    char ch;
    int ctrl, alt, shift, super;
} KeySpec;

typedef struct {
    char *action;
    int overridden;
    KeySpec *keys;
    int nkeys;
} BindAction;

typedef struct {
    int active;
    const char *title;
    char **labels;
    char **values;
    int total;
    int *matches;
    int nmatch;
    char *query;
    int sel;
} PickState;

typedef struct {
    int active;
    char *title;
    char **lines;
    int count;
} ModalState;

typedef struct {
    int active;
    char *query;
    int sel;
    int *matches;
    int nmatch;
} SettingsMenu;

typedef struct {
    int active;
    int dismissed;
    int sel;
    char **labels;
    char **values;
    int count;
    size_t token_start;
    size_t token_end;
    int token_is_file;
    int token_quoted;
} Compl;

typedef struct {
    long last_context_tokens;
    long input_tokens, cached_tokens, output_tokens;
    long model_calls, tool_calls, bash_calls, turn;
    double cost_usd;
    int cost_known;
} Stats;

typedef struct Tui Tui;
static void render_frame(Tui *t);
static Key tui_read_key(Tui *t, int timeout_ms);
static void tui_apply_theme(Tui *t);
static void find_preview(Tui *t, char *out, size_t cap);
static char *tui_follow_up_pop_first(Tui *t);
static void tui_follow_up_clear(Tui *t);
static void tui_start_turn(Tui *t, const char *text, char **images, int nimages);
static void tui_start_turn_ex(Tui *t, const char *text, char **images, int nimages, int mode);
static void tui_banner(Tui *t);
static void tui_load_history_blocks(Tui *t);
static void tui_install_callbacks(Tui *t);
static void tui_load_settings(Tui *t);
static void tui_keybindings_free(Tui *t);
static void tui_keybindings_load(Tui *t);

typedef struct Tui {
    Agent *a;
    /* 终端 */
    int rows, cols;
    struct termios oldt;
    int raw_active;
    int alt_active;
    int color;
    char theme[16];        /* dark / light / auto */
    char effective_theme[16];
    Palette pal;
    /* 状态（worker 与主线程共享的加 mu） */
    pthread_mutex_t mu;
    pthread_cond_t qcond;
    Block *blocks;
    int nblocks, cap;
    int live_assistant, live_thinking;
    VLine *vlines;
    int nvlines, vcap;
    int dirty;
    int expand_outputs;
    int scroll_from_bottom;
    int max_scroll;
    int last_conv_h;
    Stats stats;
    int turn_running;      /* worker 线程运行中 */
    int worker_done;       /* worker 已结束等待 join */
    int worker_started;    /* pthread 有效 */
    pthread_t worker;
    char *turn_status;
    char *turn_summary;
    /* 当前阶段/工具（用于状态栏与计时） */
    char phase[64];
    char running_tool[256];
    double phase_started;
    double turn_started;
    int queued_steers;
    QState qq;
    char *qq_saved_input;
    size_t qq_saved_cursor;
    /* 主线程独占的 UI 状态 */
    StrBuf input;
    size_t cursor;
    char show_thinking[16]; /* titles / full / off */
    Compl compl;
    PickState pick;
    ModalState modal;
    SettingsMenu settings;
    /* 历史 */
    char **hist;
    int nhist, hcap;
    int hist_pos;
    char *hist_saved;
    /* 搜索 */
    int search_hist_active;
    StrBuf search_query;
    char *search_orig;
    size_t search_orig_cursor;
    int find_active;
    StrBuf find_query;
    /* 外部唤醒管道与窗口缩放 */
    int wake_pipe[2];
    volatile sig_atomic_t resized;
    int ctrl_x_pending;
    int quit_armed;
    int exit_requested;
    char *initial_message;
    char *session_id;
    char *session_branch;
    /* 差分渲染 */
    char **prev_rows;
    int prev_n;
    int force_redraw;
    /* 终端能力/设置 */
    int wheel_lines;
    int mouse_enabled;
    int bg_known;
    int bg_light;
    /* 查找面板 */
    int *find_hits;
    int find_count, find_cap;
    int find_sel;
    /* 覆盖层点击区域 */
    int ov_top, ov_start, ov_rows;
    /* follow-up 队列（TUI 维护；steer 队列在 Agent） */
    char **follow_ups;
    int n_follow_ups, cap_follow_ups;
    int turn_kind;             /* 0 普通回合，1 手动压缩 */
    BindAction *binds;
    int nbinds;
} Tui;

static volatile sig_atomic_t g_tui_resize = 0;

static void tui_on_winch(int sig) {
    (void)sig;
    g_tui_resize = 1;
}

/* ------------------------------------------------------------------ 基础工具 */

static void tui_wake(Tui *t) {
    if (!t || t->wake_pipe[1] < 0) return;
    char b = 1;
    ssize_t n = write(t->wake_pipe[1], &b, 1);
    (void)n;
}

static size_t utf8_prev_cp(const char *s, size_t pos) {
    if (pos == 0) return 0;
    pos--;
    while (pos > 0 && ((unsigned char)s[pos] & 0xC0) == 0x80) pos--;
    return pos;
}

static size_t utf8_next_cp(const char *s, size_t len, size_t pos) {
    if (pos >= len) return len;
    pos++;
    while (pos < len && ((unsigned char)s[pos] & 0xC0) == 0x80) pos++;
    return pos;
}

/* 解码 UTF-8 码点，返回字节数；非法字节按单字节 U+FFFD 处理。 */
static int utf8_decode(const char *s, size_t len, unsigned *cp) {
    if (len == 0) { *cp = 0; return 0; }
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) { *cp = c; return 1; }
    int need = 0;
    unsigned v = 0;
    if ((c & 0xE0) == 0xC0) { need = 1; v = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { need = 2; v = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { need = 3; v = c & 0x07; }
    else { *cp = 0xFFFD; return 1; }
    if ((size_t)need >= len) { *cp = 0xFFFD; return 1; }
    for (int i = 1; i <= need; i++) {
        unsigned char cc = (unsigned char)s[i];
        if ((cc & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        v = (v << 6) | (cc & 0x3F);
    }
    *cp = v;
    return need + 1;
}

static int cp_width(unsigned cp) {
    if (cp == 0) return 0;
    if (cp < 32 || (cp >= 0x7f && cp < 0xa0)) return 0;
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE20 && cp <= 0xFE2F) || cp == 0x200B)
        return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) || (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) || (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

static int text_width_n(const char *s, size_t n) {
    int w = 0;
    size_t i = 0;
    while (i < n) {
        unsigned cp;
        int k = utf8_decode(s + i, n - i, &cp);
        if (k <= 0) break;
        int cw = cp_width(cp);
        if (cp == '\t') cw = 4;
        w += cw;
        i += (size_t)k;
    }
    return w;
}

static int text_width(const char *s) {
    return s ? text_width_n(s, strlen(s)) : 0;
}

/* 取显示宽度不超过 maxw 的前缀字节数。 */
static size_t text_width_prefix(const char *s, int maxw) {
    if (!s || maxw <= 0) return 0;
    size_t n = strlen(s), i = 0;
    int w = 0;
    while (i < n) {
        unsigned cp;
        int k = utf8_decode(s + i, n - i, &cp);
        if (k <= 0) break;
        int cw = cp_width(cp);
        if (cp == '\t') cw = 4;
        if (w + cw > maxw) break;
        w += cw;
        i += (size_t)k;
    }
    return i;
}

static char *str_dup_n(const char *s, size_t n) {
    char *p = xmalloc(n + 1);
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static void sb_add_style(Tui *t, StrBuf *sb, Style st) {
    if (st < 0 || st >= ST_COUNT) st = ST_DEFAULT;
    if (t->color && t->pal.code[st][0]) sb_add(sb, t->pal.code[st]);
    else {
        /* 无颜色时仍保留少量结构属性 */
        if (st == ST_HEADER || st == ST_FOOTER || st == ST_SELECTED || st == ST_OPTION_SEL)
            sb_add(sb, "\033[7m");
        else if (st == ST_HEADING || st == ST_PROMPT || st == ST_ACCENT || st == ST_BOLD || st == ST_SYN_KEYWORD) sb_add(sb, "\033[1m");
        else if (st == ST_THINKING || st == ST_DIM || st == ST_TOOL_OUT || st == ST_RULE || st == ST_SYN_COMMENT) sb_add(sb, "\033[2m");
        else if (st == ST_ITALIC) sb_add(sb, "\033[3m");
        else if (st == ST_LINK) sb_add(sb, "\033[4m");
        else if (st == ST_SEARCH) sb_add(sb, "\033[7m");
    }
}

static void sb_add_styled(Tui *t, StrBuf *sb, Style st, const char *text) {
    sb_add_style(t, sb, st);
    if (text) sb_add(sb, text);
    sb_add(sb, t->pal.reset);
}

static void sb_add_styled_n(Tui *t, StrBuf *sb, Style st, const char *text, size_t n) {
    sb_add_style(t, sb, st);
    if (text && n) sb_addn(sb, text, n);
    sb_add(sb, "\033[0m");
}

/* ------------------------------------------------------------------ 调色板 */

static void palette_init(Tui *t) {
    memset(&t->pal, 0, sizeof(t->pal));
    t->pal.reset = "\033[0m";
    const char *noc = getenv("NO_COLOR");
    t->color = !(noc && *noc);
    int light = strcmp(t->effective_theme, "light") == 0;
    if (!t->color) return;
    const char *codes[ST_COUNT] = {0};
    if (light) {
        codes[ST_DEFAULT] = "";
        codes[ST_HEADER] = "\033[48;5;254;38;5;235;1m";
        codes[ST_FOOTER] = "\033[48;5;253;38;5;240m";
        codes[ST_USER] = "\033[38;5;25;1m";
        codes[ST_ASSISTANT] = "";
        codes[ST_THINKING] = "\033[38;5;243;3m";
        codes[ST_TOOL] = "\033[38;5;130;1m";
        codes[ST_TOOL_OUT] = "\033[38;5;240m";
        codes[ST_NOTICE] = "\033[38;5;24m";
        codes[ST_ERROR] = "\033[38;5;160;1m";
        codes[ST_RULE] = "\033[38;5;250m";
        codes[ST_CODE] = "\033[38;5;28m";
        codes[ST_HEADING] = "\033[38;5;90;1m";
        codes[ST_BULLET] = "\033[38;5;25m";
        codes[ST_DIM] = "\033[38;5;245m";
        codes[ST_PROMPT] = "\033[38;5;25;1m";
        codes[ST_SELECTED] = "\033[48;5;25;38;5;255m";
        codes[ST_QUESTION] = "\033[38;5;130;1m";
        codes[ST_OPTION] = "\033[38;5;237m";
        codes[ST_OPTION_SEL] = "\033[48;5;25;38;5;255m";
        codes[ST_COMMAND] = "\033[38;5;240m";
        codes[ST_ACCENT] = "\033[38;5;25;1m";
        codes[ST_BOLD] = "\033[38;5;235;1m";
        codes[ST_ITALIC] = "\033[38;5;240;3m";
        codes[ST_LINK] = "\033[38;5;25;4m";
        codes[ST_MD_CODE] = "\033[38;5;91m";
        codes[ST_SEARCH] = "\033[48;5;226;38;5;16;1m";
        codes[ST_SYN_KEYWORD] = "\033[38;5;25;1m";
        codes[ST_SYN_STRING] = "\033[38;5;130m";
        codes[ST_SYN_COMMENT] = "\033[38;5;245;3m";
        codes[ST_SYN_NUMBER] = "\033[38;5;28m";
        codes[ST_SYN_TYPE] = "\033[38;5;91m";
    } else {
        codes[ST_DEFAULT] = "";
        codes[ST_HEADER] = "\033[48;5;236;38;5;255;1m";
        codes[ST_FOOTER] = "\033[48;5;237;38;5;250m";
        codes[ST_USER] = "\033[38;5;81;1m";
        codes[ST_ASSISTANT] = "";
        codes[ST_THINKING] = "\033[38;5;245;3m";
        codes[ST_TOOL] = "\033[38;5;214;1m";
        codes[ST_TOOL_OUT] = "\033[38;5;245m";
        codes[ST_NOTICE] = "\033[38;5;79m";
        codes[ST_ERROR] = "\033[38;5;203;1m";
        codes[ST_RULE] = "\033[38;5;239m";
        codes[ST_CODE] = "\033[38;5;114m";
        codes[ST_HEADING] = "\033[38;5;213;1m";
        codes[ST_BULLET] = "\033[38;5;81m";
        codes[ST_DIM] = "\033[38;5;244m";
        codes[ST_PROMPT] = "\033[38;5;81;1m";
        codes[ST_SELECTED] = "\033[48;5;39;38;5;235m";
        codes[ST_QUESTION] = "\033[38;5;214;1m";
        codes[ST_OPTION] = "\033[38;5;250m";
        codes[ST_OPTION_SEL] = "\033[48;5;39;38;5;235m";
        codes[ST_COMMAND] = "\033[38;5;250m";
        codes[ST_ACCENT] = "\033[38;5;81;1m";
        codes[ST_BOLD] = "\033[38;5;255;1m";
        codes[ST_ITALIC] = "\033[38;5;250;3m";
        codes[ST_LINK] = "\033[38;5;75;4m";
        codes[ST_MD_CODE] = "\033[38;5;141m";
        codes[ST_SEARCH] = "\033[48;5;226;38;5;16;1m";
        codes[ST_SYN_KEYWORD] = "\033[38;5;75;1m";
        codes[ST_SYN_STRING] = "\033[38;5;185m";
        codes[ST_SYN_COMMENT] = "\033[38;5;245;3m";
        codes[ST_SYN_NUMBER] = "\033[38;5;114m";
        codes[ST_SYN_TYPE] = "\033[38;5;141m";
    }
    for (int i = 0; i < ST_COUNT; i++) {
        snprintf(t->pal.code[i], sizeof(t->pal.code[i]), "%s", codes[i] ? codes[i] : "");
    }
}

/* ------------------------------------------------------------------ 块与视觉行 */

static void block_free(Block *b) {
    sb_free(&b->text);
    free(b->command);
    free(b->call_id);
    free(b->out_path);
    memset(b, 0, sizeof(*b));
}

static void vlines_clear(Tui *t) {
    for (int i = 0; i < t->nvlines; i++) {
        free(t->vlines[i].text);
        free(t->vlines[i].ansi);
    }
    t->nvlines = 0;
}

static void vlines_push(Tui *t, const char *text, size_t n, Style style, int block) {
    if (t->nvlines == t->vcap) {
        t->vcap = t->vcap ? t->vcap * 2 : 256;
        t->vlines = xrealloc(t->vlines, (size_t)t->vcap * sizeof(VLine));
    }
    VLine *v = &t->vlines[t->nvlines++];
    v->text = str_dup_n(text ? text : "", n);
    v->ansi = NULL;
    v->style = style;
    v->block = block;
}

static void vlines_push_ansi(Tui *t, const char *plain, size_t plain_n,
                             const char *ansi, Style style, int block) {
    if (t->nvlines == t->vcap) {
        t->vcap = t->vcap ? t->vcap * 2 : 256;
        t->vlines = xrealloc(t->vlines, (size_t)t->vcap * sizeof(VLine));
    }
    VLine *v = &t->vlines[t->nvlines++];
    v->text = str_dup_n(plain ? plain : "", plain_n);
    v->ansi = ansi ? xstrdup(ansi) : NULL;
    v->style = style;
    v->block = block;
}

/* 按显示宽度把 prefix + text 折成多行；continuation 使用 cont_prefix。 */
static void emit_wrapped_block(Tui *t, const char *prefix, const char *cont_prefix,
                               const char *text, Style style, int width, int block) {
    if (width < 4) width = 4;
    int pw = text_width(prefix);
    int cpw = text_width(cont_prefix);
    const char *s = text ? text : "";
    int first = 1;
    /* 空文本也输出一行（前缀行） */
    do {
        const char *pfx = first ? prefix : cont_prefix;
        int avail = width - (first ? pw : cpw);
        if (avail < 1) avail = 1;
        /* 找这一行的文本：最多 avail 列，且遇到换行结束 */
        const char *line_end = strchr(s, '\n');
        size_t seg_len = line_end ? (size_t)(line_end - s) : strlen(s);
        size_t take = text_width_prefix(s, avail);
        if (take > seg_len) take = seg_len;
        /* text_width_prefix 只按 maxw 截断，若 seg_len 更短则取全段 */
        if (!line_end && take < seg_len) {
            /* width truncation; take is correct */
        }
        int first_chars = 1;
        if (take == 0 && !*s) first_chars = 0;
        (void)first_chars;
        StrBuf row;
        sb_init(&row);
        sb_add(&row, pfx);
        sb_addn(&row, s, take);
        vlines_push(t, row.data ? row.data : "", row.len, style, block);
        sb_free(&row);
        if (!line_end) {
            const char *rest = s + take;
            if (*rest) {
                s = rest;
                first = 0;
                continue;
            }
            break;
        }
        s = line_end + 1;
        first = 0;
        if (!*s && line_end) { /* 末尾换行不再产生多余空行 */ }
    } while (*s || first);
}

/* ------------------------------------------------------------------ Markdown / 语法高亮 */

typedef struct {
    char *text;
    Style style;
} Span;

typedef struct {
    Span *items;
    int n, cap;
} Spans;

static void spans_push_n(Spans *sp, const char *text, size_t n, Style st) {
    if (!text || n == 0) return;
    if (sp->n > 0 && sp->items[sp->n - 1].style == st) {
        size_t old = strlen(sp->items[sp->n - 1].text);
        char *merged = xrealloc(sp->items[sp->n - 1].text, old + n + 1);
        memcpy(merged + old, text, n);
        merged[old + n] = '\0';
        sp->items[sp->n - 1].text = merged;
        return;
    }
    if (sp->n == sp->cap) {
        sp->cap = sp->cap ? sp->cap * 2 : 8;
        sp->items = xrealloc(sp->items, (size_t)sp->cap * sizeof(Span));
    }
    sp->items[sp->n].text = str_dup_n(text, n);
    sp->items[sp->n].style = st;
    sp->n++;
}

static void spans_add(Spans *sp, const char *text, Style st) {
    if (text && *text) spans_push_n(sp, text, strlen(text), st);
}

static void spans_free(Spans *sp) {
    for (int i = 0; i < sp->n; i++) free(sp->items[i].text);
    free(sp->items);
    memset(sp, 0, sizeof(*sp));
}

/* 把带样式的片段按显示宽度折行，并生成纯文本 + ANSI 两种形式。 */
static void emit_spans(Tui *t, const char *prefix, const char *cont_prefix, Style prefix_style,
                       const Spans *sp, Style base_style, int width, int block) {
    if (width < 4) width = 4;
    StrBuf plain, ansi;
    sb_init(&plain);
    sb_init(&ansi);
    int row_width = 0;
    Style last_style = (Style)-1;
    int first_row = 1;
    const char *cur_prefix = prefix;
    int cur_prefix_w = 0;
    int have_content = 0;

    #define FLUSH_ROW() do { \
        if (last_style != ST_DEFAULT) sb_add(&ansi, "\033[0m"); \
        vlines_push_ansi(t, plain.data ? plain.data : "", plain.len, ansi.data ? ansi.data : "", base_style, block); \
        sb_reset(&plain); sb_reset(&ansi); \
        last_style = (Style)-1; cur_prefix_w = 0; have_content = 0; first_row = 0; \
    } while (0)

    #define BEGIN_ROW(pfx) do { \
        cur_prefix = (pfx); \
        if (cur_prefix && *cur_prefix) { \
            sb_add_style(t, &ansi, prefix_style); \
            sb_add(&ansi, cur_prefix); \
            sb_add(&ansi, "\033[0m"); \
            last_style = ST_DEFAULT; \
            sb_add(&plain, cur_prefix); \
            cur_prefix_w = text_width(cur_prefix); \
        } else { \
            cur_prefix_w = 0; \
        } \
        row_width = cur_prefix_w; \
    } while (0)

    BEGIN_ROW(first_row ? prefix : cont_prefix);
    int any_span = 0;
    for (int si = 0; si < sp->n; si++) {
        const char *txt = sp->items[si].text;
        Style st = sp->items[si].style;
        size_t len = strlen(txt), pos = 0;
        while (pos < len) {
            unsigned cp;
            int kb = utf8_decode(txt + pos, len - pos, &cp);
            if (kb <= 0) break;
            int cw = cp_width(cp);
            if (cp == '\t') cw = 4;
            int avail = width - row_width;
            if (cw > avail && row_width > cur_prefix_w) {
                FLUSH_ROW();
                BEGIN_ROW(cont_prefix);
            }
            if (st != last_style) {
                sb_add(&ansi, "\033[0m");
                sb_add_style(t, &ansi, st);
                last_style = st;
            }
            sb_addn(&ansi, txt + pos, (size_t)kb);
            if (cp == '\t') {
                sb_add(&plain, "    ");
            } else {
                sb_addn(&plain, txt + pos, (size_t)kb);
            }
            row_width += cw;
            pos += (size_t)kb;
            have_content = 1;
            any_span = 1;
        }
    }
    if (first_row || have_content || sp->n == 0) {
        if (last_style != ST_DEFAULT) sb_add(&ansi, "\033[0m");
        vlines_push_ansi(t, plain.data ? plain.data : "", plain.len,
                         ansi.data ? ansi.data : "", base_style, block);
    } else if (!first_row && !have_content) {
        /* 保留末尾空行 */
        vlines_push_ansi(t, plain.data ? plain.data : "", plain.len,
                         ansi.data ? ansi.data : "", base_style, block);
    }
    (void)any_span;
    sb_free(&plain);
    sb_free(&ansi);
    #undef FLUSH_ROW
    #undef BEGIN_ROW
}

/* 解析行内 Markdown：粗体、斜体、代码与链接。 */
static void md_parse_inline(const char *line, Style base, Spans *out) {
    StrBuf cur;
    sb_init(&cur);
    Style cur_style = base;
    int bold = 0, italic = 0, code = 0;
    #define MK_STYLE() (code ? ST_MD_CODE : (bold ? ST_BOLD : (italic ? ST_ITALIC : base)))
    #define FLUSH_INLINE() do { \
        if (cur.len) { spans_push_n(out, cur.data, cur.len, cur_style); sb_reset(&cur); } \
    } while (0)
    for (const char *p = line; p && *p; ) {
        if (code) {
            if (*p == '`') {
                FLUSH_INLINE();
                code = 0;
                cur_style = MK_STYLE();
                p++;
            } else {
                sb_addch(&cur, *p++);
            }
            continue;
        }
        if (*p == '\\' && p[1]) {
            sb_addch(&cur, *p);
            sb_addch(&cur, p[1]);
            p += 2;
            continue;
        }
        if (p[0] == '*' && p[1] == '*') {
            FLUSH_INLINE();
            bold = !bold;
            cur_style = MK_STYLE();
            p += 2;
            continue;
        }
        if (*p == '`') {
            FLUSH_INLINE();
            code = 1;
            cur_style = MK_STYLE();
            p++;
            continue;
        }
        if ((*p == '*' || *p == '_') && p[1] && !isspace((unsigned char)p[1])) {
            FLUSH_INLINE();
            italic = !italic;
            cur_style = MK_STYLE();
            p++;
            continue;
        }
        if (*p == '[') {
            const char *rb = strchr(p + 1, ']');
            if (rb && rb[1] == '(') {
                const char *rp = strchr(rb + 2, ')');
                if (rp) {
                    FLUSH_INLINE();
                    spans_push_n(out, p + 1, (size_t)(rb - (p + 1)), ST_LINK);
                    const char *url = rb + 2;
                    size_t ul = (size_t)(rp - url);
                    if (ul > 0) {
                        spans_push_n(out, " (", 2, ST_DIM);
                        spans_push_n(out, url, ul, ST_DIM);
                        spans_push_n(out, ")", 1, ST_DIM);
                    }
                    p = rp + 1;
                    continue;
                }
            }
        }
        sb_addch(&cur, *p++);
    }
    FLUSH_INLINE();
    sb_free(&cur);
    #undef FLUSH_INLINE
    #undef MK_STYLE
}

static int syntax_word_in(const char *list, const char *w, size_t len) {
    if (!list || !w || len == 0) return 0;
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == '\n') p++;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\n') p++;
        if ((size_t)(p - start) == len && strncmp(start, w, len) == 0) return 1;
        if (!*p) break;
    }
    return 0;
}

static const char *SYN_KEYWORDS =
    "if else elif for while loop match case return break continue fn def function lambda class struct enum impl trait "
    "import from export package module using namespace type interface const let var mut static public private protected "
    "new delete this self super extends implements async await yield try catch except finally throw raise switch default "
    "goto sizeof typeof instanceof in of as is not and or xor with do then end begin local global final abstract override "
    "volatile extern register auto void true false null nullptr nil none True False None require include select insert "
    "update delete create alter drop table where join group order by limit into values set";
static const char *SYN_TYPES =
    "int long short char float double bool boolean void unsigned signed size_t string str list dict tuple set map vector "
    "array byte bytes object any unknown i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 usize isize String Vec Option Result "
    "Array Promise Date Error Exception";

static const char *syntax_lang(const char *lang) {
    if (!lang) return "";
    while (*lang == ' ') lang++;
    if (!*lang) return "";
    if (starts_with(lang, "py")) return "python";
    if (starts_with(lang, "js") || starts_with(lang, "javascript")) return "javascript";
    if (starts_with(lang, "ts") || starts_with(lang, "typescript")) return "javascript";
    if (starts_with(lang, "sh") || starts_with(lang, "bash") || starts_with(lang, "zsh")) return "bash";
    if (starts_with(lang, "c++") || starts_with(lang, "cpp") || strcmp(lang, "c") == 0 || strcmp(lang, "h") == 0) return "c";
    if (starts_with(lang, "json")) return "json";
    if (starts_with(lang, "rust") || strcmp(lang, "rs") == 0) return "rust";
    if (starts_with(lang, "go")) return "go";
    if (starts_with(lang, "java")) return "java";
    if (starts_with(lang, "ruby") || strcmp(lang, "rb") == 0) return "ruby";
    if (starts_with(lang, "yaml") || starts_with(lang, "yml")) return "yaml";
    if (starts_with(lang, "toml")) return "toml";
    if (starts_with(lang, "sql")) return "sql";
    if (starts_with(lang, "html") || starts_with(lang, "xml")) return "html";
    if (starts_with(lang, "css")) return "css";
    return "";
}

static int syntax_hash_comment(const char *lang) {
    const char *langs[] = {"python", "bash", "ruby", "yaml", "toml", "perl", "r", "elixir", NULL};
    for (int i = 0; langs[i]; i++) if (strcmp(lang, langs[i]) == 0) return 1;
    return 0;
}

static int syntax_dash_comment(const char *lang) {
    return strcmp(lang, "sql") == 0 || strcmp(lang, "lua") == 0 || strcmp(lang, "haskell") == 0;
}

static void syntax_tokenize(const char *line, const char *lang, Spans *out, Style base) {
    const char *l = syntax_lang(lang);
    size_t len = strlen(line);
    size_t i = 0;
    int hash_c = syntax_hash_comment(l);
    int dash_c = syntax_dash_comment(l);
    while (i < len) {
        char c = line[i];
        if (hash_c && c == '#') {
            spans_push_n(out, line + i, len - i, ST_SYN_COMMENT);
            break;
        }
        if (dash_c && c == '-' && line[i + 1] == '-') {
            spans_push_n(out, line + i, len - i, ST_SYN_COMMENT);
            break;
        }
        if (c == '/' && line[i + 1] == '/') {
            spans_push_n(out, line + i, len - i, ST_SYN_COMMENT);
            break;
        }
        if (c == '/' && line[i + 1] == '*') {
            const char *end = strstr(line + i + 2, "*/");
            size_t n = end ? (size_t)(end + 2 - (line + i)) : len - i;
            spans_push_n(out, line + i, n, ST_SYN_COMMENT);
            i += n;
            continue;
        }
        if (c == '"' || c == '\'' || c == '`') {
            char q = c;
            size_t j = i + 1;
            while (j < len) {
                if (line[j] == '\\' && j + 1 < len) { j += 2; continue; }
                if (line[j] == q) { j++; break; }
                j++;
            }
            spans_push_n(out, line + i, j - i, ST_SYN_STRING);
            i = j;
            continue;
        }
        if (isdigit((unsigned char)c) && (i == 0 || !isalnum((unsigned char)line[i - 1]))) {
            size_t j = i + 1;
            while (j < len && (isalnum((unsigned char)line[j]) || line[j] == '.' || line[j] == '_')) j++;
            spans_push_n(out, line + i, j - i, ST_SYN_NUMBER);
            i = j;
            continue;
        }
        if (isalpha((unsigned char)c) || c == '_') {
            size_t j = i + 1;
            while (j < len && (isalnum((unsigned char)line[j]) || line[j] == '_')) j++;
            size_t wl = j - i;
            const char *w = line + i;
            if (syntax_word_in(SYN_TYPES, w, wl) || (wl > 0 && isupper((unsigned char)w[0]) && wl < 24)) {
                spans_push_n(out, w, wl, ST_SYN_TYPE);
            } else if (syntax_word_in(SYN_KEYWORDS, w, wl)) {
                spans_push_n(out, w, wl, ST_SYN_KEYWORD);
            } else {
                size_t k = j;
                while (k < len && isspace((unsigned char)line[k])) k++;
                if (k < len && line[k] == '(') spans_push_n(out, w, wl, ST_ACCENT);
                else spans_push_n(out, w, wl, base);
            }
            i = j;
            continue;
        }
        if (isspace((unsigned char)c)) {
            size_t j = i + 1;
            while (j < len && isspace((unsigned char)line[j])) j++;
            spans_push_n(out, line + i, j - i, base);
            i = j;
        } else {
            spans_push_n(out, line + i, 1, base);
            i++;
        }
    }
}

/* 表格辅助 */
static int md_has_pipe(const char *line) {
    return line && strchr(line, '|') != NULL;
}

static int md_is_table_delim(const char *line) {
    if (!line || !*line) return 0;
    const char *p = line;
    while (*p) {
        if (*p == '|' || *p == '-' || *p == ':' || *p == ' ' || *p == '\t') p++;
        else return 0;
    }
    return strchr(line, '-') != NULL;
}

static char **md_split_cells(const char *line, int *count_out) {
    int cap = 8, n = 0;
    char **cells = xmalloc((size_t)cap * sizeof(char *));
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '|') p++;
    StrBuf cur;
    sb_init(&cur);
    int in_escape = 0;
    for (;; p++) {
        char c = *p;
        if (c == '\\' && !in_escape && p[1]) { in_escape = 1; continue; }
        if ((c == '|' || c == '\0') && !in_escape) {
            const char *s = cur.data ? cur.data : "";
            while (*s == ' ' || *s == '\t') s++;
            size_t l = strlen(s);
            while (l > 0 && (s[l - 1] == ' ' || s[l - 1] == '\t')) l--;
            char *cell = str_dup_n(s, l);
            if (c == '\0' && cell[0] == '\0' && n > 0) { free(cell); break; }
            if (n == cap) { cap *= 2; cells = xrealloc(cells, (size_t)cap * sizeof(char *)); }
            cells[n++] = cell;
            sb_reset(&cur);
            if (c == '\0') break;
            continue;
        }
        if (in_escape) { sb_addch(&cur, c); in_escape = 0; continue; }
        sb_addch(&cur, c);
    }
    sb_free(&cur);
    *count_out = n;
    return cells;
}

static void md_free_cells(char **cells, int n) {
    for (int i = 0; i < n; i++) free(cells[i]);
    free(cells);
}

static void emit_table(Tui *t, char ***rows_in, int *row_counts, int nrows, int width, int block_idx) {
    int cols = 0;
    for (int i = 0; i < nrows; i++) if (row_counts[i] > cols) cols = row_counts[i];
    if (cols <= 0) { emit_wrapped_block(t, "", "", "", ST_DEFAULT, width, block_idx); return; }
    if (cols > 8) cols = 8;
    char ***clean = xcalloc((size_t)nrows, sizeof(char **));
    int *cw = xcalloc((size_t)cols, sizeof(int));
    for (int r = 0; r < nrows; r++) {
        clean[r] = xcalloc((size_t)cols, sizeof(char *));
        for (int c = 0; c < cols; c++) {
            const char *raw = c < row_counts[r] ? rows_in[r][c] : "";
            /* 去行内 markdown 标记 */
            StrBuf sb;
            sb_init(&sb);
            for (const char *p = raw; *p; ) {
                if (p[0] == '*' && p[1] == '*') { p += 2; continue; }
                if (*p == '`') { p++; continue; }
                if (p[0] == '[') {
                    const char *rb = strchr(p + 1, ']');
                    if (rb && rb[1] == '(') {
                        const char *rp = strchr(rb + 2, ')');
                        if (rp) { sb_addn(&sb, p + 1, (size_t)(rb - (p + 1))); p = rp + 1; continue; }
                    }
                }
                sb_addch(&sb, *p++);
            }
            clean[r][c] = sb_detach(&sb);
            int w = text_width(clean[r][c]);
            if (w > cw[c]) cw[c] = w;
            if (cw[c] < 3) cw[c] = 3;
        }
    }
    int max_sum = width - 3 * cols - 1;
    if (max_sum < cols) max_sum = cols;
    int sum = 0;
    for (int c = 0; c < cols; c++) sum += cw[c];
    while (sum > max_sum) {
        int big = 0;
        for (int c = 1; c < cols; c++) if (cw[c] > cw[big]) big = c;
        if (cw[big] <= 3) break;
        cw[big]--;
        sum--;
    }
    /* 渲染每一行 */
    for (int r = 0; r < nrows; r++) {
        if (r == 1) {
            StrBuf plain, ansi;
            sb_init(&plain); sb_init(&ansi);
            sb_add(&plain, "├");
            sb_add_style(t, &ansi, ST_RULE); sb_add(&ansi, "├");
            for (int c = 0; c < cols; c++) {
                for (int k = 0; k < cw[c] + 2; k++) { sb_add(&plain, "─"); sb_add(&ansi, "─"); }
                const char *j = c + 1 < cols ? "┼" : "┤";
                sb_add(&plain, j); sb_add(&ansi, j);
            }
            sb_add(&ansi, "\033[0m");
            vlines_push_ansi(t, plain.data, plain.len, ansi.data, ST_RULE, block_idx);
            sb_free(&plain); sb_free(&ansi);
        } else {
            StrBuf plain, ansi;
            sb_init(&plain); sb_init(&ansi);
            sb_add(&plain, "│"); sb_add_style(t, &ansi, ST_RULE); sb_add(&ansi, "│");
            for (int c = 0; c < cols; c++) {
                sb_addch(&plain, ' '); sb_addch(&ansi, ' ');
                const char *cell = clean[r][c];
                size_t take = text_width_prefix(cell, cw[c]);
                int w = text_width_n(cell, take);
                sb_addn(&plain, cell, take);
                Style cst = (r == 0) ? ST_HEADING : ST_ASSISTANT;
                sb_add_style(t, &ansi, cst);
                sb_addn(&ansi, cell, take);
                sb_add(&ansi, "\033[0m");
                if (w > cw[c]) w = cw[c];
                for (int k = w; k < cw[c]; k++) { sb_addch(&plain, ' '); sb_addch(&ansi, ' '); }
                sb_addch(&plain, ' '); sb_addch(&ansi, ' ');
                const char *j = c + 1 < cols ? "│" : "│";
                sb_add(&plain, j); sb_add_style(t, &ansi, ST_RULE); sb_add(&ansi, j);
            }
            sb_add(&ansi, "\033[0m");
            vlines_push_ansi(t, plain.data, plain.len, ansi.data, (r == 0) ? ST_HEADING : ST_ASSISTANT, block_idx);
            sb_free(&plain); sb_free(&ansi);
        }
    }
    for (int r = 0; r < nrows; r++) {
        for (int c = 0; c < cols; c++) free(clean[r][c]);
        free(clean[r]);
    }
    free(clean);
    free(cw);
}

static void emit_code_line(Tui *t, const char *line, const char *lang, int width, int block_idx) {
    Spans sp;
    memset(&sp, 0, sizeof(sp));
    if (syntax_lang(lang)[0] == '\0') spans_add(&sp, line && *line ? line : "", ST_CODE);
    else syntax_tokenize(line ? line : "", lang, &sp, ST_CODE);
    if (sp.n == 0) spans_add(&sp, "", ST_CODE);
    int barw = text_width("  │ ");
    (void)barw;
    if (sp.n == 1 && sp.items[0].text[0] == '\0') {
        /* 空代码行 */
        vlines_push_ansi(t, "  │ ", 4, NULL, ST_CODE, block_idx);
    } else {
        emit_spans(t, "  │ ", "  │ ", ST_DIM, &sp, ST_CODE, width, block_idx);
    }
    spans_free(&sp);
}

static void emit_markdown_block(Tui *t, const char *text, int width, int block_idx) {
    if (!text) return;
    /* 拆行 */
    int cap = 32, n = 0;
    char **lines = xmalloc((size_t)cap * sizeof(char *));
    const char *p = text;
    while (1) {
        const char *nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        if (n == cap) { cap *= 2; lines = xrealloc(lines, (size_t)cap * sizeof(char *)); }
        lines[n++] = str_dup_n(p, l);
        if (!nl) break;
        p = nl + 1;
    }
    int in_code = 0;
    char lang[64] = "";
    int any = 0;
    for (int i = 0; i < n; i++) {
        char *line = lines[i];
        if (strncmp(line, "```", 3) == 0) {
            in_code = !in_code;
            if (in_code) {
                snprintf(lang, sizeof(lang), "%s", line + 3);
                char *l = lang;
                while (*l == ' ') l++;
                memmove(lang, l, strlen(l) + 1);
                for (char *q = lang + strlen(lang); q > lang && (q[-1] == ' ' || q[-1] == '\r'); q--) q[-1] = '\0';
            } else lang[0] = '\0';
            if (!in_code) any = 1;
            continue;
        }
        if (in_code) {
            emit_code_line(t, line, lang, width, block_idx);
            any = 1;
            continue;
        }
        /* 表格：当前行含 | 且下一行是分隔行 */
        if (md_has_pipe(line) && i + 1 < n && md_is_table_delim(lines[i + 1])) {
            int tcap = 16, tn = 0;
            char ***rows = xmalloc((size_t)tcap * sizeof(char **));
            int *rcounts = xmalloc((size_t)tcap * sizeof(int));
            int colspan = 0;
            char **hc = md_split_cells(line, &colspan);
            rows[tn] = hc; rcounts[tn] = colspan; tn++;
            i++; /* 分隔行保留为占位行，emit_table 会把第 1 行渲染为表格分隔线 */
            if (i < n) {
                int dc = 0;
                rows[tn] = md_split_cells(lines[i], &dc);
                rcounts[tn] = dc;
                tn++;
            }
            while (i + 1 < n && md_has_pipe(lines[i + 1])) {
                i++;
                int cc = 0;
                char **cs = md_split_cells(lines[i], &cc);
                if (tn == tcap) {
                    tcap *= 2;
                    rows = xrealloc(rows, (size_t)tcap * sizeof(char **));
                    rcounts = xrealloc(rcounts, (size_t)tcap * sizeof(int));
                }
                rows[tn] = cs; rcounts[tn] = cc; tn++;
            }
            emit_table(t, rows, rcounts, tn, width, block_idx);
            for (int r = 0; r < tn; r++) md_free_cells(rows[r], rcounts[r]);
            free(rows); free(rcounts);
            any = 1;
            continue;
        }
        if (line[0] == '\0') {
            vlines_push(t, "", 0, ST_DEFAULT, block_idx);
            any = 1;
            continue;
        }
        if (line[0] == '#') {
            char *h = line;
            while (*h == '#') h++;
            while (*h == ' ') h++;
            Spans sp;
            memset(&sp, 0, sizeof(sp));
            md_parse_inline(h, ST_HEADING, &sp);
            if (sp.n == 0) spans_add(&sp, "", ST_HEADING);
            emit_spans(t, "", "", ST_HEADING, &sp, ST_HEADING, width, block_idx);
            spans_free(&sp);
            any = 1;
            continue;
        }
        if ((line[0] == '-' || line[0] == '*' || line[0] == '+') && line[1] == ' ') {
            Spans sp;
            memset(&sp, 0, sizeof(sp));
            md_parse_inline(line + 2, ST_ASSISTANT, &sp);
            if (sp.n == 0) spans_add(&sp, "", ST_ASSISTANT);
            emit_spans(t, " • ", "   ", ST_BULLET, &sp, ST_ASSISTANT, width, block_idx);
            spans_free(&sp);
            any = 1;
            continue;
        }
        if (isdigit((unsigned char)line[0])) {
            char *dot = strchr(line, '.');
            if (dot && dot[1] == ' ' && dot - line <= 3) {
                size_t pre = (size_t)(dot - line + 2);
                char *prefix = str_dup_n(line, pre);
                Spans sp;
                memset(&sp, 0, sizeof(sp));
                md_parse_inline(line + pre, ST_ASSISTANT, &sp);
                if (sp.n == 0) spans_add(&sp, "", ST_ASSISTANT);
                emit_spans(t, prefix, "   ", ST_BULLET, &sp, ST_ASSISTANT, width, block_idx);
                spans_free(&sp);
                free(prefix);
                any = 1;
                continue;
            }
        }
        if (line[0] == '>') {
            const char *q = line + 1;
            while (*q == ' ') q++;
            Spans sp;
            memset(&sp, 0, sizeof(sp));
            md_parse_inline(q, ST_DIM, &sp);
            if (sp.n == 0) spans_add(&sp, "", ST_DIM);
            emit_spans(t, " │ ", " │ ", ST_RULE, &sp, ST_DIM, width, block_idx);
            spans_free(&sp);
            any = 1;
            continue;
        }
        if ((strncmp(line, "---", 3) == 0 && line[3] == '\0') ||
            (strncmp(line, "***", 3) == 0 && line[3] == '\0') ||
            (strncmp(line, "___", 3) == 0 && line[3] == '\0')) {
            char rule[256];
            int rn = width > 200 ? 200 : width;
            for (int k = 0; k < rn; k++) rule[k] = '-';
            rule[rn] = '\0';
            vlines_push(t, rule, (size_t)rn, ST_RULE, block_idx);
            any = 1;
            continue;
        }
        Spans sp;
        memset(&sp, 0, sizeof(sp));
        md_parse_inline(line, ST_ASSISTANT, &sp);
        if (sp.n == 0) spans_add(&sp, "", ST_ASSISTANT);
        emit_spans(t, "", "", ST_ASSISTANT, &sp, ST_ASSISTANT, width, block_idx);
        spans_free(&sp);
        any = 1;
    }
    if (!any) vlines_push(t, "", 0, ST_DEFAULT, block_idx);
    for (int i = 0; i < n; i++) free(lines[i]);
    free(lines);
}

static void emit_tool_block(Tui *t, Block *b, int width, int idx) {
    char *cmd = b->command ? b->command : "";
    char *cmd_clean = xstrdup(cmd);
    /* 命令只显示第一行加省略；完整命令已存日志 */
    char *nl = strchr(cmd_clean, '\n');
    if (nl) *nl = '\0';
    StrBuf line;
    sb_init(&line);
    sb_add(&line, "$ ");
    sb_add(&line, cmd_clean);
    emit_wrapped_block(t, "", "  ", line.data ? line.data : "", ST_TOOL, width, idx);
    sb_free(&line);
    free(cmd_clean);
    if (!b->done) {
        const char *live = b->text.data ? b->text.data : "";
        if (!*live) {
            vlines_push(t, "  running…", 10, ST_DIM, idx);
            return;
        }
        /* 展示最近几行实时输出 */
        char *copy = xstrdup(live);
        char *lines[512];
        int nl = 0;
        char *p = copy;
        while (p && *p) {
            char *n = strchr(p, '\n');
            if (n) *n = '\0';
            if (*p && nl < 512) lines[nl++] = p;
            if (!n) break;
            p = n + 1;
        }
        if (t->expand_outputs) {
            int maxl = nl > 200 ? 200 : nl;
            for (int i = 0; i < maxl; i++) emit_wrapped_block(t, "  ", "  ", lines[i], ST_TOOL_OUT, width, idx);
            if (nl > maxl) {
                char *more = xasprintf("  … %d more live line(s)", nl - maxl);
                vlines_push(t, more, strlen(more), ST_DIM, idx);
                free(more);
            }
        } else {
            int start = nl > 4 ? nl - 4 : 0;
            if (start > 0) {
                char *more = xasprintf("  … %d earlier live line(s) · Ctrl-O to expand", start);
                vlines_push(t, more, strlen(more), ST_DIM, idx);
                free(more);
            }
            for (int i = start; i < nl; i++) emit_wrapped_block(t, "  ", "  ", lines[i], ST_TOOL_OUT, width, idx);
        }
        free(copy);
        return;
    }
    const char *out = b->text.data ? b->text.data : "";
    if (!*out) return;
    /* 拆行统计（忽略末尾空行） */
    if (t->expand_outputs) {
        char *copy = xstrdup(out);
        char *p = copy;
        while (p && *p) {
            char *n = strchr(p, '\n');
            if (n) *n = '\0';
            emit_wrapped_block(t, "  ", "  ", p, ST_TOOL_OUT, width, idx);
            if (!n) break;
            p = n + 1;
        }
        free(copy);
        return;
    }
    /* 折叠预览：前 2 个内容行 + 最后状态行 */
    char *copy = xstrdup(out);
    char **lines = NULL;
    int nlines = 0, cap = 0;
    char *p = copy;
    while (p && *p) {
        char *n = strchr(p, '\n');
        if (n) *n = '\0';
        if (*p) {
            if (nlines == cap) { cap = cap ? cap * 2 : 16; lines = xrealloc(lines, (size_t)cap * sizeof(char *)); }
            lines[nlines++] = p;
        }
        if (!n) break;
        p = n + 1;
    }
    if (nlines <= 3) {
        for (int i = 0; i < nlines; i++) emit_wrapped_block(t, "  ", "  ", lines[i], ST_TOOL_OUT, width, idx);
    } else {
        emit_wrapped_block(t, "  ", "  ", lines[0], ST_TOOL_OUT, width, idx);
        emit_wrapped_block(t, "  ", "  ", lines[1], ST_TOOL_OUT, width, idx);
        char *more = xasprintf("  … %d more line(s) · Ctrl-O to expand", nlines - 3);
        vlines_push(t, more, strlen(more), ST_DIM, idx);
        free(more);
        emit_wrapped_block(t, "  ", "  ", lines[nlines - 1], ST_TOOL_OUT, width, idx);
    }
    free(lines);
    free(copy);
}

static void append_question_card(Tui *t, int width) {
    if (!t->qq.active || t->qq.result) return;
    QItem *q = &t->qq.qs[t->qq.idx];
    StrBuf title;
    sb_init(&title);
    sb_addf(&title, "Question %d/%d: %s", t->qq.idx + 1, t->qq.nqs, q->title ? q->title : "");
    emit_wrapped_block(t, " ? ", "   ", title.data ? title.data : "", ST_QUESTION, width, -1);
    sb_free(&title);
    for (int i = 0; i < q->nopts; i++) {
        StrBuf row;
        sb_init(&row);
        sb_addf(&row, "  %d) %s", i + 1, q->opts[i]);
        Style st = (i == t->qq.sel) ? ST_OPTION_SEL : ST_OPTION;
        emit_wrapped_block(t, "", "", row.data ? row.data : "", st, width, -1);
        sb_free(&row);
    }
    emit_wrapped_block(t, "", "", "  ↑/↓ 选择 · Enter 采纳 · 数字键选择 · Esc 跳过", ST_DIM, width, -1);
}

static void tui_rebuild_vlines(Tui *t) {
    int width = t->cols;
    if (width < 20) width = 20;
    vlines_clear(t);
    for (int i = 0; i < t->nblocks; i++) {
        Block *b = &t->blocks[i];
        int start = t->nvlines;
        switch (b->kind) {
            case BK_USER: {
                const char *txt = b->text.data ? b->text.data : "";
                emit_wrapped_block(t, "> ", "  ", txt, ST_USER, width, i);
                break;
            }
            case BK_ASSISTANT:
                emit_markdown_block(t, b->text.data ? b->text.data : "", width, i);
                break;
            case BK_THINKING:
                if (strcmp(t->show_thinking, "off") == 0) break;
                if (strcmp(t->show_thinking, "titles") == 0) {
                    const char *txt = b->text.data ? b->text.data : "";
                    const char *p = txt;
                    while (*p == '\n' || *p == ' ' || *p == '\t') p++;
                    const char *e = strchr(p, '\n');
                    size_t n = e ? (size_t)(e - p) : strlen(p);
                    char *clean = str_dup_n(p, n);
                    StrBuf row;
                    sb_init(&row);
                    sb_add(&row, "✻ Thinking");
                    if (n > 0) {
                        sb_add(&row, ": ");
                        sb_add(&row, clean);
                    }
                    emit_wrapped_block(t, "", "  ", row.data ? row.data : "", ST_THINKING, width, i);
                    sb_free(&row);
                    free(clean);
                } else {
                    char *copy = xstrdup(b->text.data ? b->text.data : "");
                    char *p = copy;
                    while (p && *p) {
                        char *n = strchr(p, '\n');
                        if (n) *n = '\0';
                        emit_wrapped_block(t, "✻ ", "  ", p, ST_THINKING, width, i);
                        if (!n) break;
                        p = n + 1;
                    }
                    free(copy);
                }
                break;
            case BK_TOOL:
                emit_tool_block(t, b, width, i);
                break;
            case BK_NOTICE:
            case BK_COMMAND:
                emit_wrapped_block(t, "  ", "  ", b->text.data ? b->text.data : "", ST_NOTICE, width, i);
                break;
            case BK_ERROR:
                emit_wrapped_block(t, "! ", "  ", b->text.data ? b->text.data : "", ST_ERROR, width, i);
                break;
        }
        b->viz_start = start;
        b->viz_count = t->nvlines - start;
    }
    if (t->qq.active && !t->qq.result) append_question_card(t, width);
    /* 对当前活动块（流式）更新 viz 范围（append_question_card 添加的 block=-1 忽略） */
    if (t->nblocks > 0) {
        int last = t->nblocks - 1;
        t->blocks[last].viz_count = t->nvlines - t->blocks[last].viz_start;
    }
    if (t->scroll_from_bottom < 0) t->scroll_from_bottom = 0;
    t->dirty = 0;
}


/* 计算输入区的折行布局：返回需要显示的总行数；同时给出光标所在的可视行/列。 */
typedef struct {
    char **rows;       /* 每行文本（不含提示符） */
    int *row_first;    /* 是否是显式首行（用于提示符宽度 2） */
    int n, cap;
} InputLayout;

static void il_free(InputLayout *il) {
    for (int i = 0; i < il->n; i++) free(il->rows[i]);
    free(il->rows);
    free(il->row_first);
    memset(il, 0, sizeof(*il));
}

static void il_push(InputLayout *il, const char *s, size_t n, int first) {
    if (il->n == il->cap) {
        il->cap = il->cap ? il->cap * 2 : 8;
        il->rows = xrealloc(il->rows, (size_t)il->cap * sizeof(char *));
        il->row_first = xrealloc(il->row_first, (size_t)il->cap * sizeof(int));
    }
    il->rows[il->n] = str_dup_n(s, n);
    il->row_first[il->n] = first;
    il->n++;
}

/* 生成输入布局；cursor_row/cursor_col_out 返回光标（0-based 可视行与列，列含提示符宽度）。 */
static void input_layout(const StrBuf *buf, size_t cursor, int width, InputLayout *il,
                         int *cursor_row, int *cursor_col) {
    memset(il, 0, sizeof(*il));
    int maxw = width - 2;
    if (maxw < 4) maxw = 4;
    const char *s = buf->data ? buf->data : "";
    size_t len = buf->len;
    size_t i = 0;
    int crow = 0, ccol = 2;
    if (cursor_row) *cursor_row = 0;
    if (cursor_col) *cursor_col = 2;
    /* 按显式换行拆分 */
    do {
        size_t start = i;
        while (i < len && s[i] != '\n') i++;
        size_t seg_start = start, seg_end = i;
        /* 若光标位于本显式行内（含行尾），先计算其所在折行 */
        int cur_in_seg = (cursor >= seg_start && (cursor <= seg_end));
        /* 逐折行 */
        while (seg_start <= seg_end) {
            size_t take = text_width_prefix(s + seg_start, maxw);
            if (take > seg_end - seg_start) take = seg_end - seg_start;
            if (take == 0 && seg_start < seg_end) take = utf8_next_cp(s, seg_end, seg_start) - seg_start;
            il_push(il, s + seg_start, take, seg_start == start);
            if (cur_in_seg && cursor >= seg_start && cursor <= seg_start + take) {
                crow = il->n - 1;
                ccol = 2 + text_width_n(s + seg_start, cursor - seg_start);
            }
            seg_start += take;
            if (seg_start >= seg_end) break;
        }
        if (i >= len) break;
        i++; /* 跳过换行 */
        if (i == len && cursor >= len) {
            /* 结尾换行后的新空行 */
        }
    } while (i <= len);
    if (cursor >= len) {
        if (il->n == 0) il_push(il, "", 0, 1);
        crow = il->n - 1;
        if (cursor > 0 && len > 0 && s[len - 1] == '\n') {
            ccol = 2;
        } else {
            const char *row = il->rows[il->n - 1];
            ccol = 2 + text_width(row);
        }
    }
    if (cursor_row) *cursor_row = crow;
    if (cursor_col) *cursor_col = ccol;
}

/* ------------------------------------------------------------------ 面板行缓冲 */

typedef struct {
    StrBuf content;
} Row;

static void row_clear(Tui *t, Row *r) {
    sb_reset(&r->content);
    (void)t;
}

static void row_add(Tui *t, Row *r, Style st, const char *text) {
    sb_add_styled(t, &r->content, st, text ? text : "");
}

static void row_add_n(Tui *t, Row *r, Style st, const char *text, size_t n) {
    sb_add_styled_n(t, &r->content, st, text ? text : "", n);
}

/* 在行内添加截断到 maxw 的文本（返回占用宽度）。 */


/* ------------------------------------------------------------------ 历史持久化 */

static char *tui_history_path(void) {
    char *home = sl_home();
    char *p = path_join(home, "tui_history");
    free(home);
    return p;
}

static char *hist_encode(const char *s) {
    StrBuf sb;
    sb_init(&sb);
    for (const char *p = s; p && *p; p++) {
        if (*p == '\\') sb_add(&sb, "\\\\");
        else if (*p == '\n') sb_add(&sb, "\\n");
        else if (*p == '\r') {}
        else sb_addch(&sb, *p);
    }
    return sb_detach(&sb);
}

static char *hist_decode(const char *s) {
    StrBuf sb;
    sb_init(&sb);
    for (const char *p = s; p && *p; p++) {
        if (*p == '\\' && p[1]) {
            if (p[1] == 'n') { sb_addch(&sb, '\n'); p++; continue; }
            if (p[1] == '\\') { sb_addch(&sb, '\\'); p++; continue; }
        }
        sb_addch(&sb, *p);
    }
    return sb_detach(&sb);
}

static void tui_hist_add(Tui *t, const char *line) {
    if (!line || !*line) return;
    if (t->nhist > 0 && strcmp(t->hist[t->nhist - 1], line) == 0) return;
    if (t->nhist == 200) {
        free(t->hist[0]);
        memmove(&t->hist[0], &t->hist[1], 199 * sizeof(char *));
        t->nhist--;
    }
    if (t->nhist == t->hcap) {
        t->hcap = t->hcap ? t->hcap * 2 : 64;
        t->hist = xrealloc(t->hist, (size_t)t->hcap * sizeof(char *));
    }
    t->hist[t->nhist++] = xstrdup(line);
    t->hist_pos = t->nhist;
    free(t->hist_saved);
    t->hist_saved = NULL;
    char *path = tui_history_path();
    FILE *f = fopen(path, "a");
    if (f) {
        char *enc = hist_encode(line);
        fputs(enc, f);
        fputc('\n', f);
        fclose(f);
        free(enc);
    }
    free(path);
}

static void tui_hist_load(Tui *t) {
    char *path = tui_history_path();
    FILE *f = fopen(path, "r");
    free(path);
    if (!f) return;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n == 0) continue;
        char *dec = hist_decode(line);
        if (t->nhist == t->hcap) {
            t->hcap = t->hcap ? t->hcap * 2 : 64;
            t->hist = xrealloc(t->hist, (size_t)t->hcap * sizeof(char *));
        }
        t->hist[t->nhist++] = dec;
        if (t->nhist >= 200) break;
    }
    free(line);
    fclose(f);
    t->hist_pos = t->nhist;
}

static void tui_hist_free(Tui *t) {
    for (int i = 0; i < t->nhist; i++) free(t->hist[i]);
    free(t->hist);
    free(t->hist_saved);
    t->hist = NULL;
    t->nhist = t->hcap = 0;
    t->hist_saved = NULL;
}

/* ------------------------------------------------------------------ 块操作 */

static int tui_add_block(Tui *t, BlockKind kind, const char *text) {
    if (t->nblocks == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 64;
        t->blocks = xrealloc(t->blocks, (size_t)t->cap * sizeof(Block));
    }
    int idx = t->nblocks++;
    Block *b = &t->blocks[idx];
    memset(b, 0, sizeof(*b));
    b->kind = kind;
    sb_init(&b->text);
    if (text) sb_add(&b->text, text);
    b->viz_start = 0;
    b->viz_count = 0;
    t->dirty = 1;
    return idx;
}

static void tui_append_block_text(Tui *t, int idx, const char *text) {
    if (idx < 0 || idx >= t->nblocks || !text) return;
    sb_add(&t->blocks[idx].text, text);
    t->dirty = 1;
}

static int find_open_tool(Tui *t) {
    for (int i = t->nblocks - 1; i >= 0; i--) {
        if (t->blocks[i].kind == BK_TOOL && !t->blocks[i].done && !t->blocks[i].call_id) return i;
    }
    return -1;
}

/* 从 transcript 载入历史：用户/助手文本、推理、工具调用/结果；跳过状态行。 */
static char *item_joined_text(const Json *it) {
    StrBuf sb;
    sb_init(&sb);
    if (!it || it->type != J_OBJ) return sb_detach(&sb);
    Json *content = j_get(it, "content");
    if (content && content->type == J_STR) {
        sb_add(&sb, content->u.str ? content->u.str : "");
    } else if (content && content->type == J_ARR) {
        for (size_t i = 0; i < j_len(content); i++) {
            Json *p = j_arr_get(content, i);
            const char *t = j_get_str(p, "type");
            if (p && p->type == J_OBJ && t &&
                (strcmp(t, "input_text") == 0 || strcmp(t, "output_text") == 0 || strcmp(t, "text") == 0)) {
                const char *s = j_get_str(p, "text");
                if (s) sb_add(&sb, s);
            }
        }
    }
    return sb_detach(&sb);
}

static void tui_load_history_blocks(Tui *t) {
    Agent *a = t->a;
    if (!a || !a->items) return;
    for (size_t i = 0; i < j_len(a->items); i++) {
        Json *it = j_arr_get(a->items, i);
        if (!it || it->type != J_OBJ) continue;
        const char *type = j_get_str(it, "type");
        if (!type) continue;
        if (strcmp(type, "message") == 0) {
            const char *role = j_get_str(it, "role");
            char *txt = item_joined_text(it);
            if (!txt[0]) { free(txt); continue; }
            if (role && strcmp(role, "user") == 0) {
                /* 去掉首条消息前的 <context> 块 */
                const char *body = session_strip_context_prefix(txt);
                tui_add_block(t, BK_USER, body);
            } else if (role && strcmp(role, "assistant") == 0) {
                tui_add_block(t, BK_ASSISTANT, txt);
            } else if (role && strcmp(role, "developer") == 0) {
                if (!starts_with(txt, "[harness] turn ")) {
                    /* 仅保留有意义的人机提示，如切换模型/中断 */
                    if (strstr(txt, "[harness] the person ") || strstr(txt, "interrupted") ||
                        strstr(txt, "transcript") || strstr(txt, "compaction")) {
                        tui_add_block(t, BK_NOTICE, txt);
                    }
                }
            }
            free(txt);
        } else if (strcmp(type, "reasoning") == 0) {
            char *txt = item_joined_text(it);
            if (!txt[0]) {
                /* 有些推理块把摘要放在 summary 数组 */
                Json *sum = j_get(it, "summary");
                StrBuf sb;
                sb_init(&sb);
                if (sum && sum->type == J_ARR) {
                    for (size_t k = 0; k < j_len(sum); k++) {
                        Json *p = j_arr_get(sum, k);
                        const char *s = j_get_str(p, "text");
                        if (s) sb_add(&sb, s);
                    }
                }
                free(txt);
                txt = sb_detach(&sb);
            }
            if (txt[0]) tui_add_block(t, BK_THINKING, txt);
            free(txt);
        } else if (strcmp(type, "function_call") == 0) {
            const char *name = j_get_str(it, "name");
            const char *cid = j_get_str(it, "call_id");
            if (!cid) cid = j_get_str(it, "id");
            if (name && strcmp(name, "bash") == 0) {
                const char *args_s = j_get_str(it, "arguments");
                char *cmd = NULL;
                Json *args = args_s ? j_parse(args_s, strlen(args_s), NULL) : NULL;
                if (args) {
                    const char *c = j_get_str(args, "command");
                    if (c) cmd = xstrdup(c);
                }
                if (!cmd) cmd = xstrdup(args_s ? args_s : "");
                int bi = tui_add_block(t, BK_TOOL, "");
                Block *b = &t->blocks[bi];
                b->command = cmd;
                b->call_id = cid ? xstrdup(cid) : NULL;
                b->done = 0;
            }
        } else if (strcmp(type, "function_call_output") == 0) {
            const char *cid = j_get_str(it, "call_id");
            const char *out = j_get_str(it, "output");
            /* 找到对应的工具块 */
            for (int k = t->nblocks - 1; k >= 0; k--) {
                Block *b = &t->blocks[k];
                if (b->kind == BK_TOOL && b->call_id && cid && strcmp(b->call_id, cid) == 0) {
                    sb_add(&b->text, out ? out : "");
                    b->done = 1;
                    break;
                }
            }
        }
    }
    t->dirty = 1;
}

static void tui_reload_from_transcript(Tui *t) {
    for (int i = 0; i < t->nblocks; i++) block_free(&t->blocks[i]);
    t->nblocks = 0;
    t->live_assistant = t->live_thinking = -1;
    tui_load_history_blocks(t);
    t->scroll_from_bottom = 0;
    t->dirty = 1;
}

/* ------------------------------------------------------------------ 统计格式化 */

static void stats_sync(Tui *t) {
    Agent *a = t->a;
    Json *m = a ? a->meta : NULL;
    if (!m) return;
    Stats *s = &t->stats;
    s->last_context_tokens = (long)j_get_num(m, "last_context_tokens", 0);
    s->input_tokens = (long)j_get_num(m, "input_tokens", 0);
    s->cached_tokens = (long)j_get_num(m, "cached_tokens", 0);
    s->output_tokens = (long)j_get_num(m, "output_tokens", 0);
    s->model_calls = (long)j_get_num(m, "model_calls", 0);
    s->tool_calls = (long)j_get_num(m, "tool_calls", 0);
    s->bash_calls = (long)j_get_num(m, "bash_calls", 0);
    s->turn = (long)j_get_num(m, "turn", 0);
    s->cost_usd = j_get_num(m, "cost_usd", 0);
    s->cost_known = j_get_bool(m, "cost_known", 1);
}

static void fmt_tokens(long n, char *out, size_t cap) {
    if (n >= 1000000) snprintf(out, cap, "%.1fM", (double)n / 1000000.0);
    else if (n >= 1000) snprintf(out, cap, "%.1fk", (double)n / 1000.0);
    else snprintf(out, cap, "%ld", n);
}

static void fmt_elapsed(double sec, char *out, size_t cap) {
    if (sec < 0) sec = 0;
    long s = (long)sec;
    if (s >= 3600) snprintf(out, cap, "%ld:%02ld:%02ld", s / 3600, (s % 3600) / 60, s % 60);
    else snprintf(out, cap, "%ld:%02ld", s / 60, s % 60);
}

/* ------------------------------------------------------------------ 终端控制 */

static void term_write(const char *s, size_t n) {
    while (n > 0) {
        ssize_t w = write(STDOUT_FILENO, s, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        s += w;
        n -= (size_t)w;
    }
}

static void tui_term_size(Tui *t) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        t->cols = ws.ws_col;
        t->rows = ws.ws_row;
    } else {
        t->cols = 80;
        t->rows = 24;
    }
    if (t->cols < 20) t->cols = 20;
    if (t->rows < 6) t->rows = 6;
    t->dirty = 1;
    t->force_redraw = 1;
}

static void tui_raw_enter(Tui *t) {
    if (t->raw_active) return;
    tcgetattr(STDIN_FILENO, &t->oldt);
    struct termios raw = t->oldt;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_iflag &= (tcflag_t)~(IXON | ICRNL | INLCR | BRKINT | INPCK | ISTRIP);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    t->raw_active = 1;
}

static void tui_raw_leave(Tui *t) {
    if (!t->raw_active) return;
    tcsetattr(STDIN_FILENO, TCSANOW, &t->oldt);
    t->raw_active = 0;
}

static void tui_screen_enter(Tui *t) {
    if (!t->alt_active) {
        static const char seq[] = "\033[?1049h\033[?25l\033[?2004h\033[>7u";
        term_write(seq, sizeof(seq) - 1);
        if (t->mouse_enabled) {
            static const char mseq[] = "\033[?1000h\033[?1006h";
            term_write(mseq, sizeof(mseq) - 1);
        }
        t->alt_active = 1;
    }
    t->dirty = 1;
    t->force_redraw = 1;
}

static void tui_screen_leave(Tui *t) {
    if (t->alt_active) {
        static const char seq[] = "\033[?1000l\033[?1006l\033[<u\033[?2004l\033[0m\033[?25h\033[?1049l";
        term_write(seq, sizeof(seq) - 1);
        t->alt_active = 0;
    } else {
        static const char seq[] = "\033[?2004l\033[0m\033[?25h";
        term_write(seq, sizeof(seq) - 1);
    }
}

static void tui_term_suspend(Tui *t) {
    tui_raw_leave(t);
    tui_screen_leave(t);
}

static void tui_term_resume(Tui *t) {
    tui_term_size(t);
    tui_raw_enter(t);
    tui_screen_enter(t);
    t->dirty = 1;
}

/* ------------------------------------------------------------------ 选项弹窗 */


static void pick_refresh(Tui *t) {
    PickState *p = &t->pick;
    free(p->matches);
    p->matches = NULL;
    p->nmatch = 0;
    if (p->total <= 0) return;
    const char *q = p->query && *p->query ? p->query : "";
    typedef struct { int idx; double score; } Cand;
    Cand *cs = xmalloc((size_t)p->total * sizeof(Cand));
    int n = 0;
    for (int i = 0; i < p->total; i++) {
        const char *label = p->labels && p->labels[i] ? p->labels[i] : "";
        const char *val = p->values && p->values[i] ? p->values[i] : "";
        int ok = 1;
        double sc = 0;
        if (*q) {
            SlFuzzyMatch m1 = sl_fuzzy_match(q, label);
            SlFuzzyMatch m2 = sl_fuzzy_match(q, val);
            if (m1.matches || m2.matches) {
                sc = m1.matches && m2.matches ? (m1.score < m2.score ? m1.score : m2.score)
                                              : (m1.matches ? m1.score : m2.score);
            } else ok = 0;
        }
        if (ok) { cs[n].idx = i; cs[n].score = sc; n++; }
    }
    /* 稳定按分数升序 */
    for (int i = 1; i < n; i++) {
        Cand key = cs[i];
        int j = i;
        while (j > 0 && cs[j - 1].score > key.score) { cs[j] = cs[j - 1]; j--; }
        cs[j] = key;
    }
    if (n > 0) {
        p->matches = xmalloc((size_t)n * sizeof(int));
        for (int i = 0; i < n; i++) p->matches[i] = cs[i].idx;
    }
    p->nmatch = n;
    free(cs);
    if (p->sel >= p->nmatch) p->sel = p->nmatch > 0 ? p->nmatch - 1 : 0;
}

static int tui_pick_ex(Tui *t, const char *title, char **labels, char **values, int n, int initial) {
    if (n <= 0) return -1;
    PickState *p = &t->pick;
    memset(p, 0, sizeof(*p));
    p->active = 1;
    p->title = title;
    p->labels = labels;
    p->values = values ? values : labels;
    p->total = n;
    p->query = xstrdup("");
    p->sel = 0;
    pick_refresh(t);
    for (int i = 0; i < p->nmatch; i++) {
        if (p->matches[i] == initial) { p->sel = i; break; }
    }
    int result = -1;
    for (;;) {
        t->dirty = 1;
        render_frame(t);
        Key k = tui_read_key(t, -1);
        if (k.kind == K_MOUSE) {
            if (k.wheel) {
                if (k.wheel > 0 && p->sel > 0) p->sel--;
                else if (k.wheel < 0 && p->sel + 1 < p->nmatch) p->sel++;
            } else if (p->nmatch > 0 && k.mouse_y >= t->ov_top + 1 &&
                       k.mouse_y < t->ov_top + 1 + t->ov_rows) {
                int row = k.mouse_y - (t->ov_top + 1);
                int mi = t->ov_start + row;
                if (mi >= 0 && mi < p->nmatch) {
                    p->sel = mi;
                    if (k.mouse_release) { result = p->matches[p->sel]; free(k.paste); break; }
                }
            }
            free(k.paste);
            continue;
        }
        if (k.kind == K_UP || (k.kind == K_CTRL && k.ch[0] == 'p')) {
            if (p->sel > 0) p->sel--;
        } else if (k.kind == K_DOWN || (k.kind == K_CTRL && k.ch[0] == 'n')) {
            if (p->sel + 1 < p->nmatch) p->sel++;
        } else if (k.kind == K_PGUP) {
            p->sel = p->sel > 6 ? p->sel - 6 : 0;
        } else if (k.kind == K_PGDN) {
            p->sel = p->sel + 6 < p->nmatch ? p->sel + 6 : (p->nmatch > 0 ? p->nmatch - 1 : 0);
        } else if (k.kind == K_ESC) {
            free(k.paste);
            break;
        } else if (k.kind == K_ENTER) {
            if (p->nmatch > 0) { result = p->matches[p->sel]; free(k.paste); break; }
        } else if (k.kind == K_BACKSPACE) {
            if (p->query && p->query[0]) {
                size_t l = strlen(p->query);
                size_t prev = utf8_prev_cp(p->query, l);
                p->query[prev] = '\0';
                pick_refresh(t);
                p->sel = 0;
            }
        } else if (k.kind == K_CTRL && k.ch[0] == 'u') {
            if (p->query) p->query[0] = '\0';
            pick_refresh(t);
            p->sel = 0;
        } else if (k.kind == K_CHAR && k.ch[0] >= ' ') {
            size_t old = p->query ? strlen(p->query) : 0;
            p->query = xrealloc(p->query, old + strlen(k.ch) + 1);
            strcpy(p->query + old, k.ch);
            pick_refresh(t);
            p->sel = 0;
        }
        free(k.paste);
    }
    p->active = 0;
    free(p->query);
    p->query = NULL;
    free(p->matches);
    p->matches = NULL;
    p->nmatch = 0;
    p->labels = NULL;
    p->values = NULL;
    p->total = 0;
    p->title = NULL;
    t->dirty = 1;
    return result;
}

static int tui_pick(Tui *t, const char *title, char **items, int n, int initial) {
    return tui_pick_ex(t, title, items, items, n, initial);
}

static int tui_modal_show(Tui *t, const char *title, char **lines, int count) {
    t->modal.active = 1;
    t->modal.title = (char *)title;
    t->modal.lines = lines;
    t->modal.count = count;
    for (;;) {
        t->dirty = 1;
        render_frame(t);
        Key k = tui_read_key(t, -1);
        free(k.paste);
        if (k.kind == K_MOUSE && k.wheel) continue;
        if (k.kind != K_NONE) break;
    }
    t->modal.active = 0;
    t->modal.title = NULL;
    t->modal.lines = NULL;
    t->modal.count = 0;
    t->dirty = 1;
    return 0;
}

/* ------------------------------------------------------------------ 设置菜单 */

typedef enum { TS_THEME, TS_THINK, TS_EXPAND, TS_WHEEL, TS_MOUSE } TSettingId;
typedef struct {
    const char *key;
    const char *label;
    const char *desc;
    const char *const *values;
    int nvalues;
    TSettingId id;
} TSettingDef;

static const char *const TS_V_THEME[] = {"dark", "light", "auto"};
static const char *const TS_V_THINK[] = {"titles", "full", "off"};
static const char *const TS_V_BOOL[] = {"true", "false"};
static const char *const TS_V_WHEEL[] = {"1", "2", "3", "5", "10"};

static const TSettingDef TUI_SETTINGS[] = {
    {"theme", "主题", "界面配色：dark / light / auto", TS_V_THEME, 3, TS_THEME},
    {"show_thinking", "思考显示", "推理内容显示：titles / full / off", TS_V_THINK, 3, TS_THINK},
    {"tui_expanded_outputs", "展开工具输出", "默认展开完整工具输出（等价 Ctrl-O）", TS_V_BOOL, 2, TS_EXPAND},
    {"tui_wheel_lines", "滚轮行数", "鼠标滚轮每次滚动行数", TS_V_WHEEL, 5, TS_WHEEL},
    {"mouse", "鼠标支持", "捕获终端鼠标（滚轮/点击）；关闭后交还终端选择", TS_V_BOOL, 2, TS_MOUSE},
    {NULL, NULL, NULL, NULL, 0, TS_THEME}
};

static const char *tui_setting_current(Tui *t, const TSettingDef *def) {
    switch (def->id) {
        case TS_THEME: return t->theme;
        case TS_THINK: return t->show_thinking;
        case TS_EXPAND: return t->expand_outputs ? "true" : "false";
        case TS_WHEEL:
            if (t->wheel_lines == 1) return "1";
            if (t->wheel_lines == 2) return "2";
            if (t->wheel_lines == 5) return "5";
            if (t->wheel_lines == 10) return "10";
            return "3";
        case TS_MOUSE: return t->mouse_enabled ? "true" : "false";
    }
    return "";
}

static void tui_mouse_capture_apply(Tui *t, int on) {
    if (!t->alt_active) return;
    if (on) {
        static const char mseq[] = "\033[?1000h\033[?1006h";
        term_write(mseq, sizeof(mseq) - 1);
    } else {
        static const char mseq[] = "\033[?1006l\033[?1000l";
        term_write(mseq, sizeof(mseq) - 1);
    }
}

static void tui_setting_apply(Tui *t, const TSettingDef *def, const char *value) {
    Json *s = settings_read();
    if (def->id == TS_THEME) {
        snprintf(t->theme, sizeof(t->theme), "%s", value);
        j_obj_set_str(s, "theme", value);
        tui_apply_theme(t);
    } else if (def->id == TS_THINK) {
        snprintf(t->show_thinking, sizeof(t->show_thinking), "%s", value);
        j_obj_set_str(s, "show_thinking", value);
        t->dirty = 1;
    } else if (def->id == TS_EXPAND) {
        t->expand_outputs = strcmp(value, "true") == 0;
        j_obj_set_bool(s, "tui_expanded_outputs", t->expand_outputs);
        t->dirty = 1;
    } else if (def->id == TS_WHEEL) {
        int n = atoi(value);
        if (n < 1) n = 1;
        t->wheel_lines = n;
        j_obj_set_num(s, "tui_wheel_lines", (double)n);
    } else if (def->id == TS_MOUSE) {
        int on = strcmp(value, "true") == 0;
        if (on != t->mouse_enabled) {
            t->mouse_enabled = on;
            tui_mouse_capture_apply(t, on);
        }
        j_obj_set_bool(s, "mouse", on);
    }
    settings_write(s);
    j_free(s);
}

static void tui_settings_refresh(Tui *t) {
    SettingsMenu *sm = &t->settings;
    free(sm->matches);
    sm->matches = NULL;
    sm->nmatch = 0;
    int total = 0;
    while (TUI_SETTINGS[total].key) total++;
    sm->matches = xmalloc((size_t)total * sizeof(int));
    const char *q = sm->query && *sm->query ? sm->query : "";
    for (int i = 0; i < total; i++) {
        int ok = 1;
        if (*q) {
            SlFuzzyMatch a = sl_fuzzy_match(q, TUI_SETTINGS[i].label);
            SlFuzzyMatch b = sl_fuzzy_match(q, TUI_SETTINGS[i].desc);
            SlFuzzyMatch c = sl_fuzzy_match(q, TUI_SETTINGS[i].key);
            ok = a.matches || b.matches || c.matches;
        }
        if (ok) sm->matches[sm->nmatch++] = i;
    }
    if (sm->sel >= sm->nmatch) sm->sel = sm->nmatch > 0 ? sm->nmatch - 1 : 0;
}

static int tui_settings_menu(Tui *t) {
    SettingsMenu *sm = &t->settings;
    memset(sm, 0, sizeof(*sm));
    sm->active = 1;
    sm->query = xstrdup("");
    tui_settings_refresh(t);
    for (;;) {
        render_frame(t);
        Key k = tui_read_key(t, -1);
        if (k.kind == K_MOUSE) {
            if (k.wheel) {
                if (k.wheel > 0 && sm->sel > 0) sm->sel--;
                else if (k.wheel < 0 && sm->sel + 1 < sm->nmatch) sm->sel++;
            } else if (sm->nmatch > 0 && k.mouse_y >= t->ov_top + 1 && k.mouse_y < t->ov_top + 1 + t->ov_rows) {
                int row = k.mouse_y - (t->ov_top + 1);
                int mi = t->ov_start + row;
                if (mi >= 0 && mi < sm->nmatch) sm->sel = mi;
            }
            free(k.paste);
            continue;
        }
        if (k.kind == K_ESC) { free(k.paste); break; }
        if (k.kind == K_UP) { if (sm->sel > 0) sm->sel--; }
        else if (k.kind == K_DOWN) { if (sm->sel + 1 < sm->nmatch) sm->sel++; }
        else if (k.kind == K_ENTER || k.kind == K_RIGHT || (k.kind == K_CHAR && k.ch[0] == ' ' && k.ch[1] == '\0')) {
            if (sm->nmatch > 0) {
                const TSettingDef *def = &TUI_SETTINGS[sm->matches[sm->sel]];
                const char *cur = tui_setting_current(t, def);
                int ci = 0;
                for (int i = 0; i < def->nvalues; i++) if (strcmp(def->values[i], cur) == 0) { ci = i; break; }
                int dir = (k.kind == K_RIGHT) ? 1 : 1;
                if (k.kind == K_ENTER) dir = 1;
                int ni = (ci + dir) % def->nvalues;
                tui_setting_apply(t, def, def->values[ni]);
            }
        } else if (k.kind == K_LEFT) {
            if (sm->nmatch > 0) {
                const TSettingDef *def = &TUI_SETTINGS[sm->matches[sm->sel]];
                const char *cur = tui_setting_current(t, def);
                int ci = 0;
                for (int i = 0; i < def->nvalues; i++) if (strcmp(def->values[i], cur) == 0) { ci = i; break; }
                int ni = (ci + def->nvalues - 1) % def->nvalues;
                tui_setting_apply(t, def, def->values[ni]);
            }
        } else if (k.kind == K_BACKSPACE) {
            if (sm->query[0]) {
                size_t l = strlen(sm->query);
                size_t prev = utf8_prev_cp(sm->query, l);
                sm->query[prev] = '\0';
                tui_settings_refresh(t);
                sm->sel = 0;
            }
        } else if (k.kind == K_CTRL && k.ch[0] == 'u') {
            sm->query[0] = '\0';
            tui_settings_refresh(t);
            sm->sel = 0;
        } else if (k.kind == K_CHAR && k.ch[0] >= ' ') {
            size_t old = strlen(sm->query);
            sm->query = xrealloc(sm->query, old + strlen(k.ch) + 1);
            strcpy(sm->query + old, k.ch);
            tui_settings_refresh(t);
            sm->sel = 0;
        }
        t->dirty = 1;
        free(k.paste);
    }
    sm->active = 0;
    free(sm->query); sm->query = NULL;
    free(sm->matches); sm->matches = NULL;
    sm->nmatch = 0;
    t->dirty = 1;
    return 0;
}

/* ------------------------------------------------------------------ 渲染 */

static void render_header(Tui *t, Row *r) {
    row_clear(t, r);
    Agent *a = t->a;
    StrBuf left, right;
    sb_init(&left);
    sb_init(&right);
    sb_addf(&left, " %s %s · %s", SL_NAME, SL_VERSION,
            a->cfg.provider ? a->cfg.provider : "");
    if (t->session_branch && *t->session_branch) sb_addf(&left, " · %s", t->session_branch);
    sb_addf(&right, " %s ", t->session_id ? t->session_id : "");
    int rw = text_width(right.data ? right.data : "");
    int lw_avail = t->cols - rw - 1;
    if (lw_avail < 0) lw_avail = 0;
    sb_add_style(t, &r->content, ST_HEADER);
    int used = 0;
    if (left.data) {
        size_t n = text_width_prefix(left.data, lw_avail);
        used += text_width_n(left.data, n);
        sb_addn(&r->content, left.data, n);
    }
    int pad = t->cols - used - rw;
    for (int i = 0; i < pad; i++) sb_addch(&r->content, ' ');
    if (right.data) {
        size_t n = text_width_prefix(right.data, t->cols > 0 ? t->cols : 0);
        sb_addn(&r->content, right.data, n);
        used += text_width_n(right.data, n);
    }
    for (int i = used; i < t->cols; i++) sb_addch(&r->content, ' ');
    sb_add(&r->content, "\033[0m");
    sb_free(&left);
    sb_free(&right);
}

static const char *spinner_frames(void) {
    return "⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏";
}

static void render_footer(Tui *t, Row *r) {
    row_clear(t, r);
    char left[512], right[512];
    left[0] = right[0] = '\0';
    double now = mono_now();
    if (t->find_active) {
        char prev_txt[160];
        find_preview(t, prev_txt, sizeof(prev_txt));
        if (t->find_count > 0)
            snprintf(left, sizeof(left), " 查找 [%d/%d] · Enter↓ · Shift-Enter↑ · Esc 关闭 · %s",
                     t->find_sel + 1, t->find_count, prev_txt);
        else if (t->find_query.len > 0)
            snprintf(left, sizeof(left), " 查找：无匹配 · Esc 关闭");
        else
            snprintf(left, sizeof(left), " 查找：输入要搜索的文本 · Esc 关闭");
    } else if (t->qq.active && !t->qq.result) {
        snprintf(left, sizeof(left), " 回答问题 %d/%d · ↑/↓ 选择 · Enter 采纳 · Esc 跳过", t->qq.idx + 1, t->qq.nqs);
    } else if (t->turn_running) {
        const char *frames = spinner_frames();
        /* 每一帧按 100ms 计算 */
        int fi = (int)((now - t->phase_started) * 10.0) % 10;
        size_t flen = strlen(frames);
        size_t fbytes = 0;
        for (int i = 0; i < fi; i++) {
            size_t next = utf8_next_cp(frames, flen, fbytes);
            if (next <= fbytes) break;
            fbytes = next;
        }
        char spin[8] = {0};
        size_t sl = fbytes < flen ? utf8_next_cp(frames, flen, fbytes) - fbytes : 0;
        if (sl >= sizeof(spin)) sl = sizeof(spin) - 1;
        if (fbytes + sl > flen) sl = flen > fbytes ? flen - fbytes : 0;
        if (sl) memcpy(spin, frames + fbytes, sl);
        char el[32];
        fmt_elapsed(now - t->turn_started, el, sizeof(el));
        if (t->running_tool[0])
            snprintf(left, sizeof(left), " %s %s %s · bash: %.120s", spin,
                     t->phase[0] ? t->phase : "Working", el, t->running_tool);
        else
            snprintf(left, sizeof(left), " %s %s %s", spin, t->phase[0] ? t->phase : "Working", el);
    } else {
        snprintf(left, sizeof(left), " Ready · Enter 发送 · ? 快捷键");
    }
    {
        int steer_q = t->a ? agent_queued_count(t->a) : 0;
        int fq = t->n_follow_ups;
        if (steer_q > 0 || fq > 0) {
            size_t l = strlen(left);
            snprintf(left + l, sizeof(left) - l, " · 排队 steer %d · follow-up %d", steer_q, fq);
        }
    }
    char ctx_s[32], win_s[32], cost_s[32];
    fmt_tokens(t->stats.last_context_tokens, ctx_s, sizeof(ctx_s));
    if (t->a->cfg.context_window > 0) fmt_tokens(t->a->cfg.context_window, win_s, sizeof(win_s));
    else snprintf(win_s, sizeof(win_s), "?");
    if (t->stats.cost_known) snprintf(cost_s, sizeof(cost_s), "$%.2f", t->stats.cost_usd);
    else snprintf(cost_s, sizeof(cost_s), "$—");
    snprintf(right, sizeof(right), " %s · %s · ctx %s/%s · %s · turn %ld ",
             t->a->cfg.model ? t->a->cfg.model : "?", t->a->cfg.reasoning_effort ? t->a->cfg.reasoning_effort : "-",
             ctx_s, win_s, cost_s, t->stats.turn);
    sb_add_style(t, &r->content, ST_FOOTER);
    int rw = text_width(right);
    int maxr = t->cols > 10 ? t->cols - 4 : t->cols;
    if (rw > maxr) rw = maxr;
    int avail_l = t->cols - rw - 1;
    if (avail_l < 0) avail_l = 0;
    size_t ln = text_width_prefix(left, avail_l);
    int lused = text_width_n(left, ln);
    sb_addn(&r->content, left, ln);
    int pad = t->cols - lused - rw;
    if (pad < 0) pad = 0;
    for (int i = 0; i < pad; i++) sb_addch(&r->content, ' ');
    if (right[0]) {
        size_t rn = text_width_prefix(right, t->cols - lused - pad);
        sb_addn(&r->content, right, rn);
        lused += text_width_n(right, rn);
    }
    for (int i = lused + pad; i < t->cols; i++) sb_addch(&r->content, ' ');
    sb_add(&r->content, "\033[0m");
}

static void overlay_draw_box(Tui *t, Row *rows, int top, int height, int width,
                             const char *title, char **items, int count, int sel,
                             int start, int show_lines, Style item_style, Style sel_style) {
    (void)height;
    /* 顶部标题行 */
    StrBuf ttl;
    sb_init(&ttl);
    sb_add(&ttl, "─ ");
    sb_add(&ttl, title ? title : "");
    sb_add(&ttl, " ");
    int tw = text_width(ttl.data ? ttl.data : "");
    (void)tw;
    if (top >= 0 && top < t->rows) {
        Row *r = &rows[top];
        row_clear(t, r);
        sb_add_styled(t, &r->content, ST_ACCENT, ttl.data ? ttl.data : "");
        /* 右侧补横线 */
        int used = text_width(ttl.data ? ttl.data : "");
        sb_add_styled(t, &r->content, ST_RULE, "");
        for (int i = used; i < width; i++) { sb_add_style(t, &r->content, ST_RULE); sb_add(&r->content, "─"); }
        sb_add(&r->content, "\033[0m");
    }
    sb_free(&ttl);
    int maxw = width - 4;
    if (maxw < 8) maxw = 8;
    for (int i = 0; i < show_lines; i++) {
        int idx = start + i;
        int rr = top + 1 + i;
        if (rr < 0 || rr >= t->rows) break;
        if (idx < 0 || idx >= count) continue;
        Row *r = &rows[rr];
        row_clear(t, r);
        StrBuf line;
        sb_init(&line);
        if (items) sb_addf(&line, " %s%s", idx == sel ? "▸ " : "  ", items[idx]);
        if (items) {
            size_t n = text_width_prefix(line.data ? line.data : "", maxw);
            if (idx == sel) row_add_n(t, r, sel_style, line.data ? line.data : "", n);
            else if (item_style != ST_DEFAULT) row_add_n(t, r, item_style, line.data ? line.data : "", n);
            else row_add_n(t, r, ST_DEFAULT, line.data ? line.data : "", n);
            int w = text_width_n(line.data ? line.data : "", n);
            if (idx == sel) {
                /* 选中行用空格填满，形成整行高亮 */
                size_t full = text_width_prefix(line.data ? line.data : "", width);
                if (full > n) {
                    /* 保持简单：重新绘制完整行 */
                    row_clear(t, r);
                    StrBuf fullsb;
                    sb_init(&fullsb);
                    sb_addn(&fullsb, line.data, full);
                    for (int k = w; k < width; k++) sb_addch(&fullsb, ' ');
                    row_add_n(t, r, sel_style, fullsb.data ? fullsb.data : "", fullsb.len);
                    sb_free(&fullsb);
                } else {
                    for (int k = w; k < width; k++) {
                        sb_add_style(t, &r->content, sel_style);
                        sb_addch(&r->content, ' ');
                    }
                    sb_add(&r->content, "\033[0m");
                }
            }
        }
        sb_free(&line);
    }
}

static void render_overlays(Tui *t, Row *rows, int conv_top, int conv_h, int width) {
    if (t->settings.active && conv_h >= 4) {
        int nm = t->settings.nmatch;
        if (nm > 0) {
            int show = nm < 8 ? nm : 8;
            if (show > conv_h - 2) show = conv_h - 2;
            if (show < 1) show = 1;
            int box_h = show + 2;
            int top = conv_top + conv_h - box_h;
            if (top < conv_top) top = conv_top;
            int start = 0;
            if (t->settings.sel >= show) start = t->settings.sel - show + 1;
            if (t->settings.sel < start) start = t->settings.sel;
            char *subset[16];
            char buf[16][384];
            for (int i = 0; i < show && i < 16; i++) {
                int mi = start + i;
                int oi = t->settings.matches[mi];
                const TSettingDef *def = &TUI_SETTINGS[oi];
                snprintf(buf[i], sizeof(buf[i]), "%s: %s — %s", def->label,
                         tui_setting_current(t, def), def->desc);
                subset[i] = buf[i];
            }
            char titlebuf[512];
            const char *q = t->settings.query ? t->settings.query : "";
            if (*q) snprintf(titlebuf, sizeof(titlebuf), "设置 [%s]  %d/%d", q, t->settings.sel + 1, nm);
            else snprintf(titlebuf, sizeof(titlebuf), "设置  %d/%d  Enter/←/→ 切换 · Esc 关闭", t->settings.sel + 1, nm);
            t->ov_top = top;
            t->ov_start = start;
            t->ov_rows = show;
            overlay_draw_box(t, rows, top, box_h, width, titlebuf, subset, show,
                             t->settings.sel - start, 0, show, ST_DEFAULT, ST_SELECTED);
        } else {
            int top = conv_top + conv_h - 3;
            if (top < conv_top) top = conv_top;
            char titlebuf[512];
            snprintf(titlebuf, sizeof(titlebuf), "设置 [%s] 无匹配", t->settings.query ? t->settings.query : "");
            overlay_draw_box(t, rows, top, 3, width, titlebuf, NULL, 0, -1, 0, 1, ST_DEFAULT, ST_SELECTED);
        }
        return;
    }
    if (t->pick.active && t->pick.nmatch > 0 && conv_h >= 4) {
        int show = t->pick.nmatch < 8 ? t->pick.nmatch : 8;
        if (show > conv_h - 2) show = conv_h - 2;
        if (show < 1) show = 1;
        int box_h = show + 2;
        int top = conv_top + conv_h - box_h;
        if (top < conv_top) top = conv_top;
        int start = 0;
        if (t->pick.sel >= show) start = t->pick.sel - show + 1;
        if (t->pick.sel < start) start = t->pick.sel;
        char *subset[16];
        for (int i = 0; i < show && i < 16; i++) {
            int mi = start + i;
            int oi = t->pick.matches ? t->pick.matches[mi] : 0;
            subset[i] = t->pick.labels ? t->pick.labels[oi] : NULL;
            if (!subset[i]) subset[i] = "";
        }
        char titlebuf[512];
        const char *q = t->pick.query ? t->pick.query : "";
        if (*q) snprintf(titlebuf, sizeof(titlebuf), "%s [%s]  %d/%d", t->pick.title ? t->pick.title : "", q,
                         t->pick.sel + 1, t->pick.nmatch);
        else snprintf(titlebuf, sizeof(titlebuf), "%s  %d/%d", t->pick.title ? t->pick.title : "",
                      t->pick.nmatch > 0 ? t->pick.sel + 1 : 0, t->pick.nmatch);
        t->ov_top = top;
        t->ov_start = start;
        t->ov_rows = show;
        overlay_draw_box(t, rows, top, box_h, width, titlebuf, subset, show,
                         t->pick.sel - start, 0, show, ST_DEFAULT, ST_SELECTED);
        return;
    }
    if (t->pick.active && t->pick.nmatch == 0 && conv_h >= 4) {
        int top = conv_top + conv_h - 3;
        if (top < conv_top) top = conv_top;
        char titlebuf[512];
        snprintf(titlebuf, sizeof(titlebuf), "%s [%s] 无匹配", t->pick.title ? t->pick.title : "",
                 t->pick.query ? t->pick.query : "");
        overlay_draw_box(t, rows, top, 3, width, titlebuf, NULL, 0, -1, 0, 1, ST_DEFAULT, ST_SELECTED);
        return;
    }
    if (t->modal.active && t->modal.count > 0 && conv_h >= 4) {
        int show = t->modal.count < (conv_h - 2) ? t->modal.count : (conv_h - 2);
        if (show < 1) show = 1;
        int box_h = show + 2;
        int top = conv_top + conv_h - box_h;
        if (top < conv_top) top = conv_top;
        overlay_draw_box(t, rows, top, box_h, width, t->modal.title, t->modal.lines, t->modal.count,
                         -1, 0, show, ST_DEFAULT, ST_SELECTED);
        return;
    }
    if (t->compl.active && t->compl.count > 0 && conv_h >= 4) {
        int show = t->compl.count < 6 ? t->compl.count : 6;
        int box_h = show + 2;
        int top = conv_top + conv_h - box_h;
        if (top < conv_top) top = conv_top;
        int start = 0;
        if (t->compl.sel >= show) start = t->compl.sel - show + 1;
        const char *title = "补全";
        if (t->compl.count > 0 && t->compl.values[0] && t->compl.values[0][0] == '/') title = "命令";
        else if (t->compl.values[0] && t->compl.values[0][0] == '@') title = "文件";
        overlay_draw_box(t, rows, top, box_h, width, title, t->compl.labels, t->compl.count,
                         t->compl.sel, start, show, ST_COMMAND, ST_SELECTED);
    }
}

static void render_frame(Tui *t) {
    pthread_mutex_lock(&t->mu);
    if (t->dirty) tui_rebuild_vlines(t);
    int width = t->cols;
    int H = t->rows;
    int max_input = H >= 18 ? 6 : 3;
    if (max_input > H - 4) max_input = H - 4;
    if (max_input < 1) max_input = 1;
    if (t->qq.active && !t->qq.result && max_input > 4) max_input = 4;
    int cursor_row = 0, cursor_col = 2;
    InputLayout il;
    memset(&il, 0, sizeof(il));
    size_t cursor = t->cursor;
    StrBuf input_view;
    sb_init(&input_view);
    const char *display_buf = t->input.data ? t->input.data : "";
    size_t display_len = t->input.len;
    int search_mode = 0;
    if (t->search_hist_active) {
        search_mode = 1;
    }
    if (search_mode) {
        /* 历史搜索模式：显示查询与当前匹配 */
    }
    if (!search_mode) {
        sb_addn(&input_view, display_buf, display_len);
    }
    if (search_mode) {
        sb_add(&input_view, t->search_query.data ? t->search_query.data : "");
        display_buf = input_view.data ? input_view.data : "";
        display_len = input_view.len;
        cursor = display_len;
    }
    input_layout(&input_view, cursor, width, &il, &cursor_row, &cursor_col);
    int total_input_rows = il.n > 0 ? il.n : 1;
    int input_h = total_input_rows > max_input ? max_input : total_input_rows;
    int input_scroll = 0;
    if (cursor_row >= input_h) input_scroll = cursor_row - input_h + 1;
    int conv_top = 1;
    int conv_h = H - 1 - 1 - 1 - input_h;
    if (conv_h < 1) conv_h = 1;
    t->last_conv_h = conv_h;

    Row *rows = xcalloc((size_t)H, sizeof(Row));
    for (int i = 0; i < H; i++) sb_init(&rows[i].content);

    render_header(t, &rows[0]);

    /* 对话区 */
    int total = t->nvlines;
    int max_scroll = total > conv_h ? total - conv_h : 0;
    t->max_scroll = max_scroll;
    if (t->scroll_from_bottom > max_scroll) t->scroll_from_bottom = max_scroll;
    if (t->scroll_from_bottom < 0) t->scroll_from_bottom = 0;
    int end = total - t->scroll_from_bottom;
    if (end > total) end = total;
    int start = end - conv_h;
    if (start < 0) start = 0;
    for (int i = 0; i < conv_h; i++) {
        int vi = start + i;
        Row *r = &rows[conv_top + i];
        row_clear(t, r);
        if (vi < total) {
            VLine *vl = &t->vlines[vi];
            if (vl->ansi) {
                sb_addn(&r->content, vl->ansi, strlen(vl->ansi));
                sb_add(&r->content, "\033[0m");
            } else if (t->find_active && t->find_query.len > 0 && vl->text && vl->text[0]) {
                /* 搜索高亮：纯文本行按匹配片段加反显 */
                const char *q = t->find_query.data ? t->find_query.data : "";
                size_t ql = strlen(q);
                const char *pos = vl->text;
                const char *end = vl->text + strlen(vl->text);
                int used = 0;
                while (pos < end && used < width) {
                    const char *hit = strcasestr(pos, q);
                    if (!hit) {
                        size_t n = text_width_prefix(pos, width - used);
                        if (n > (size_t)(end - pos)) n = (size_t)(end - pos);
                        row_add_n(t, r, vl->style, pos, n);
                        used += text_width_n(pos, n);
                        break;
                    }
                    size_t pre = (size_t)(hit - pos);
                    size_t pn = text_width_prefix(pos, width - used);
                    if (pn > pre) pn = pre;
                    if (pn > 0) {
                        row_add_n(t, r, vl->style, pos, pn);
                        used += text_width_n(pos, pn);
                    }
                    if (pn < pre) break;
                    size_t hn = ql;
                    if (used + text_width_n(hit, hn) > width) break;
                    row_add_n(t, r, ST_SEARCH, hit, hn);
                    used += text_width_n(hit, hn);
                    pos = hit + hn;
                }
            } else {
                size_t n = text_width_prefix(vl->text, width);
                row_add_n(t, r, vl->style, vl->text, n);
            }
        }
    }

    render_overlays(t, rows, conv_top, conv_h, width);

    /* 分隔线 */
    int sep_row = conv_top + conv_h;
    row_clear(t, &rows[sep_row]);
    {
        int cols = width;
        sb_add_style(t, &rows[sep_row].content, ST_RULE);
        for (int i = 0; i < cols; i++) sb_add(&rows[sep_row].content, "─");
        sb_add(&rows[sep_row].content, "\033[0m");
    }
    /* 输入区 */
    int input_top = sep_row + 1;
    for (int i = 0; i < input_h; i++) {
        int idx = input_scroll + i;
        Row *r = &rows[input_top + i];
        row_clear(t, r);
        if (idx >= 0 && idx < il.n) {
            const char *prompt = il.row_first[idx] ? "> " : "  ";
            if (t->search_hist_active && i == 0) prompt = "(r-search) ";
            else if (t->find_active && i == 0) prompt = "Find: ";
            Style pst = t->turn_running ? ST_TOOL : ST_PROMPT;
            if (t->qq.active && !t->qq.result) pst = ST_QUESTION;
            int pw = text_width(prompt);
            if (width >= pw) {
                row_add(t, r, pst, prompt);
                int avail = width - pw;
                const char *row_txt = il.rows[idx];
                size_t n = text_width_prefix(row_txt, avail);
                row_add_n(t, r, ST_DEFAULT, row_txt, n);
            }
        }
    }
    /* 空输入时的占位提示 */
    if (t->input.len == 0 && !t->qq.active && !t->search_hist_active && !t->find_active && input_top < H - 1) {
        const char *ph = t->turn_running ? "输入以排队到下个模型步骤（steer）…"
                                         : "输入消息 · / 命令 · @ 文件 · ? 快捷键";
        Row *r = &rows[input_top];
        row_clear(t, r);
        row_add(t, r, t->turn_running ? ST_TOOL : ST_PROMPT, "> ");
        int phw = width - 2;
        if (phw > 0) {
            size_t n = text_width_prefix(ph, phw);
            row_add_n(t, r, ST_DIM, ph, n);
        }
        cursor_row = 0;
        cursor_col = 2;
    }
    if (t->search_hist_active && input_top < H - 1) {
        Row *r = &rows[input_top];
        row_clear(t, r);
        row_add(t, r, ST_PROMPT, "(r-search) ");
        const char *q = t->search_query.data ? t->search_query.data : "";
        int qw = text_width(q);
        row_add(t, r, ST_DEFAULT, q);
        int used = 11 + qw;
        if (used + 4 < width && t->input.len > 0) {
            row_add(t, r, ST_DIM, "  → ");
            used += 5;
            size_t mn = text_width_prefix(t->input.data, width - used);
            row_add_n(t, r, ST_DEFAULT, t->input.data, mn);
        }
        cursor_row = 0;
        cursor_col = 11 + qw;
    }
    if (t->find_active && input_top < H - 1) {
        Row *r = &rows[input_top];
        row_clear(t, r);
        row_add(t, r, ST_PROMPT, "Find: ");
        const char *q = t->find_query.data ? t->find_query.data : "";
        row_add(t, r, ST_DEFAULT, q);
        cursor_row = 0;
        cursor_col = 6 + text_width(q);
    }
    if (search_mode && t->search_hist_active) {}
    /* 状态栏 */
    render_footer(t, &rows[H - 1]);

    /* 差分输出：只重写变化的行 */
    if (t->force_redraw || !t->prev_rows || t->prev_n != H) {
        static const char clear[] = "\033[2J\033[H";
        term_write(clear, sizeof(clear) - 1);
        for (int i = 0; i < t->prev_n; i++) free(t->prev_rows[i]);
        free(t->prev_rows);
        t->prev_rows = xcalloc((size_t)H, sizeof(char *));
        t->prev_n = H;
        t->force_redraw = 0;
    }
    StrBuf frame;
    sb_init(&frame);
    sb_add(&frame, "\033[?25l");
    for (int i = 0; i < H; i++) {
        const char *content = rows[i].content.data ? rows[i].content.data : "";
        if (t->prev_rows[i] && strcmp(t->prev_rows[i], content) == 0) continue;
        char move[32];
        snprintf(move, sizeof(move), "\033[%d;1H\033[2K", i + 1);
        sb_add(&frame, move);
        sb_add(&frame, content);
        sb_add(&frame, "\033[0m");
        free(t->prev_rows[i]);
        t->prev_rows[i] = xstrdup(content);
    }
    /* 定位光标 */
    if (!t->pick.active && !t->modal.active) {
        int vis = cursor_row - input_scroll;
        if (vis < 0) vis = 0;
        if (vis >= input_h) vis = input_h - 1;
        int abs_row = input_top + vis + 1;
        int abs_col = cursor_col + 1;
        if (abs_col < 1) abs_col = 1;
        if (abs_col > width) abs_col = width;
        if (abs_row < 1) abs_row = 1;
        if (abs_row > H) abs_row = H;
        char pos[48];
        snprintf(pos, sizeof(pos), "\033[%d;%dH\033[?25h", abs_row, abs_col);
        sb_add(&frame, pos);
    } else {
        sb_add(&frame, "\033[?25l");
    }
    if (frame.len > 0) term_write(frame.data, frame.len);
    sb_free(&frame);
    for (int i = 0; i < H; i++) sb_free(&rows[i].content);
    free(rows);
    il_free(&il);
    sb_free(&input_view);
    pthread_mutex_unlock(&t->mu);
}

/* ------------------------------------------------------------------ 键盘读取 */

static int read_byte(int fd, unsigned char *out, int timeout_ms) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    for (;;) {
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                if (timeout_ms >= 0) return 0;
                continue;
            }
            return 0;
        }
        if (pr == 0) return 0;
        ssize_t n = read(fd, out, 1);
        if (n == 1) return 1;
        if (n < 0 && errno == EINTR) continue;
        return 0;
    }
}

static Key key_make(KeyKind kind) {
    Key k;
    memset(&k, 0, sizeof(k));
    k.kind = kind;
    return k;
}

static size_t encode_utf8_cp(unsigned cp, char *out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int parse_hex_component(const char *s, size_t len) {
    if (len == 0) return 0;
    unsigned v = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0) return 0;
        v = (v << 4) | (unsigned)d;
    }
    return (int)(len <= 4 ? (v * 255) / ((len >= 4) ? 65535 : (len == 3 ? 4095 : len == 2 ? 255 : 15)) : v & 0xFF);
}

static int parse_osc11_light(const char *seq, size_t len, int *light_out) {
    /* seq 形如 "11;rgb:rrrr/gggg/bbbb" 或 "11;#rrggbb" */
    const char *semi = memchr(seq, ';', len);
    if (!semi) return 0;
    size_t off = (size_t)(semi + 1 - seq);
    if (off >= len) return 0;
    const char *v = seq + off;
    size_t vl = len - off;
    int r = 0, g = 0, b = 0;
    if (vl >= 7 && v[0] == '#') {
        r = parse_hex_component(v + 1, 2);
        g = parse_hex_component(v + 3, 2);
        b = parse_hex_component(v + 5, 2);
    } else if (vl >= 4 && strncmp(v, "rgb:", 4) == 0) {
        v += 4; vl -= 4;
        const char *s1 = memchr(v, '/', vl);
        if (!s1) return 0;
        size_t l1 = (size_t)(s1 - v);
        const char *v2 = s1 + 1;
        const char *s2 = memchr(v2, '/', vl - l1 - 1);
        if (!s2) return 0;
        size_t l2 = (size_t)(s2 - v2);
        size_t l3 = vl - l1 - 1 - l2 - 1;
        r = parse_hex_component(v, l1);
        g = parse_hex_component(v2, l2);
        b = parse_hex_component(s2 + 1, l3);
    } else return 0;
    double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    *light_out = lum > 140.0;
    return 1;
}

static void tui_request_background(Tui *t) {
    (void)t;
    static const char q[] = "\033]11;?\033\\";
    term_write(q, sizeof(q) - 1);
}

static Key tui_read_key(Tui *t, int timeout_ms) {
    unsigned char b;
    (void)t;
    if (!read_byte(STDIN_FILENO, &b, timeout_ms)) return key_make(K_NONE);
    if (b == 13) return key_make(K_ENTER);
    if (b == 10) return key_make(K_NEWLINE);
    if (b == 9) return key_make(K_TAB);
    if (b == 127 || b == 8) return key_make(K_BACKSPACE);
    if (b >= 1 && b <= 26) {
        Key k = key_make(K_CTRL);
        k.ch[0] = (char)('a' + b - 1);
        k.ch[1] = '\0';
        return k;
    }
    if (b == 27) {
        unsigned char b2;
        if (!read_byte(STDIN_FILENO, &b2, 30)) return key_make(K_ESC);
        if (b2 == ']') {
            /* OSC 应答（例如背景色查询）静默消费 */
            char buf[256];
            size_t n = 0;
            while (n + 1 < sizeof(buf)) {
                unsigned char c;
                if (!read_byte(STDIN_FILENO, &c, 80)) break;
                buf[n++] = (char)c;
                if (c == 7) break;
                if (n >= 2 && buf[n - 2] == 27 && buf[n - 1] == '\\') break;
            }
            buf[n] = '\0';
            if (n > 2 && buf[0] == '1' && buf[1] == '1') {
                const char *semi = strchr(buf, ';');
                if (semi) {
                    int light = 0;
                    if (parse_osc11_light(buf, n, &light)) {
                        t->bg_light = light;
                        t->bg_known = 1;
                        if (strcmp(t->theme, "auto") == 0) tui_apply_theme(t);
                    }
                }
            }
            return key_make(K_NONE);
        }
        if (b2 == '[' || b2 == 'O') {
            char param[64];
            size_t plen = 0;
            unsigned char final = 0;
            int got_final = 0;
            for (;;) {
                unsigned char c;
                if (!read_byte(STDIN_FILENO, &c, 60)) break;
                if (c >= 0x40 && c <= 0x7e) { final = c; got_final = 1; break; }
                if (plen + 1 < sizeof(param)) param[plen++] = (char)c;
            }
            param[plen] = '\0';
            if (!got_final) return key_make(K_NONE);
            if (param[0] == '<' && (final == 'M' || final == 'm')) {
                int mb = 0, mx = 0, my = 0;
                if (sscanf(param + 1, "%d;%d;%d", &mb, &mx, &my) == 3) {
                    Key k = key_make(K_MOUSE);
                    int btn = mb & 3;
                    if (mb & 64) {
                        k.wheel = (btn == 1) ? -1 : 1;
                        k.mouse_b = btn;
                    } else {
                        k.mouse_b = btn;
                    }
                    k.mouse_x = mx > 0 ? mx - 1 : 0;
                    k.mouse_y = my > 0 ? my - 1 : 0;
                    k.mouse_release = (final == 'm');
                    return k;
                }
                return key_make(K_NONE);
            }
            if (final == 'u') {
                int cp = 0, mod = 1, event = 1;
                char *semi = strchr(param, ';');
                if (semi) {
                    *semi = '\0';
                    cp = atoi(param);
                    char *mstr = semi + 1;
                    char *colon = strchr(mstr, ':');
                    if (colon) { *colon = '\0'; event = atoi(colon + 1); }
                    mod = atoi(mstr);
                } else {
                    cp = atoi(param);
                }
                if (event == 3) return key_make(K_NONE); /* release */
                int bits = mod > 0 ? mod - 1 : 0;
                int shift = bits & 1, alt = bits & 2, ctrl = bits & 4;
                if (cp == 13) {
                    if (alt) return key_make(K_ALT_ENTER);
                    if (shift || ctrl) return key_make(K_NEWLINE);
                    return key_make(K_ENTER);
                }
                if (cp == 9) return key_make(shift ? K_BTAB : K_TAB);
                if (cp == 27) return key_make(K_ESC);
                if (cp == 127 || cp == 8) return key_make(K_BACKSPACE);
                if (cp == 57344) return key_make(K_ESC);
                if (cp == 57345) return key_make(K_ENTER);
                if (cp == 57346) return key_make(shift ? K_BTAB : K_TAB);
                if (cp == 57347) return key_make(K_BACKSPACE);
                if (cp == 57348) return key_make(K_NONE);
                if (cp == 57349) return key_make(K_DELETE);
                if (cp == 57350) return key_make(ctrl || alt ? K_CTRL_LEFT : K_LEFT);
                if (cp == 57351) return key_make(ctrl || alt ? K_CTRL_RIGHT : K_RIGHT);
                if (cp == 57352) return key_make(ctrl || alt ? K_ALT_UP : K_UP);
                if (cp == 57353) return key_make(ctrl || alt ? K_ALT_DOWN : K_DOWN);
                if (cp == 57354) return key_make(ctrl ? K_NONE : K_PGUP);
                if (cp == 57355) return key_make(ctrl ? K_NONE : K_PGDN);
                if (cp == 57356) return key_make(K_HOME);
                if (cp == 57357) return key_make(K_END);
                if (cp >= 32 && cp < 127) {
                    char lc = (char)tolower(cp);
                    if (ctrl && isalpha(cp)) {
                        Key k = key_make(K_CTRL);
                        k.ch[0] = lc; k.ch[1] = '\0';
                        return k;
                    }
                    if (alt && isalpha(cp)) {
                        Key k = key_make(K_ALT);
                        k.ch[0] = lc; k.ch[1] = '\0';
                        return k;
                    }
                    Key k = key_make(K_CHAR);
                    k.ch[0] = (char)cp;
                    k.ch[1] = '\0';
                    return k;
                }
                if (cp >= 128) {
                    Key k = key_make(K_CHAR);
                    size_t l = encode_utf8_cp((unsigned)cp, k.ch);
                    k.ch[l] = '\0';
                    return k;
                }
                return key_make(K_NONE);
            }
            if (final == '~') {
                int code = atoi(param);
                if (code == 200) {
                    /* bracketed paste：读到 ESC [ 201 ~ */
                    StrBuf pasted;
                    sb_init(&pasted);
                    unsigned char hist[5];
                    size_t hn = 0;
                    int pending_cr = 0;
                    for (;;) {
                        unsigned char c;
                        if (!read_byte(STDIN_FILENO, &c, 200)) break;
                        if (hn > 0 || c == 27) {
                            if (pending_cr) { sb_addch(&pasted, '\n'); pending_cr = 0; }
                            if (hn < sizeof(hist)) hist[hn++] = c;
                            if (hn == 5) {
                                if (hist[0] == 27 && hist[1] == '[' && hist[2] == '2' &&
                                    hist[3] == '0' && hist[4] == '1') {
                                    unsigned char tilde;
                                    read_byte(STDIN_FILENO, &tilde, 30);
                                    break;
                                }
                                sb_addch(&pasted, (char)hist[0]);
                                memmove(hist, hist + 1, 4);
                                hn = 4;
                            }
                        } else if (c == '\r') {
                            if (pending_cr) sb_addch(&pasted, '\n');
                            pending_cr = 1;
                        } else if (c == '\n') {
                            sb_addch(&pasted, '\n');
                            pending_cr = 0;
                        } else if (pending_cr) {
                            sb_addch(&pasted, '\n');
                            pending_cr = 0;
                            if (c == '\t') sb_add(&pasted, "    ");
                            else if (c >= 32) sb_addch(&pasted, (char)c);
                        } else if (c == '\t') {
                            sb_add(&pasted, "    ");
                        } else if (c >= 32) {
                            sb_addch(&pasted, (char)c);
                        }
                    }
                    if (pending_cr) sb_addch(&pasted, '\n');
                    Key k = key_make(K_PASTE);
                    k.paste = sb_detach(&pasted);
                    return k;
                }
                if (code == 1 || code == 7) return key_make(K_HOME);
                if (code == 4 || code == 8) return key_make(K_END);
                if (code == 3) return key_make(K_DELETE);
                if (code == 5) return key_make(K_PGUP);
                if (code == 6) return key_make(K_PGDN);
                if (code == 2) return key_make(K_NONE);
                return key_make(K_NONE);
            }
            if (final == 'Z') return key_make(K_BTAB);
            /* 解析 modifier：形如 1;3 */
            int mod = 1;
            char *semi = strchr(param, ';');
            if (semi) mod = atoi(semi + 1);
            int alt = (mod == 3 || mod == 4);
            int ctrl = (mod == 5 || mod == 6);
            if (final == 'A') {
                if (alt || ctrl) return key_make(K_ALT_UP);
                return key_make(K_UP);
            }
            if (final == 'B') {
                if (alt || ctrl) return key_make(K_ALT_DOWN);
                return key_make(K_DOWN);
            }
            if (final == 'C') {
                if (alt || ctrl) return key_make(K_CTRL_RIGHT);
                return key_make(K_RIGHT);
            }
            if (final == 'D') {
                if (alt || ctrl) return key_make(K_CTRL_LEFT);
                return key_make(K_LEFT);
            }
            if (final == 'H') return key_make(K_HOME);
            if (final == 'F') return key_make(K_END);
            if (final == 'P') return key_make(K_NONE);
            if (final == 'Q') { Key k = key_make(K_ALT); k.ch[0] = 'f'; return k; }
            return key_make(K_NONE);
        }
        if (b2 == '\r' || b2 == '\n') return key_make(K_ALT_ENTER);
        if (b2 == 127 || b2 == 8) {
            Key k = key_make(K_CTRL);
            k.ch[0] = 'w';
            return k;
        }
        if (isalpha(b2)) {
            Key k = key_make(K_ALT);
            k.ch[0] = (char)tolower(b2);
            k.ch[1] = '\0';
            return k;
        }
        if (b2 == 27) return key_make(K_ESC);
        return key_make(K_NONE);
    }
    if (b >= 0x80) {
        Key k = key_make(K_CHAR);
        k.ch[0] = (char)b;
        int need = 1;
        if ((b & 0xE0) == 0xC0) need = 1;
        else if ((b & 0xF0) == 0xE0) need = 2;
        else if ((b & 0xF8) == 0xF0) need = 3;
        else need = 0;
        int got = 1;
        for (int i = 0; i < need; i++) {
            unsigned char c;
            if (!read_byte(STDIN_FILENO, &c, 30)) break;
            k.ch[got++] = (char)c;
            if (got >= 7) break;
        }
        k.ch[got] = '\0';
        return k;
    }
    if (b >= 32) {
        Key k = key_make(K_CHAR);
        k.ch[0] = (char)b;
        k.ch[1] = '\0';
        return k;
    }
    return key_make(K_NONE);
}

/* ------------------------------------------------------------------ 输入编辑 */

static void input_insert_bytes(Tui *t, const char *s, size_t n) {
    if (!s || n == 0) return;
    StrBuf nb;
    sb_init(&nb);
    if (t->cursor > 0) sb_addn(&nb, t->input.data, t->cursor);
    sb_addn(&nb, s, n);
    if (t->input.data && t->cursor < t->input.len)
        sb_addn(&nb, t->input.data + t->cursor, t->input.len - t->cursor);
    sb_reset(&t->input);
    sb_addn(&t->input, nb.data ? nb.data : "", nb.len);
    sb_free(&nb);
    t->cursor += n;
    t->hist_pos = t->nhist;
    t->compl.dismissed = 0;
    t->dirty = 1;
}

static void input_set(Tui *t, const char *s) {
    sb_reset(&t->input);
    if (s) sb_add(&t->input, s);
    t->cursor = t->input.len;
    t->dirty = 1;
}

static void input_insert_text(Tui *t, const char *s) {
    if (!s) return;
    StrBuf clean;
    sb_init(&clean);
    for (const char *p = s; *p; p++) {
        if (*p == '\r') continue;
        if (*p == '\t') { sb_add(&clean, "    "); continue; }
        if ((unsigned char)*p < 0x20 && *p != '\n') continue;
        sb_addch(&clean, *p);
    }
    input_insert_bytes(t, clean.data ? clean.data : "", clean.len);
    sb_free(&clean);
}

static void input_backspace(Tui *t) {
    if (t->cursor == 0) return;
    size_t prev = utf8_prev_cp(t->input.data ? t->input.data : "", t->cursor);
    size_t rem = t->cursor - prev;
    memmove(t->input.data + prev, t->input.data + t->cursor, t->input.len - t->cursor);
    t->input.len -= rem;
    t->input.data[t->input.len] = '\0';
    t->cursor = prev;
    t->compl.dismissed = 0;
    t->dirty = 1;
}

static void input_delete(Tui *t) {
    if (t->cursor >= t->input.len) return;
    size_t next = utf8_next_cp(t->input.data ? t->input.data : "", t->input.len, t->cursor);
    memmove(t->input.data + t->cursor, t->input.data + next, t->input.len - next);
    t->input.len -= next - t->cursor;
    t->input.data[t->input.len] = '\0';
    t->compl.dismissed = 0;
    t->dirty = 1;
}

/* 删除前一个词（空白分隔），返回是否改动。 */
static void input_kill_word(Tui *t) {
    if (t->cursor == 0) return;
    size_t p = t->cursor;
    while (p > 0 && isspace((unsigned char)t->input.data[p - 1])) p--;
    while (p > 0 && !isspace((unsigned char)t->input.data[p - 1])) p--;
    memmove(t->input.data + p, t->input.data + t->cursor, t->input.len - t->cursor);
    t->input.len -= t->cursor - p;
    t->input.data[t->input.len] = '\0';
    t->cursor = p;
    t->compl.dismissed = 0;
    t->dirty = 1;
}


static int move_cursor_vertical(Tui *t, int dir) {
    const char *s = t->input.data ? t->input.data : "";
    size_t len = t->input.len;
    /* 当前显式行范围 */
    size_t ls = t->cursor;
    while (ls > 0 && s[ls - 1] != '\n') ls--;
    size_t le = t->cursor;
    while (le < len && s[le] != '\n') le++;
    if (dir < 0) {
        if (ls == 0) return 0;
        size_t prev_end = ls - 1;
        size_t prev_start = prev_end;
        while (prev_start > 0 && s[prev_start - 1] != '\n') prev_start--;
        int col = text_width_n(s + ls, t->cursor - ls);
        size_t p = prev_start;
        int w = 0;
        while (p < prev_end) {
            unsigned cp;
            int k = utf8_decode(s + p, prev_end - p, &cp);
            if (k <= 0) break;
            int cw = cp_width(cp);
            if (w + cw > col) break;
            w += cw;
            p += (size_t)k;
        }
        t->cursor = p;
        t->dirty = 1;
        return 1;
    } else {
        if (le >= len) return 0;
        size_t next_start = le + 1;
        size_t next_end = next_start;
        while (next_end < len && s[next_end] != '\n') next_end++;
        int col = text_width_n(s + ls, t->cursor - ls);
        size_t p = next_start;
        int w = 0;
        while (p < next_end) {
            unsigned cp;
            int k = utf8_decode(s + p, next_end - p, &cp);
            if (k <= 0) break;
            int cw = cp_width(cp);
            if (w + cw > col) break;
            w += cw;
            p += (size_t)k;
        }
        t->cursor = p;
        t->dirty = 1;
        return 1;
    }
}

static void input_home(Tui *t) {
    const char *s = t->input.data ? t->input.data : "";
    size_t p = t->cursor;
    while (p > 0 && s[p - 1] != '\n') p--;
    t->cursor = p;
    t->dirty = 1;
}

static void input_end(Tui *t) {
    const char *s = t->input.data ? t->input.data : "";
    size_t p = t->cursor;
    while (p < t->input.len && s[p] != '\n') p++;
    t->cursor = p;
    t->dirty = 1;
}

static void input_word_left(Tui *t) {
    const char *s = t->input.data ? t->input.data : "";
    size_t p = t->cursor;
    while (p > 0 && isspace((unsigned char)s[p - 1])) p--;
    while (p > 0 && !isspace((unsigned char)s[p - 1])) p--;
    t->cursor = p;
    t->dirty = 1;
}

static void input_word_right(Tui *t) {
    const char *s = t->input.data ? t->input.data : "";
    size_t p = t->cursor;
    while (p < t->input.len && !isspace((unsigned char)s[p])) p++;
    while (p < t->input.len && isspace((unsigned char)s[p])) p++;
    t->cursor = p;
    t->dirty = 1;
}

static void history_apply(Tui *t, int pos) {
    if (pos < 0) pos = 0;
    if (pos > t->nhist) pos = t->nhist;
    t->hist_pos = pos;
    if (pos == t->nhist) {
        input_set(t, t->hist_saved ? t->hist_saved : "");
    } else {
        input_set(t, t->hist[pos]);
    }
    t->cursor = t->input.len;
}

static void history_prev(Tui *t) {
    if (t->nhist == 0 || t->hist_pos == 0) return;
    if (t->hist_pos == t->nhist) {
        free(t->hist_saved);
        t->hist_saved = xstrdup(t->input.data ? t->input.data : "");
    }
    history_apply(t, t->hist_pos - 1);
}

static void history_next(Tui *t) {
    if (t->hist_pos >= t->nhist) return;
    history_apply(t, t->hist_pos + 1);
}

/* ------------------------------------------------------------------ 补全 */

static const struct { const char *name; const char *desc; } TUI_COMMANDS[] = {
    {"/help", "show commands and shortcuts"},
    {"/model", "switch model (picker when empty)"},
    {"/effort", "set reasoning effort (picker when empty)"},
    {"/profile", "switch/list/save connection profiles"},
    {"/provider", "switch provider / API base"},
    {"/resume", "resume another session (searchable picker)"},
    {"/new", "start a new session in the current directory"},
    {"/fork", "fork this session into a copy and switch to it"},
    {"/clone", "alias of /fork"},
    {"/tree", "browse sessions as a fork tree"},
    {"/compact", "summarize/compact the current context now"},
    {"/reload", "reload settings, keybindings, theme and prompt"},
    {"/settings", "open TUI settings menu"},
    {"/theme", "dark / light / auto"},
    {"/thinking", "titles / full / off"},
    {"/context", "open transcript.json in $EDITOR"},
    {"/undo", "restore files before last message"},
    {"/rewind", "restore files and conversation"},
    {"/diff", "show git diff in the working directory"},
    {"/copy", "copy last assistant reply"},
    {"/rename", "set session title"},
    {"/skills", "list visible skills"},
    {"/mcp", "list configured MCP servers"},
    {"/worktree", "show or merge this session's worktree"},
    {"/export", "export session as Markdown/HTML"},
    {"/cost", "show context/token/cost totals"},
    {"/status", "show session and connection status"},
    {"/keys", "show keyboard shortcuts"},
    {"/quit", "leave the session"},
    {NULL, NULL}
};

static void compl_clear(Tui *t) {
    for (int i = 0; i < t->compl.count; i++) {
        free(t->compl.labels[i]);
        free(t->compl.values[i]);
    }
    free(t->compl.labels);
    free(t->compl.values);
    memset(&t->compl, 0, sizeof(t->compl));
}

static void compl_add(Tui *t, const char *label, const char *value) {
    if (t->compl.count >= 200) return;
    t->compl.labels = xrealloc(t->compl.labels, (size_t)(t->compl.count + 1) * sizeof(char *));
    t->compl.values = xrealloc(t->compl.values, (size_t)(t->compl.count + 1) * sizeof(char *));
    t->compl.labels[t->compl.count] = xstrdup(label);
    t->compl.values[t->compl.count] = xstrdup(value);
    t->compl.count++;
}

static int str_prefix_ci(const char *s, const char *prefix) {
    size_t n = strlen(prefix);
    return strncasecmp(s, prefix, n) == 0;
}

typedef struct {
    char *path;
    int is_dir;
} PathCand;

static void path_cand_add(PathCand **arr, int *n, int *cap, const char *path, int is_dir) {
    for (int i = 0; i < *n; i++) {
        if (strcmp((*arr)[i].path, path) == 0) {
            if (is_dir) (*arr)[i].is_dir = 1;
            return;
        }
    }
    if (*n >= 400) return;
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *arr = xrealloc(*arr, (size_t)*cap * sizeof(PathCand));
    }
    (*arr)[*n].path = xstrdup(path);
    (*arr)[*n].is_dir = is_dir;
    (*n)++;
}

static void path_cand_add_with_parents(PathCand **arr, int *n, int *cap, const char *path, int is_dir) {
    path_cand_add(arr, n, cap, path, is_dir);
    char *copy = xstrdup(path);
    for (char *p = copy + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            path_cand_add(arr, n, cap, copy, 1);
            *p = '/';
        }
    }
    free(copy);
}

static void scan_files_rec(Tui *t, const char *base, const char *rel, int depth, PathCand **arr, int *n, int *cap) {
    (void)t;
    if (*n >= 400 || depth > 6) return;
    char *full = path_join(base, rel && *rel ? rel : ".");
    DIR *d = opendir(full);
    free(full);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (*n >= 400) break;
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (strcmp(de->d_name, ".git") == 0 || strcmp(de->d_name, "node_modules") == 0 ||
            strcmp(de->d_name, ".venv") == 0 || strcmp(de->d_name, "venv") == 0 ||
            strcmp(de->d_name, "__pycache__") == 0 || strcmp(de->d_name, "build") == 0)
            continue;
        char *r = rel && *rel ? xasprintf("%s/%s", rel, de->d_name) : xstrdup(de->d_name);
        char *fp = path_join(base, r);
        struct stat st;
        int isdir = (stat(fp, &st) == 0 && S_ISDIR(st.st_mode));
        free(fp);
        path_cand_add_with_parents(arr, n, cap, r, isdir);
        if (isdir) scan_files_rec(t, base, r, depth + 1, arr, n, cap);
        free(r);
    }
    closedir(d);
}

static void collect_workspace_paths(Tui *t, const char *cwd, PathCand **arr, int *n, int *cap) {
    /* 优先使用 git 的忽略规则（.gitignore 感知）；失败时回退递归扫描 */
    char *argv[] = {"git", "-C", (char *)cwd, "ls-files", "--cached", "--others", "--exclude-standard", NULL};
    char *out = NULL;
    size_t olen = 0;
    int rc = run_capture(argv, cwd, &out, &olen);
    if (rc == 0 && out && *out) {
        char *copy = out;
        char *p = copy;
        while (p && *p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            if (*p) path_cand_add_with_parents(arr, n, cap, p, 0);
            if (!nl) break;
            p = nl + 1;
        }
    }
    free(out);
    if (*n == 0) scan_files_rec(t, cwd, "", 0, arr, n, cap);
}

typedef struct { int idx; int is_dir; double score; } FileMatch;

static int file_match_cmp(const void *a, const void *b) {
    const FileMatch *fa = a, *fb = b;
    if (fa->is_dir != fb->is_dir) return fb->is_dir - fa->is_dir; /* 目录优先 */
    if (fa->score < fb->score) return -1;
    if (fa->score > fb->score) return 1;
    return fa->idx - fb->idx;
}

static void update_completion(Tui *t) {
    compl_clear(t);
    t->compl.token_is_file = 0;
    t->compl.token_quoted = 0;
    if (t->compl.dismissed || t->qq.active || t->search_hist_active || t->find_active || t->turn_running) return;
    const char *s = t->input.data ? t->input.data : "";
    size_t cur = t->cursor;
    if (cur > t->input.len) cur = t->input.len;
    /* 找当前 token 起点（引号路径也视为一个 token） */
    size_t start = cur;
    while (start > 0 && !isspace((unsigned char)s[start - 1])) start--;
    size_t end = cur;
    while (end < t->input.len && !isspace((unsigned char)s[end])) end++;
    if (start == cur) return;
    /* 斜杠命令 */
    if (start == 0 && s[0] == '/' && memchr(s, ' ', cur - start) == NULL && memchr(s, '\n', cur - start) == NULL) {
        char *prefix = str_dup_n(s, cur);
        t->compl.token_start = start;
        t->compl.token_end = end;
        const char *cwd = t->a->cfg.workdir && *t->a->cfg.workdir ? t->a->cfg.workdir : ".";
        int trusted = repl_session_trusted(t->a);
        int n = 0;
        char **names = session_user_command_names(cwd, trusted, &n);
        /* 前缀匹配优先（内置命令与用户命令），随后才补充模糊匹配 */
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; TUI_COMMANDS[i].name; i++) {
                int pref = str_prefix_ci(TUI_COMMANDS[i].name, prefix);
                int fuzzy = !pref && sl_fuzzy_match(prefix + 1, TUI_COMMANDS[i].name + 1).matches;
                if ((pass == 0 && pref) || (pass == 1 && fuzzy)) {
                    char *label = xasprintf("%-12s %s", TUI_COMMANDS[i].name, TUI_COMMANDS[i].desc);
                    compl_add(t, label, TUI_COMMANDS[i].name);
                    free(label);
                }
            }
            for (int i = 0; i < n; i++) {
                char *cand = xasprintf("/%s", names[i]);
                int pref = str_prefix_ci(cand, prefix);
                int fuzzy = !pref && sl_fuzzy_match(prefix + 1, names[i]).matches;
                if ((pass == 0 && pref) || (pass == 1 && fuzzy)) compl_add(t, cand, cand);
                free(cand);
            }
        }
        session_user_command_names_free(names, n);
        free(prefix);
    } else if (start == 0 && strncmp(s, "/profile ", 9) == 0 && cur >= 9 &&
               memchr(s, ' ', cur - 9) == NULL) {
        t->compl.token_start = 9;
        t->compl.token_end = end;
        char *prefix = str_dup_n(s + 9, cur - 9);
        int n = 0;
        char **names = config_profile_names(&n);
        for (int i = 0; i < n; i++) {
            if (str_prefix_ci(names[i], prefix) || sl_fuzzy_match(prefix, names[i]).matches) compl_add(t, names[i], names[i]);
        }
        config_profile_names_free(names, n);
        free(prefix);
    } else {
        /* @ 文件补全：支持 @"带空格路径" 以及目录继续补全 */
        size_t at = (size_t)-1;
        int quoted = 0;
        /* 搜索当前行内最后一个 @" 或 @，并确认中间没有空格（带引号时除外） */
        size_t line_start = cur;
        while (line_start > 0 && s[line_start - 1] != '\n') line_start--;
        for (size_t i = cur; i > line_start; i--) {
            if (s[i - 1] == '@') {
                /* 判断是否是 @ 开头 token：前一个字符为边界 */
                if (i - 1 > line_start) {
                    char prev = s[i - 2];
                    if (!(isspace((unsigned char)prev) || prev == '(' || prev == '[' || prev == '{' ||
                          prev == '\'' || prev == '`' || prev == ',' || prev == ';'))
                        continue;
                }
                if (i < cur && s[i] == '"') {
                    /* 引号路径：找与之配对的结束引号（在 cursor 之后或之前） */
                    at = i - 1;
                    quoted = 1;
                } else {
                    /* 非引号 token：从这个 @ 开始到光标前的内容作为路径前缀 */
                    int valid = 1;
                    for (size_t k = i; k < cur; k++) {
                        if (isspace((unsigned char)s[k])) { valid = 0; break; }
                    }
                    if (!valid) continue;
                    at = i - 1;
                }
                break;
            }
        }
        if (at != (size_t)-1) {
            size_t qstart = at + 1;
            size_t qend = cur;
            if (quoted) {
                qstart = at + 2;
                /* 如果光标位于结束引号之前或之后，均截取路径内容 */
                size_t closing = cur;
                while (closing < t->input.len && s[closing] != '"' && s[closing] != '\n') closing++;
                if (closing > cur) {
                    /* 光标在引号内：qend 仍为 cur */
                } else if (cur > qstart) {
                    /* cursor 后紧跟结束引号，或光标在结束引号之后 */
                    if (closing < t->input.len && s[closing] == '"' && closing == cur) {
                        /* 光标在结束引号前，路径结束在 cur */
                    }
                }
            } else {
                /* 非引号：token 从 at 到下一个空白 */
                qend = cur;
                while (qend < t->input.len && !isspace((unsigned char)s[qend])) qend++;
            }
            if (qend < qstart) qend = qstart;
            char *prefix = str_dup_n(s + qstart, qend - qstart);
            const char *cwd = t->a->cfg.workdir && *t->a->cfg.workdir ? t->a->cfg.workdir : ".";
            PathCand *paths = NULL;
            int pn = 0, pcap = 0;
            collect_workspace_paths(t, cwd, &paths, &pn, &pcap);
            FileMatch *fm = xmalloc((size_t)(pn > 0 ? pn : 1) * sizeof(FileMatch));
            int fn = 0;
            for (int i = 0; i < pn; i++) {
                const char *p = paths[i].path;
                SlFuzzyMatch m = *prefix ? sl_fuzzy_match(prefix, p) : (SlFuzzyMatch){1, 0.0};
                if (!m.matches) continue;
                double score = m.score;
                if (*prefix && strncmp(p, prefix, strlen(prefix)) == 0) score -= 50.0;
                if (paths[i].is_dir) score -= 10.0;
                fm[fn].idx = i;
                fm[fn].is_dir = paths[i].is_dir;
                fm[fn].score = score;
                fn++;
            }
            qsort(fm, (size_t)fn, sizeof(FileMatch), file_match_cmp);
            int lim = fn < 120 ? fn : 120;
            for (int i = 0; i < lim; i++) {
                PathCand *pc = &paths[fm[i].idx];
                char *label = pc->is_dir ? xasprintf("@%s/", pc->path) : xasprintf("@%s", pc->path);
                char *value = pc->is_dir ? xasprintf("%s/", pc->path) : xstrdup(pc->path);
                compl_add(t, label, value);
                free(label);
                free(value);
            }
            for (int i = 0; i < pn; i++) free(paths[i].path);
            free(paths);
            free(fm);
            t->compl.token_start = at;
            t->compl.token_end = quoted ? (qend < t->input.len && s[qend] == '"' ? qend + 1 : qend) : qend;
            t->compl.token_is_file = 1;
            t->compl.token_quoted = quoted;
            free(prefix);
        }
    }
    if (t->compl.count > 0) {
        t->compl.active = 1;
        if (t->compl.sel >= t->compl.count) t->compl.sel = 0;
    } else {
        t->compl.active = 0;
    }
}

static int compl_accept(Tui *t) {
    if (!t->compl.active || t->compl.count == 0) return 0;
    const char *val = t->compl.values[t->compl.sel];
    char *repl = NULL;
    int keep_open = 0;
    int is_dir = val[0] && val[strlen(val) - 1] == '/';
    if (t->compl.token_is_file) {
        int need_quote = t->compl.token_quoted || strpbrk(val, " \t") != NULL;
        if (is_dir) {
            if (need_quote) repl = xasprintf("@\"%s", val);
            else repl = xasprintf("@%s", val);
            keep_open = 1;
        } else {
            if (need_quote) repl = xasprintf("@\"%s\"", val);
            else repl = xstrdup(val);
        }
    } else {
        repl = xstrdup(val);
    }
    StrBuf nb;
    sb_init(&nb);
    const char *s = t->input.data ? t->input.data : "";
    if (t->compl.token_start > 0) sb_addn(&nb, s, t->compl.token_start);
    sb_add(&nb, repl);
    if (t->compl.token_end < t->input.len) sb_addn(&nb, s + t->compl.token_end, t->input.len - t->compl.token_end);
    sb_reset(&t->input);
    sb_addn(&t->input, nb.data ? nb.data : "", nb.len);
    t->cursor = t->compl.token_start + strlen(repl);
    sb_free(&nb);
    free(repl);
    t->compl.dismissed = keep_open ? 0 : 1;
    compl_clear(t);
    t->dirty = 1;
    return keep_open;
}

/* ------------------------------------------------------------------ 提问卡片 */

static void qq_free_questions(Tui *t) {
    for (int i = 0; i < t->qq.nqs; i++) {
        free(t->qq.qs[i].title);
        for (int k = 0; k < t->qq.qs[i].nopts; k++) free(t->qq.qs[i].opts[k]);
        free(t->qq.qs[i].opts);
        memset(&t->qq.qs[i], 0, sizeof(QItem));
    }
    t->qq.nqs = 0;
}

static char *qq_build_result(Tui *t) {
    Json *out = j_obj();
    if (!t->qq.answers || j_len(t->qq.answers) == 0) {
        if (t->qq.idx < t->qq.nqs && !t->qq.answers) {
            /* skip */
        }
        j_obj_set_str(out, "status", "skipped");
    } else {
        j_obj_set_str(out, "status", "answered");
        j_obj_set(out, "answers", j_dup(t->qq.answers));
    }
    char *s = j_stringify_compact(out);
    j_free(out);
    return s;
}

static char *tui_user_input_cb(const Json *args, void *ud) {
    Tui *t = ud;
    Json *qs = j_get(args, "questions");
    pthread_mutex_lock(&t->mu);
    qq_free_questions(t);
    size_t nq = j_len(qs);
    if (nq > 3) nq = 3;
    for (size_t i = 0; i < nq; i++) {
        Json *q = j_arr_get(qs, i);
        QItem *item = &t->qq.qs[t->qq.nqs++];
        memset(item, 0, sizeof(*item));
        const char *title = j_get_str(q, "title");
        item->title = xstrdup(title ? title : "");
        Json *opts = j_get(q, "options");
        if (opts && opts->type == J_ARR) {
            int no = (int)j_len(opts);
            if (no > 6) no = 6;
            item->nopts = no;
            item->opts = xcalloc((size_t)no, sizeof(char *));
            for (int k = 0; k < no; k++) {
                Json *ov = j_arr_get(opts, k);
                item->opts[k] = xstrdup(ov && ov->type == J_STR && ov->u.str ? ov->u.str : "");
            }
        }
    }
    j_free(t->qq.answers);
    t->qq.answers = j_arr();
    t->qq.idx = 0;
    t->qq.sel = 0;
    t->qq.result = NULL;
    t->qq.active = 1;
    t->qq.start_pending = 1;
    t->dirty = 1;
    while (!t->qq.result) pthread_cond_wait(&t->qcond, &t->mu);
    char *res = t->qq.result;
    t->qq.result = NULL;
    t->qq.active = 0;
    t->qq.start_pending = 0;
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
    return res;
}

static void qq_begin_if_needed(Tui *t) {
    pthread_mutex_lock(&t->mu);
    if (t->qq.active && t->qq.start_pending) {
        t->qq.start_pending = 0;
        free(t->qq_saved_input);
        t->qq_saved_input = xstrdup(t->input.data ? t->input.data : "");
        t->qq_saved_cursor = t->cursor;
        sb_reset(&t->input);
        t->cursor = 0;
        t->qq.sel = 0;
        t->dirty = 1;
    }
    pthread_mutex_unlock(&t->mu);
}

static void qq_finish(Tui *t, int skip) {
    pthread_mutex_lock(&t->mu);
    char *res;
    if (skip) res = xstrdup("{\"status\":\"skipped\"}");
    else res = qq_build_result(t);
    t->qq.result = res;
    t->qq.active = 0;
    t->qq.start_pending = 0;
    t->dirty = 1;
    pthread_cond_broadcast(&t->qcond);
    pthread_mutex_unlock(&t->mu);
    /* 恢复提问前输入框内容 */
    sb_reset(&t->input);
    if (t->qq_saved_input) sb_add(&t->input, t->qq_saved_input);
    t->cursor = t->qq_saved_cursor <= t->input.len ? t->qq_saved_cursor : t->input.len;
    free(t->qq_saved_input);
    t->qq_saved_input = NULL;
    tui_wake(t);
}

static void qq_record_answer(Tui *t, const char *answer) {
    pthread_mutex_lock(&t->mu);
    QItem *q = &t->qq.qs[t->qq.idx];
    Json *item = j_obj();
    j_obj_set_str(item, "question", q->title ? q->title : "");
    j_obj_set_str(item, "answer", answer ? answer : "");
    j_arr_push(t->qq.answers, item);
    t->qq.idx++;
    t->qq.sel = 0;
    sb_reset(&t->input);
    t->cursor = 0;
    char *msg = xasprintf("回答 %s：%s", q->title ? q->title : "", answer ? answer : "");
    tui_add_block(t, BK_NOTICE, msg);
    free(msg);
    int done = t->qq.idx >= t->qq.nqs;
    pthread_mutex_unlock(&t->mu);
    if (done) qq_finish(t, 0);
    else {
        t->dirty = 1;
    }
}

static void handle_question_key(Tui *t, Key *k) {
    if (k->kind == K_ESC) {
        pthread_mutex_lock(&t->mu);
        tui_add_block(t, BK_NOTICE, "已跳过提问。");
        pthread_mutex_unlock(&t->mu);
        qq_finish(t, 1);
        return;
    }
    if (k->kind == K_CTRL && k->ch[0] == 'c') {
        pthread_mutex_lock(&t->mu);
        tui_add_block(t, BK_NOTICE, "已跳过提问并中断回合。");
        pthread_mutex_unlock(&t->mu);
        qq_finish(t, 1);
        agent_request_cancel();
        return;
    }
    pthread_mutex_lock(&t->mu);
    QItem *q = &t->qq.qs[t->qq.idx];
    int nopts = q->nopts;
    pthread_mutex_unlock(&t->mu);
    int has_text = t->input.len > 0;
    if (k->kind == K_UP && !has_text) {
        pthread_mutex_lock(&t->mu);
        if (t->qq.sel > 0) t->qq.sel--;
        t->dirty = 1;
        pthread_mutex_unlock(&t->mu);
        return;
    }
    if (k->kind == K_DOWN && !has_text) {
        pthread_mutex_lock(&t->mu);
        if (t->qq.sel + 1 < nopts) t->qq.sel++;
        t->dirty = 1;
        pthread_mutex_unlock(&t->mu);
        return;
    }
    if (k->kind == K_CHAR && k->ch[0] >= '1' && k->ch[0] <= '6' && k->ch[1] == '\0' &&
        nopts > 0 && !has_text) {
        int idx = k->ch[0] - '1';
        if (idx < nopts) {
            pthread_mutex_lock(&t->mu);
            char *ans = xstrdup(t->qq.qs[t->qq.idx].opts[idx]);
            pthread_mutex_unlock(&t->mu);
            qq_record_answer(t, ans);
            free(ans);
            return;
        }
    }
    if (k->kind == K_ENTER) {
        if (has_text) {
            char *ans = trim_dup(t->input.data ? t->input.data : "");
            if (*ans) qq_record_answer(t, ans);
            else qq_finish(t, 1);
            free(ans);
        } else if (nopts > 0) {
            pthread_mutex_lock(&t->mu);
            int sel = t->qq.sel;
            if (sel < 0) sel = 0;
            if (sel >= t->qq.qs[t->qq.idx].nopts) sel = 0;
            char *ans = xstrdup(t->qq.qs[t->qq.idx].opts[sel]);
            pthread_mutex_unlock(&t->mu);
            qq_record_answer(t, ans);
            free(ans);
        } else {
            qq_finish(t, 1);
        }
        return;
    }
    /* 其他编辑键复用普通输入编辑 */
    if (k->kind == K_CHAR) {
        input_insert_bytes(t, k->ch, strlen(k->ch));
    } else if (k->kind == K_PASTE) {
        input_insert_text(t, k->paste);
    } else if (k->kind == K_BACKSPACE) {
        input_backspace(t);
    } else if (k->kind == K_DELETE) {
        input_delete(t);
    } else if (k->kind == K_LEFT) {
        t->cursor = utf8_prev_cp(t->input.data ? t->input.data : "", t->cursor);
        t->dirty = 1;
    } else if (k->kind == K_RIGHT) {
        t->cursor = utf8_next_cp(t->input.data ? t->input.data : "", t->input.len, t->cursor);
        t->dirty = 1;
    } else if (k->kind == K_CTRL && k->ch[0] == 'u') {
        sb_reset(&t->input);
        t->cursor = 0;
        t->dirty = 1;
    }
}

/* ------------------------------------------------------------------ 回调（worker 线程） */

static void cb_delta(const char *kind, const char *text, void *ud) {
    Tui *t = ud;
    if (!kind || !text || !*text) return;
    pthread_mutex_lock(&t->mu);
    if (strcmp(kind, "reasoning") == 0) {
        if (t->live_thinking < 0 || t->live_thinking >= t->nblocks ||
            t->blocks[t->live_thinking].kind != BK_THINKING) {
            t->live_thinking = tui_add_block(t, BK_THINKING, "");
        }
        tui_append_block_text(t, t->live_thinking, text);
    } else if (strcmp(kind, "text") == 0) {
        if (t->live_assistant < 0 || t->live_assistant >= t->nblocks ||
            t->blocks[t->live_assistant].kind != BK_ASSISTANT) {
            t->live_assistant = tui_add_block(t, BK_ASSISTANT, "");
        }
        tui_append_block_text(t, t->live_assistant, text);
        snprintf(t->phase, sizeof(t->phase), "Responding");
    }
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
}

static void cb_tool_start(const char *name, const Json *args, const char *opath, void *ud) {
    Tui *t = ud;
    (void)opath;
    pthread_mutex_lock(&t->mu);
    t->live_assistant = t->live_thinking = -1;
    const char *cmd = (args && args->type == J_OBJ) ? j_get_str(args, "command") : NULL;
    int bi = tui_add_block(t, BK_TOOL, "");
    Block *b = &t->blocks[bi];
    if (name && strcmp(name, "request_user_input") == 0)
        b->command = xstrdup("request_user_input");
    else
        b->command = xstrdup(cmd ? cmd : (name ? name : "tool"));
    b->out_path = opath ? xstrdup(opath) : NULL;
    b->done = 0;
    snprintf(t->phase, sizeof(t->phase), "Running bash");
    snprintf(t->running_tool, sizeof(t->running_tool), "%s", cmd ? cmd : (name ? name : ""));
    t->phase_started = mono_now();
    t->scroll_from_bottom = 0;
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
}

static void cb_tool_end(const char *name, const Json *args, const char *result, void *ud) {
    Tui *t = ud;
    (void)args;
    pthread_mutex_lock(&t->mu);
    int bi = find_open_tool(t);
    if (bi >= 0) {
        Block *b = &t->blocks[bi];
        sb_reset(&b->text);
        if (!(name && strcmp(name, "request_user_input") == 0))
            sb_add(&b->text, result ? result : "");
        b->done = 1;
    }
    t->running_tool[0] = '\0';
    snprintf(t->phase, sizeof(t->phase), "Thinking");
    t->phase_started = mono_now();
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
}

static void cb_tool_output(const char *name, const char *chunk, size_t len, void *ud) {
    Tui *t = ud;
    (void)name;
    if (!chunk || len == 0) return;
    pthread_mutex_lock(&t->mu);
    int bi = find_open_tool(t);
    if (bi >= 0) {
        sb_addn(&t->blocks[bi].text, chunk, len);
        t->dirty = 1;
    }
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
}

static void cb_model_call(long turn, void *ud) {
    Tui *t = ud;
    pthread_mutex_lock(&t->mu);
    t->live_assistant = t->live_thinking = -1;
    t->stats.turn = turn;
    t->queued_steers = 0;
    snprintf(t->phase, sizeof(t->phase), "Thinking");
    t->running_tool[0] = '\0';
    t->phase_started = mono_now();
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
}

static void cb_retry(const char *reason, double wait_s, int attempt, int max_attempts, void *ud) {
    Tui *t = ud;
    char *msg = max_attempts > 0
                    ? xasprintf("retry %d/%d in %.1fs: %s", attempt, max_attempts, wait_s, reason ? reason : "")
                    : xasprintf("retry %d/∞ in %.1fs: %s", attempt, wait_s, reason ? reason : "");
    pthread_mutex_lock(&t->mu);
    tui_add_block(t, BK_NOTICE, msg);
    snprintf(t->phase, sizeof(t->phase), "Retrying");
    t->phase_started = mono_now();
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    free(msg);
    tui_wake(t);
}

static void cb_usage(long turn, const Json *meta, void *ud) {
    Tui *t = ud;
    pthread_mutex_lock(&t->mu);
    t->stats.turn = turn;
    t->stats.last_context_tokens = (long)j_get_num(meta, "last_context_tokens", 0);
    t->stats.input_tokens = (long)j_get_num(meta, "input_tokens", 0);
    t->stats.cached_tokens = (long)j_get_num(meta, "cached_tokens", 0);
    t->stats.output_tokens = (long)j_get_num(meta, "output_tokens", 0);
    t->stats.model_calls = (long)j_get_num(meta, "model_calls", 0);
    t->stats.tool_calls = (long)j_get_num(meta, "tool_calls", 0);
    t->stats.bash_calls = (long)j_get_num(meta, "bash_calls", 0);
    t->stats.cost_usd = j_get_num(meta, "cost_usd", 0);
    t->stats.cost_known = j_get_bool(meta, "cost_known", 1);
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
}

static void cb_context_edit(const Json *fields, void *ud) {
    Tui *t = ud;
    long before = (long)j_get_num(fields, "items_before", 0);
    long after = (long)j_get_num(fields, "items_after", 0);
    const char *when = j_get_str(fields, "when");
    char *msg = xasprintf("上下文已编辑（%s）：%ld → %ld 项", when ? when : "", before, after);
    pthread_mutex_lock(&t->mu);
    tui_add_block(t, BK_NOTICE, msg);
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    free(msg);
    tui_wake(t);
}

static void cb_compaction(const char *kind, const Json *fields, void *ud) {
    Tui *t = ud;
    (void)fields;
    const char *label = "压缩上下文";
    if (kind && strcmp(kind, "compaction_start") == 0) label = "正在压缩上下文…";
    else if (kind && strcmp(kind, "compaction_failed") == 0) label = "上下文压缩失败";
    else if (kind && strcmp(kind, "compaction") == 0) label = "上下文已压缩";
    pthread_mutex_lock(&t->mu);
    tui_add_block(t, BK_NOTICE, label);
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
}

/* ------------------------------------------------------------------ 捕获命令输出 */

static char *tui_capture_begin(Tui *t, int *saved_out, int *saved_err, FILE **tmp_out, int *fd_out) {
    (void)t;
    fflush(stdout);
    fflush(stderr);
    *saved_out = dup(STDOUT_FILENO);
    *saved_err = dup(STDERR_FILENO);
    FILE *tmp = tmpfile();
    if (!tmp) {
        close(*saved_out);
        close(*saved_err);
        return NULL;
    }
    int fd = fileno(tmp);
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    *tmp_out = tmp;
    *fd_out = fd;
    return (char *)tmp;
}

static char *tui_capture_end(int saved_out, int saved_err, FILE *tmp, int fd) {
    fflush(stdout);
    fflush(stderr);
    dup2(saved_out, STDOUT_FILENO);
    dup2(saved_err, STDERR_FILENO);
    close(saved_out);
    close(saved_err);
    lseek(fd, 0, SEEK_SET);
    StrBuf sb;
    sb_init(&sb);
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\r') continue;
            sb_addch(&sb, buf[i]);
        }
    }
    fclose(tmp);
    while (sb.len > 0 && sb.data[sb.len - 1] == '\n') sb.data[--sb.len] = '\0';
    return sb_detach(&sb);
}

static char *tui_capture_command(Tui *t, const char *line, int *cont_out) {
    int so, se, fd;
    FILE *tmp;
    if (!tui_capture_begin(t, &so, &se, &tmp, &fd)) {
        if (cont_out) *cont_out = 1;
        return xstrdup("无法捕获命令输出。");
    }
    int cont = repl_command_line(t->a, line);
    char *out = tui_capture_end(so, se, tmp, fd);
    if (cont_out) *cont_out = cont;
    return out;
}

static void tui_append_command_output(Tui *t, const char *out) {
    if (!out) return;
    /* 去掉首尾空行 */
    const char *p = out;
    while (*p == '\n') p++;
    if (!*p) return;
    pthread_mutex_lock(&t->mu);
    tui_add_block(t, BK_COMMAND, p);
    t->scroll_from_bottom = 0;
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
}

/* ------------------------------------------------------------------ 设置读写 */

static void tui_setting_set(const char *key, const char *val) {
    Json *s = settings_read();
    j_obj_set_str(s, key, val);
    settings_write(s);
    j_free(s);
}

static void tui_apply_theme(Tui *t) {
    if (strcmp(t->theme, "auto") == 0) {
        int light = 0;
        if (t->bg_known) {
            light = t->bg_light;
        } else {
            const char *fgbg = getenv("COLORFGBG");
            int bg = 0;
            if (fgbg && *fgbg) {
                const char *semi = strrchr(fgbg, ';');
                bg = atoi(semi ? semi + 1 : fgbg);
            }
            light = bg > 6;
        }
        snprintf(t->effective_theme, sizeof(t->effective_theme), "%s", light ? "light" : "dark");
    } else {
        snprintf(t->effective_theme, sizeof(t->effective_theme), "%s",
                 strcmp(t->theme, "light") == 0 ? "light" : "dark");
    }
    palette_init(t);
    t->dirty = 1;
    t->force_redraw = 1;
}

/* ------------------------------------------------------------------ 选择器与命令 */


static char **tui_model_list(Agent *a, int *count_out) {
    int cap = 64, n = 0;
    char **items = xmalloc((size_t)cap * sizeof(char *));
    const char *cur = a->cfg.model;
    if (cur && *cur) items[n++] = xstrdup(cur);
    const char *def = provider_default_model(a->cfg.provider);
    if (def && *def) items[n++] = xstrdup(def);
    size_t np = sizeof(SL_PRICES) / sizeof(SL_PRICES[0]);
    for (size_t i = 0; i < np; i++) {
        if (n >= cap) { cap *= 2; items = xrealloc(items, (size_t)cap * sizeof(char *)); }
        items[n++] = xstrdup(SL_PRICES[i].name);
    }
    /* 去重并保持插入顺序 */
    int w = 0;
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int k = 0; k < w; k++) if (strcmp(items[k], items[i]) == 0) { dup = 1; break; }
        if (dup) free(items[i]);
        else items[w++] = items[i];
    }
    *count_out = w;
    return items;
}

static void free_string_array(char **items, int n) {
    for (int i = 0; i < n; i++) free(items[i]);
    free(items);
}

static void tui_run_model_command(Tui *t, const char *model) {
    char *line = xasprintf("/model %s", model);
    int cont = 1;
    char *out = tui_capture_command(t, line, &cont);
    if (out && *out) tui_append_command_output(t, out);
    free(out);
    free(line);
    t->dirty = 1;
    stats_sync(t);
}

static void tui_run_effort_command(Tui *t, const char *level) {
    char *line = xasprintf("/effort %s", level);
    int cont = 1;
    char *out = tui_capture_command(t, line, &cont);
    if (out && *out) tui_append_command_output(t, out);
    free(out);
    free(line);
    t->dirty = 1;
}

static void tui_model_picker(Tui *t) {
    int n = 0;
    char **items = tui_model_list(t->a, &n);
    int cur = -1;
    for (int i = 0; i < n; i++) if (t->a->cfg.model && strcmp(items[i], t->a->cfg.model) == 0) { cur = i; break; }
    char *other = xstrdup("其他（手动输入模型名…）");
    items = xrealloc(items, (size_t)(n + 1) * sizeof(char *));
    items[n] = other;
    int sel = tui_pick(t, "选择模型（↑/↓ · Enter · Esc）", items, n + 1, cur >= 0 ? cur : 0);
    if (sel >= 0 && sel < n) {
        tui_run_model_command(t, items[sel]);
    } else if (sel == n) {
        input_set(t, "/model ");
        t->dirty = 1;
    }
    free_string_array(items, n + 1);
}

static void tui_effort_picker(Tui *t) {
    char *levels_s = config_model_efforts(&t->a->cfg, t->a->cfg.model);
    char **items = xcalloc(10, sizeof(char *));
    int n = 0;
    if (levels_s && *levels_s) {
        char *copy = xstrdup(levels_s);
        char *save = NULL;
        for (char *tok = strtok_r(copy, " ", &save); tok && n < 9; tok = strtok_r(NULL, " ", &save)) {
            items[n++] = xstrdup(tok);
        }
        free(copy);
    }
    if (n == 0) {
        const char *def[] = {"none", "low", "medium", "high", "xhigh", "max", NULL};
        for (int i = 0; def[i] && n < 9; i++) items[n++] = xstrdup(def[i]);
    }
    if (config_supports_persistent(&t->a->cfg, t->a->cfg.model) && n < 9) items[n++] = xstrdup("persistent");
    free(levels_s);
    int cur = 0;
    for (int i = 0; i < n; i++) {
        if (t->a->cfg.reasoning_effort && strcmp(items[i], t->a->cfg.reasoning_effort) == 0) { cur = i; break; }
    }
    int sel = tui_pick(t, "思考强度（↑/↓ · Enter · Esc）", items, n, cur);
    if (sel >= 0) tui_run_effort_command(t, items[sel]);
    free_string_array(items, n);
}

static void tui_profile_picker(Tui *t) {
    int n = 0;
    char **names = config_profile_names(&n);
    if (n == 0) {
        config_profile_names_free(names, n);
        tui_append_command_output(t, "No profiles saved. Use `/profile save NAME` to save one.");
        return;
    }
    int sel = tui_pick(t, "切换连接 profile", names, n, 0);
    if (sel >= 0) {
        char *line = xasprintf("/profile %s", names[sel]);
        int cont = 1;
        char *out = tui_capture_command(t, line, &cont);
        if (out && *out) tui_append_command_output(t, out);
        free(out);
        free(line);
        t->dirty = 1;
    }
    config_profile_names_free(names, n);
}

static const char *const TUI_SHORTCUTS[] = {
    "Enter            发送；回合运行时输入会排队到下一模型步骤（steer）",
    "Alt-Enter/Ctrl-J 换行（输入框支持多行）",
    "↑ / ↓            历史或输入行移动；空输入时上下选择补全/选项",
    "Tab / Shift-Tab  接受补全 / 选择上一个候选",
    "Ctrl-R           搜索历史",
    "Ctrl-F           在当前对话中查找",
    "Alt-↑ / Alt-↓    跳到上一条 / 下一条用户消息",
    "PgUp / PgDn      滚动对话；滚到底部后继续跟随输出",
    "Ctrl-O           展开 / 折叠工具输出",
    "Alt-P            选择模型",
    "Ctrl-G / Ctrl-X Ctrl-E  用 $VISUAL/$EDITOR 编辑当前输入",
    "Ctrl-L           重绘屏幕",
    "Ctrl-Z           挂起到 shell（fg 返回）",
    "Ctrl-C / Esc     停止当前回合；空闲时 Ctrl-C/Esc 清空输入",
    "Ctrl-D           输入为空时退出（运行中需连续两次）",
    "/                命令补全；@ 补全文件；? 显示快捷键与帮助",
    NULL
};

static void tui_shortcuts_modal(Tui *t) {
    char *lines[64];
    int n = 0;
    for (int i = 0; TUI_SHORTCUTS[i] && n < 63; i++) {
        lines[n] = (char *)TUI_SHORTCUTS[i];
        n++;
    }
    tui_modal_show(t, "快捷键（按任意键关闭）", lines, n);
}

static void tui_help_block(Tui *t) {
    StrBuf sb;
    sb_init(&sb);
    sb_add(&sb, "Commands:\n");
    for (int i = 0; TUI_COMMANDS[i].name; i++) {
        sb_addf(&sb, "  %-12s %s\n", TUI_COMMANDS[i].name, TUI_COMMANDS[i].desc);
    }
    sb_add(&sb, "  !command     在本机 shell 运行命令并把输出分享给模型\n"
                "  !!command    运行命令但不分享输出\n"
                "  /name [args] 展开用户命令、技能、/init 或 /review 发给模型\n\n"
                "Shortcuts（?）：Enter 发送 · Alt-Enter 换行 · Tab 补全 · Ctrl-R 历史搜索 · Ctrl-F 对话查找\n"
                "  PgUp/PgDn 滚动 · Ctrl-O 展开工具输出 · Alt-P 模型 · Ctrl-G 外部编辑器 · Ctrl-C 停止\n\n"
                "输入 ? 查看完整快捷键；输入 / 或 @ 打开命令/文件补全。");
    pthread_mutex_lock(&t->mu);
    tui_add_block(t, BK_COMMAND, sb.data ? sb.data : "");
    t->scroll_from_bottom = 0;
    pthread_mutex_unlock(&t->mu);
    sb_free(&sb);
}

static void tui_copy_text(Tui *t, const char *text) {
    if (!text || !*text) {
        tui_append_command_output(t, "没有可复制的内容。");
        return;
    }
#ifdef __APPLE__
    FILE *p = popen("pbcopy", "w");
#else
    FILE *p = popen("wl-copy 2>/dev/null || xclip -selection clipboard 2>/dev/null", "w");
#endif
    if (!p) {
        tui_append_command_output(t, "无法调用剪贴板命令。");
        return;
    }
    fputs(text, p);
    int rc = pclose(p);
    if (rc == 0) tui_append_command_output(t, "已复制到剪贴板。");
    else tui_append_command_output(t, "复制失败（需要 pbcopy / wl-copy / xclip）。");
}

static void tui_copy_command(Tui *t, const char *arg) {
    int nth = 1;
    int code_only = 0;
    if (arg && *arg) {
        if (strcmp(arg, "code") == 0) code_only = 1;
        else {
            int n = atoi(arg);
            if (n > 0) nth = n;
        }
    }
    const char *text = NULL;
    int found = 0;
    for (int i = t->nblocks - 1; i >= 0; i--) {
        Block *b = &t->blocks[i];
        if (b->kind != BK_ASSISTANT) continue;
        if (b->text.len == 0) continue;
        found++;
        if (found == nth) {
            text = b->text.data;
            break;
        }
    }
    if (!text) {
        tui_append_command_output(t, "还没有可复制的助手回复。");
        return;
    }
    char *copy = xstrdup(text);
    if (code_only) {
        const char *s = strstr(copy, "```");
        if (s) {
            const char *start = strchr(s + 3, '\n');
            const char *end = start ? strstr(start, "```") : NULL;
            if (start && end) {
                char *code = str_dup_n(start + 1, (size_t)(end - (start + 1)));
                free(copy);
                copy = code;
            }
        }
    }
    tui_copy_text(t, copy);
    free(copy);
}

static void tui_diff_command(Tui *t, const char *rest) {
    const char *cwd = t->a->cfg.workdir && *t->a->cfg.workdir ? t->a->cfg.workdir : ".";
    char *argv[8];
    int n = 0;
    argv[n++] = "git";
    argv[n++] = "-C";
    argv[n++] = (char *)cwd;
    argv[n++] = "diff";
    argv[n++] = "--no-color";
    if (rest && *rest && strcmp(rest, "all") != 0) {
        /* 仅支持路径参数：避免把任意参数当 git 选项 */
        if (rest[0] != '-') argv[n++] = (char *)rest;
        else rest = NULL;
    } else if (rest && strcmp(rest, "all") == 0) {
        argv[n++] = "HEAD";
    } else {
        rest = NULL;
    }
    (void)rest;
    argv[n] = NULL;
    char *out = NULL;
    size_t len = 0;
    int rc = run_capture(argv, cwd, &out, &len);
    if (rc != 0 || !out || !*out) {
        /* 尝试 --stat 或提示无改动 */
        if (rc != 0) tui_append_command_output(t, "git diff 失败（可能不在 Git 仓库中，或还没有提交）。");
        else tui_append_command_output(t, "没有未提交的改动。");
    } else {
        tui_append_command_output(t, out);
    }
    free(out);
}

static void tui_mcp_command(Tui *t, const char *arg) {
    (void)arg;
    Json *s = settings_read();
    Json *servers = j_get(s, "mcp_servers");
    StrBuf sb;
    sb_init(&sb);
    if (!servers || servers->type != J_OBJ || j_len(servers) == 0) {
        sb_add(&sb, "No MCP servers configured. Use `shellloom mcp add ...`.");
    } else {
        sb_add(&sb, "MCP servers:\n");
        for (size_t i = 0; i < j_len(servers); i++) {
            const char *name = servers->u.obj.mem[i].key;
            Json *spec = servers->u.obj.mem[i].val;
            const char *url = j_get_str(spec, "url");
            const char *cmd = j_get_str(spec, "command");
            if (url) sb_addf(&sb, "  %-16s %s\n", name, url);
            else sb_addf(&sb, "  %-16s %s\n", name, cmd ? cmd : "");
        }
        sb_add(&sb, "模型通过 bash 调用 `shellloom mcp tools/call NAME ...` 使用它们。");
    }
    tui_append_command_output(t, sb.data ? sb.data : "");
    sb_free(&sb);
    j_free(s);
}

static void tui_slash_context(Tui *t) {
    char *tp = path_join(t->a->root, "transcript.json");
    const char *ed = getenv("VISUAL");
    if (!ed || !*ed) ed = getenv("EDITOR");
    if (!ed || !*ed) ed = "vi";
    char *sh = xasprintf("%s \"%s\"", ed, tp);
    tui_term_suspend(t);
    int rc = system(sh);
    tui_term_resume(t);
    if (rc != 0) tui_append_command_output(t, "editor exited with non-zero status");
    else tui_append_command_output(t, "Edits to transcript.json will be adopted before the next model call.");
    free(sh);
    free(tp);
    t->dirty = 1;
}

static void tui_refresh_session_meta(Tui *t) {
    SessionInfo info;
    memset(&info, 0, sizeof(info));
    session_read_info(t->a->root, &info);
    free(t->session_id);
    free(t->session_branch);
    t->session_id = info.id ? xstrdup(info.id) : xstrdup("");
    t->session_branch = info.worktree_branch ? xstrdup(info.worktree_branch) : xstrdup("");
    session_info_free(&info);
}

static void tui_clear_blocks(Tui *t) {
    for (int i = 0; i < t->nblocks; i++) block_free(&t->blocks[i]);
    t->nblocks = 0;
    t->live_assistant = t->live_thinking = -1;
}

static int tui_switch_session(Tui *t, const char *dir, const char *reason) {
    if (!dir || !*dir) return -1;
    if (t->turn_running) {
        tui_append_command_output(t, "回合运行中，不能切换会话。");
        return -1;
    }
    if (strcmp(dir, t->a->root) == 0) {
        tui_append_command_output(t, "已经在该会话中。");
        return 0;
    }
    tui_follow_up_clear(t);
    agent_session_end(t->a);
    int resumed = agent_reopen(t->a, dir, 1);
    tui_install_callbacks(t);
    pthread_mutex_lock(&t->mu);
    tui_clear_blocks(t);
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    tui_refresh_session_meta(t);
    tui_banner(t);
    tui_load_history_blocks(t);
    char *msg = xasprintf("%s%s（%s）", reason ? reason : "已切换会话", resumed ? "继续" : "新建",
                          t->session_id ? t->session_id : "");
    pthread_mutex_lock(&t->mu);
    tui_add_block(t, BK_NOTICE, msg);
    t->scroll_from_bottom = 0;
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    free(msg);
    stats_sync(t);
    input_set(t, "");
    t->force_redraw = 1;
    tui_wake(t);
    return 0;
}

static void tui_resume_picker(Tui *t) {
    int n = 0;
    char **dirs = session_list_all(&n);
    if (n <= 0) {
        tui_append_command_output(t, "还没有可恢复的会话。");
        return;
    }
    char **labels = xcalloc((size_t)n, sizeof(char *));
    char **values = xcalloc((size_t)n, sizeof(char *));
    for (int i = 0; i < n; i++) {
        SessionInfo info;
        memset(&info, 0, sizeof(info));
        session_read_info(dirs[i], &info);
        const char *title = info.title && *info.title ? info.title : "";
        labels[i] = xasprintf("%s · %s%s%s", info.id ? info.id : path_basename(dirs[i]),
                              title, title[0] ? " · " : "", info.cwd ? info.cwd : "");
        values[i] = xstrdup(dirs[i]);
        session_info_free(&info);
    }
    int sel = tui_pick_ex(t, "恢复会话（输入筛选 · ↑/↓ · Enter · Esc）", labels, values, n, -1);
    if (sel >= 0 && sel < n) {
        char *target = xstrdup(dirs[sel]);
        tui_switch_session(t, target, "已恢复会话 ");
        free(target);
    }
    for (int i = 0; i < n; i++) { free(labels[i]); free(values[i]); free(dirs[i]); }
    free(labels); free(values); free(dirs);
}

static void tui_tree_picker(Tui *t) {
    int n = 0;
    char **dirs = session_list_all(&n);
    if (n <= 0) {
        tui_append_command_output(t, "还没有会话。");
        return;
    }
    SessionInfo *infos = xcalloc((size_t)n, sizeof(SessionInfo));
    for (int i = 0; i < n; i++) session_read_info(dirs[i], &infos[i]);
    char **labels = xcalloc((size_t)n, sizeof(char *));
    char **values = xcalloc((size_t)n, sizeof(char *));
    for (int i = 0; i < n; i++) {
        int depth = 0;
        const char *pid = infos[i].parent_id;
        for (int guard = 0; pid && *pid && guard < 30; guard++) {
            depth++;
            const char *next = NULL;
            for (int k = 0; k < n; k++) {
                if (strcmp(infos[k].id ? infos[k].id : "", pid) == 0) {
                    next = infos[k].parent_id;
                    break;
                }
            }
            if (!next || !*next) break;
            pid = next;
        }
        StrBuf sb;
        sb_init(&sb);
        for (int d = 0; d < depth; d++) sb_add(&sb, "  ");
        if (depth > 0) sb_add(&sb, "↳ ");
        const char *title = infos[i].title && *infos[i].title ? infos[i].title : "";
        sb_addf(&sb, "%s%s%s", infos[i].id ? infos[i].id : path_basename(dirs[i]),
                title[0] ? " · " : "", title);
        labels[i] = sb_detach(&sb);
        values[i] = xstrdup(dirs[i]);
    }
    int sel = tui_pick_ex(t, "会话树（输入筛选 · Enter 切换 · Esc）", labels, values, n, -1);
    if (sel >= 0 && sel < n) {
        char *target = xstrdup(dirs[sel]);
        tui_switch_session(t, target, "已切换到会话 ");
        free(target);
    }
    for (int i = 0; i < n; i++) {
        free(labels[i]); free(values[i]); free(dirs[i]);
        session_info_free(&infos[i]);
    }
    free(labels); free(values); free(dirs); free(infos);
}

static void tui_new_session(Tui *t, const char *title) {
    const char *cwd = t->a->cfg.workdir && *t->a->cfg.workdir ? t->a->cfg.workdir : ".";
    /* 新会话继承当前会话的连接/模型/选项配置，避免切换后丢失 CLI 覆盖的 provider/api_base */
    Json *cfgjson = t->a->cfg.raw ? j_dup(t->a->cfg.raw) : NULL;
    if (!cfgjson || cfgjson->type != J_OBJ) {
        Json *settings = settings_read();
        const char *active = j_get_str(settings, "active_profile");
        if (active && *active) {
            char *err = NULL;
            config_profile_merge_settings(settings, active, &err);
            free(err);
        }
        cfgjson = config_new_session_json(cwd, 1, settings, NULL);
        j_free(settings);
    }
    int trusted = settings_trust(cwd) == 1;
    if (settings_trust(cwd) == -1) trusted = repl_session_trusted(t->a);
    j_obj_set_bool(cfgjson, "project_instructions", trusted);
    char *dir = session_create(cwd, 1, cfgjson);
    j_free(cfgjson);
    if (!dir) {
        tui_append_command_output(t, "无法创建新会话目录。");
        return;
    }
    if (title && *title) session_set_title(dir, title);
    tui_switch_session(t, dir, "已新建会话 ");
    free(dir);
}

static void tui_fork_session(Tui *t) {
    char *dir = session_fork(t->a->root);
    if (!dir) {
        tui_append_command_output(t, "无法复制当前会话。");
        return;
    }
    SessionInfo old_info;
    memset(&old_info, 0, sizeof(old_info));
    session_read_info(t->a->root, &old_info);
    if (old_info.title && *old_info.title) {
        char *nt = xasprintf("%s (fork)", old_info.title);
        session_set_title(dir, nt);
        free(nt);
    }
    session_info_free(&old_info);
    tui_switch_session(t, dir, "已分叉到新会话 ");
    free(dir);
}

/* 处理斜杠命令；返回 0 表示退出，1 表示继续。 */
static int tui_handle_slash(Tui *t, const char *line) {
    char *copy = xstrdup(line);
    char *save = NULL;
    char *cmd = strtok_r(copy, " \t", &save);
    char *rest = save ? trim_dup(save) : xstrdup("");
    int cont = 1;
    if (!cmd) { free(copy); free(rest); return 1; }
    if (strcmp(cmd, "/quit") == 0 || strcmp(cmd, "/exit") == 0) {
        if (t->turn_running) {
            tui_append_command_output(t, "回合仍在运行：按 Ctrl-C 停止后再退出。");
        } else {
            cont = 0;
        }
    } else if (strcmp(cmd, "/help") == 0) {
        tui_help_block(t);
    } else if (strcmp(cmd, "/keys") == 0) {
        tui_shortcuts_modal(t);
    } else if (strcmp(cmd, "/theme") == 0) {
        int changed = 0;
        if (!rest[0]) {
            char *items[] = {"dark", "light", "auto"};
            int cur = strcmp(t->theme, "light") == 0 ? 1 : strcmp(t->theme, "auto") == 0 ? 2 : 0;
            int sel = tui_pick(t, "主题", items, 3, cur);
            if (sel >= 0) {
                snprintf(t->theme, sizeof(t->theme), "%s", items[sel]);
                changed = 1;
            }
        } else if (strcmp(rest, "dark") == 0 || strcmp(rest, "light") == 0 || strcmp(rest, "auto") == 0) {
            snprintf(t->theme, sizeof(t->theme), "%s", rest);
            changed = 1;
        } else {
            tui_append_command_output(t, "Usage: /theme [dark|light|auto]");
        }
        if (changed) {
            tui_setting_set("theme", t->theme);
            tui_apply_theme(t);
            char *msg = xasprintf("theme set to %s", t->theme);
            tui_append_command_output(t, msg);
            free(msg);
        }
    } else if (strcmp(cmd, "/thinking") == 0) {
        int changed = 0;
        if (!rest[0]) {
            char *items[] = {"titles", "full", "off"};
            int cur = strcmp(t->show_thinking, "full") == 0 ? 1 : strcmp(t->show_thinking, "off") == 0 ? 2 : 0;
            int sel = tui_pick(t, "思考内容显示", items, 3, cur);
            if (sel >= 0) {
                snprintf(t->show_thinking, sizeof(t->show_thinking), "%s", items[sel]);
                changed = 1;
            }
        } else if (strcmp(rest, "titles") == 0 || strcmp(rest, "full") == 0 || strcmp(rest, "off") == 0) {
            snprintf(t->show_thinking, sizeof(t->show_thinking), "%s", rest);
            changed = 1;
        } else {
            tui_append_command_output(t, "Usage: /thinking [titles|full|off]");
        }
        if (changed) {
            tui_setting_set("show_thinking", t->show_thinking);
            char *msg = xasprintf("thinking display set to %s", t->show_thinking);
            tui_append_command_output(t, msg);
            free(msg);
            t->dirty = 1;
        }
    } else if (strcmp(cmd, "/model") == 0) {
        if (!rest[0]) {
            tui_model_picker(t);
        } else {
            char *out = tui_capture_command(t, line, &cont);
            if (out && *out) tui_append_command_output(t, out);
            free(out);
            stats_sync(t);
        }
    } else if (strcmp(cmd, "/effort") == 0) {
        if (!rest[0]) tui_effort_picker(t);
        else {
            char *out = tui_capture_command(t, line, &cont);
            if (out && *out) tui_append_command_output(t, out);
            free(out);
        }
    } else if (strcmp(cmd, "/profile") == 0) {
        if (!rest[0]) tui_profile_picker(t);
        else {
            char *out = tui_capture_command(t, line, &cont);
            if (out && *out) tui_append_command_output(t, out);
            free(out);
            t->dirty = 1;
        }
    } else if (strcmp(cmd, "/context") == 0) {
        tui_slash_context(t);
    } else if (strcmp(cmd, "/undo") == 0) {
        char *out = tui_capture_command(t, line, &cont);
        if (out && *out) tui_append_command_output(t, out);
        free(out);
    } else if (strcmp(cmd, "/rewind") == 0) {
        char *out = tui_capture_command(t, line, &cont);
        if (out && *out) tui_append_command_output(t, out);
        free(out);
        pthread_mutex_lock(&t->mu);
        tui_reload_from_transcript(t);
        pthread_mutex_unlock(&t->mu);
        stats_sync(t);
    } else if (strcmp(cmd, "/copy") == 0) {
        tui_copy_command(t, rest);
    } else if (strcmp(cmd, "/diff") == 0) {
        tui_diff_command(t, rest);
    } else if (strcmp(cmd, "/rename") == 0) {
        if (!rest[0]) {
            SessionInfo info;
            memset(&info, 0, sizeof(info));
            session_read_info(t->a->root, &info);
            char *msg = xasprintf("当前标题：%s", info.title && *info.title ? info.title : "(未命名)");
            tui_append_command_output(t, msg);
            free(msg);
            session_info_free(&info);
        } else {
            if (session_set_title(t->a->root, rest) == 0) {
                char *msg = xasprintf("会话标题已设为：%s", rest);
                tui_append_command_output(t, msg);
                free(msg);
            } else {
                tui_append_command_output(t, "无法保存会话标题。");
            }
        }
    } else if (strcmp(cmd, "/skills") == 0) {
        const char *cwd = t->a->cfg.workdir && *t->a->cfg.workdir ? t->a->cfg.workdir : ".";
        char *txt = session_skills_text(cwd, repl_session_trusted(t->a));
        if (txt && *txt) tui_append_command_output(t, txt);
        else tui_append_command_output(t, "No skills visible in this folder.");
        free(txt);
    } else if (strcmp(cmd, "/mcp") == 0) {
        tui_mcp_command(t, rest);
    } else if (strcmp(cmd, "/resume") == 0) {
        if (rest[0]) {
            int matches = 0;
            char *resolved = session_resolve(rest, &matches);
            if (resolved) {
                tui_switch_session(t, resolved, "已恢复会话 ");
                free(resolved);
            } else if (matches > 1) {
                char *msg = xasprintf("会话前缀 %s 不唯一；请输入 /resume 打开选择器。", rest);
                tui_append_command_output(t, msg);
                free(msg);
            } else {
                char *msg = xasprintf("没有匹配 %s 的会话。", rest);
                tui_append_command_output(t, msg);
                free(msg);
            }
        } else {
            tui_resume_picker(t);
        }
    } else if (strcmp(cmd, "/new") == 0) {
        tui_new_session(t, rest);
    } else if (strcmp(cmd, "/fork") == 0 || strcmp(cmd, "/clone") == 0) {
        tui_fork_session(t);
    } else if (strcmp(cmd, "/tree") == 0) {
        tui_tree_picker(t);
    } else if (strcmp(cmd, "/compact") == 0) {
        if (t->turn_running) {
            tui_append_command_output(t, "回合运行中，稍后再压缩上下文。");
        } else {
            tui_append_command_output(t, "正在压缩上下文…");
            tui_start_turn_ex(t, NULL, NULL, 0, 1);
        }
    } else if (strcmp(cmd, "/reload") == 0) {
        tui_load_settings(t);
        tui_apply_theme(t);
        agent_reload_prompt(t->a);
        tui_append_command_output(t, "已重新加载设置、主题与提示词。");
        t->force_redraw = 1;
    } else if (strcmp(cmd, "/settings") == 0) {
        tui_settings_menu(t);
    } else if (strcmp(cmd, "/provider") == 0) {
        char *out = tui_capture_command(t, line, &cont);
        if (out && *out) tui_append_command_output(t, out);
        free(out);
        t->dirty = 1;
    } else {
        /* 其余内置命令与用户命令走原有实现并捕获输出 */
        char *out = tui_capture_command(t, line, &cont);
        if (out && *out) tui_append_command_output(t, out);
        free(out);
        t->dirty = 1;
    }
    (void)cont;
    int result = cont;
    free(copy);
    free(rest);
    return result;
}

/* ------------------------------------------------------------------ 回合线程 */

typedef struct {
    Tui *t;
    char *text;
    char **images;
    int nimages;
    int mode; /* 0 普通回合，1 手动压缩 */
} TurnJob;

static void *turn_worker_main(void *arg) {
    TurnJob *job = arg;
    Tui *t = job->t;
    char *status = NULL, *summary = NULL;
    if (job->mode == 1) {
        char *err = NULL;
        int rc = agent_compact_now(t->a, &err);
        status = xstrdup(rc ? "replied" : "error");
        summary = rc ? xstrdup("") : (err ? xstrdup(err) : xstrdup("上下文压缩失败或没有可压缩的内容。"));
        free(err);
    } else {
        agent_submit_with_images(t->a, job->text, job->images, job->nimages, 1, &status, &summary);
    }
    for (int i = 0; i < job->nimages; i++) free(job->images[i]);
    free(job->images);
    free(job->text);
    free(job);
    pthread_mutex_lock(&t->mu);
    t->turn_status = status ? status : xstrdup("error");
    t->turn_summary = summary ? summary : xstrdup("");
    t->worker_done = 1;
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    tui_wake(t);
    return NULL;
}

static void tui_start_turn_ex(Tui *t, const char *text, char **images, int nimages, int mode) {
    TurnJob *job = xcalloc(1, sizeof(TurnJob));
    job->t = t;
    job->mode = mode;
    job->text = text ? xstrdup(text) : NULL;
    job->images = images;
    job->nimages = nimages;
    pthread_mutex_lock(&t->mu);
    t->turn_kind = mode;
    t->turn_running = 1;
    t->worker_done = 0;
    t->worker_started = 0;
    t->turn_status = NULL;
    t->turn_summary = NULL;
    t->queued_steers = 0;
    t->scroll_from_bottom = 0;
    t->turn_started = mono_now();
    t->phase_started = mono_now();
    snprintf(t->phase, sizeof(t->phase), "Starting");
    t->running_tool[0] = '\0';
    t->live_assistant = t->live_thinking = -1;
    pthread_mutex_unlock(&t->mu);
    if (pthread_create(&t->worker, NULL, turn_worker_main, job) == 0) {
        pthread_mutex_lock(&t->mu);
        t->worker_started = 1;
        pthread_mutex_unlock(&t->mu);
    } else {
        /* 创建线程失败：在主线程同步执行一个临时任务（避免泄漏/卡死） */
        pthread_mutex_lock(&t->mu);
        t->turn_running = 0;
        t->worker_done = 1;
        t->turn_status = xstrdup("error");
        t->turn_summary = xstrdup("无法创建回合线程。");
        pthread_mutex_unlock(&t->mu);
        for (int i = 0; i < nimages; i++) free(images[i]);
        free(images);
        free(job->text);
        free(job);
    }
}

static void tui_start_turn(Tui *t, const char *text, char **images, int nimages) {
    tui_start_turn_ex(t, text, images, nimages, 0);
}

static void tui_finish_turn_if_done(Tui *t) {
    int done = 0;
    int started = 0;
    pthread_mutex_lock(&t->mu);
    done = t->worker_done && t->turn_running;
    started = t->worker_started;
    pthread_mutex_unlock(&t->mu);
    if (!done) return;
    if (started) pthread_join(t->worker, NULL);
    pthread_mutex_lock(&t->mu);
    t->turn_running = 0;
    t->worker_done = 0;
    t->worker_started = 0;
    char *status = t->turn_status;
    char *summary = t->turn_summary;
    t->turn_status = NULL;
    t->turn_summary = NULL;
    t->running_tool[0] = '\0';
    t->queued_steers = 0;
    int status_saved_replied = status && strcmp(status, "replied") == 0;
    int was_compact = t->turn_kind == 1;
    t->turn_kind = 0;
    if (was_compact) {
        if (status && strcmp(status, "replied") == 0) {
            tui_reload_from_transcript(t);
            tui_add_block(t, BK_NOTICE, "上下文已压缩。");
        } else {
            char *msg = xasprintf("[%s] %s", status ? status : "error", summary && *summary ? summary : "");
            tui_add_block(t, BK_ERROR, msg);
            free(msg);
        }
        status_saved_replied = 0;
    } else if (status && strcmp(status, "cancelled") == 0) {
        int open = find_open_tool(t);
        if (open >= 0) {
            sb_add(&t->blocks[open].text, "[interrupted]");
            t->blocks[open].done = 1;
        }
        tui_add_block(t, BK_NOTICE, "[interrupted]");
    } else if (status && strcmp(status, "replied") != 0) {
        char *msg = xasprintf("[%s] %s", status, summary && *summary ? summary : "");
        tui_add_block(t, BK_ERROR, msg);
        free(msg);
    }
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    free(status);
    free(summary);
    t->stats.turn = (long)j_get_num(t->a->meta, "turn", t->stats.turn);
    t->stats.last_context_tokens = (long)j_get_num(t->a->meta, "last_context_tokens", t->stats.last_context_tokens);
    t->stats.cost_usd = j_get_num(t->a->meta, "cost_usd", t->stats.cost_usd);
    t->stats.cost_known = j_get_bool(t->a->meta, "cost_known", 1);
    t->stats.model_calls = (long)j_get_num(t->a->meta, "model_calls", t->stats.model_calls);
    t->stats.tool_calls = (long)j_get_num(t->a->meta, "tool_calls", t->stats.tool_calls);
    t->stats.bash_calls = (long)j_get_num(t->a->meta, "bash_calls", t->stats.bash_calls);
    if (status_saved_replied && !t->exit_requested && t->n_follow_ups > 0) {
        char *next = tui_follow_up_pop_first(t);
        if (next && *next) {
            pthread_mutex_lock(&t->mu);
            tui_add_block(t, BK_USER, next);
            t->scroll_from_bottom = 0;
            t->dirty = 1;
            pthread_mutex_unlock(&t->mu);
            tui_start_turn(t, next, NULL, 0);
        }
        free(next);
    }
}

/* ------------------------------------------------------------------ 输入提交 */

static void tui_edit_external(Tui *t) {
    char tmpl[] = "/tmp/shellloom-input-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return;
    if (t->input.data) {
        ssize_t w = write(fd, t->input.data, t->input.len);
        (void)w;
    }
    close(fd);
    const char *ed = getenv("VISUAL");
    if (!ed || !*ed) ed = getenv("EDITOR");
    if (!ed || !*ed) ed = "vi";
    char *cmd = xasprintf("%s \"%s\"", ed, tmpl);
    tui_term_suspend(t);
    int rc = system(cmd);
    tui_term_resume(t);
    free(cmd);
    if (rc == 0) {
        size_t len = 0;
        char *txt = read_file(tmpl, &len);
        if (txt) {
            while (len > 0 && (txt[len - 1] == '\n' || txt[len - 1] == '\r')) len--;
            char *nv = str_dup_n(txt, len);
            input_set(t, nv);
            free(nv);
            free(txt);
        }
    }
    unlink(tmpl);
    t->dirty = 1;
}

static void tui_hist_search_start(Tui *t) {
    t->search_hist_active = 1;
    sb_reset(&t->search_query);
    free(t->search_orig);
    t->search_orig = xstrdup(t->input.data ? t->input.data : "");
    t->search_orig_cursor = t->cursor;
    t->dirty = 1;
}

static void tui_hist_search_update(Tui *t) {
    const char *q = t->search_query.data ? t->search_query.data : "";
    if (!*q) {
        input_set(t, t->search_orig ? t->search_orig : "");
        t->cursor = t->search_orig_cursor;
        return;
    }
    for (int i = t->nhist - 1; i >= 0; i--) {
        if (strstr(t->hist[i], q)) {
            input_set(t, t->hist[i]);
            return;
        }
    }
    input_set(t, "");
}

static void tui_hist_search_cancel(Tui *t) {
    t->search_hist_active = 0;
    input_set(t, t->search_orig ? t->search_orig : "");
    t->cursor = t->search_orig_cursor;
    free(t->search_orig);
    t->search_orig = NULL;
    sb_reset(&t->search_query);
    t->dirty = 1;
}

static void find_scroll_to_selected(Tui *t) {
    if (t->find_count <= 0 || t->find_sel < 0 || t->find_sel >= t->find_count) return;
    int line = t->find_hits[t->find_sel];
    int conv_h = t->last_conv_h > 0 ? t->last_conv_h : 10;
    int want_top = line - conv_h / 2;
    if (want_top < 0) want_top = 0;
    int off = t->nvlines - conv_h - want_top;
    if (off < 0) off = 0;
    if (off > t->max_scroll) off = t->max_scroll;
    t->scroll_from_bottom = off;
}

static void find_refresh(Tui *t, int reset_sel) {
    t->find_count = 0;
    const char *q = t->find_query.data ? t->find_query.data : "";
    if (*q) {
        for (int i = 0; i < t->nvlines; i++) {
            const char *txt = t->vlines[i].text;
            if (txt && strcasestr(txt, q)) {
                if (t->find_count == t->find_cap) {
                    t->find_cap = t->find_cap ? t->find_cap * 2 : 32;
                    t->find_hits = xrealloc(t->find_hits, (size_t)t->find_cap * sizeof(int));
                }
                t->find_hits[t->find_count++] = i;
            }
        }
    }
    if (reset_sel) t->find_sel = 0;
    if (t->find_sel >= t->find_count) t->find_sel = t->find_count > 0 ? t->find_count - 1 : 0;
    if (t->find_count > 0) find_scroll_to_selected(t);
    t->dirty = 1;
}

static void find_preview(Tui *t, char *out, size_t cap) {
    out[0] = '\0';
    if (t->find_count <= 0 || t->find_sel < 0 || t->find_sel >= t->find_count) return;
    int line = t->find_hits[t->find_sel];
    if (line < 0 || line >= t->nvlines) return;
    const char *txt = t->vlines[line].text;
    if (!txt) return;
    while (*txt == ' ') txt++;
    snprintf(out, cap, "%.*s", (int)(cap > 1 ? cap - 1 : 0), txt);
}

static void handle_search_key(Tui *t, Key *k) {
    if (t->search_hist_active) {
        if (k->kind == K_ESC) {
            tui_hist_search_cancel(t);
        } else if (k->kind == K_ENTER) {
            char *accepted = xstrdup(t->input.data ? t->input.data : "");
            t->search_hist_active = 0;
            free(t->search_orig);
            t->search_orig = NULL;
            sb_reset(&t->search_query);
            input_set(t, accepted);
            free(accepted);
        } else if (k->kind == K_BACKSPACE) {
            if (t->search_query.len > 0) {
                size_t prev = utf8_prev_cp(t->search_query.data ? t->search_query.data : "", t->search_query.len);
                t->search_query.len = prev;
                if (t->search_query.data) t->search_query.data[prev] = '\0';
                tui_hist_search_update(t);
            }
        } else if (k->kind == K_CHAR) {
            sb_add(&t->search_query, k->ch);
            tui_hist_search_update(t);
        }
        t->dirty = 1;
        return;
    }
    if (t->find_active) {
        if (k->kind == K_ESC) {
            t->find_active = 0;
            t->find_count = 0;
            t->find_sel = 0;
            sb_reset(&t->find_query);
            t->dirty = 1;
        } else if (k->kind == K_ENTER || k->kind == K_DOWN) {
            if (t->find_count > 0) {
                t->find_sel = (t->find_sel + 1) % t->find_count;
                find_scroll_to_selected(t);
                t->dirty = 1;
            }
        } else if (k->kind == K_NEWLINE || k->kind == K_UP) {
            if (t->find_count > 0) {
                t->find_sel = (t->find_sel + t->find_count - 1) % t->find_count;
                find_scroll_to_selected(t);
                t->dirty = 1;
            }
        } else if (k->kind == K_BACKSPACE) {
            if (t->find_query.len > 0) {
                size_t prev = utf8_prev_cp(t->find_query.data ? t->find_query.data : "", t->find_query.len);
                t->find_query.len = prev;
                if (t->find_query.data) t->find_query.data[prev] = '\0';
                find_refresh(t, 1);
            }
        } else if (k->kind == K_CTRL && k->ch[0] == 'u') {
            sb_reset(&t->find_query);
            find_refresh(t, 1);
        } else if (k->kind == K_CHAR) {
            sb_add(&t->find_query, k->ch);
            find_refresh(t, 1);
        }
        return;
    }
}

static void tui_jump_user(Tui *t, int dir) {
    pthread_mutex_lock(&t->mu);
    int conv_h = t->last_conv_h > 0 ? t->last_conv_h : 10;
    int total = t->nvlines;
    int top = total - conv_h - t->scroll_from_bottom;
    if (top < 0) top = 0;
    int target = -1;
    if (dir < 0) {
        for (int i = 0; i < t->nblocks; i++) {
            if (t->blocks[i].kind != BK_USER) continue;
            int s = t->blocks[i].viz_start;
            if (s < top) target = s;
        }
    } else {
        for (int i = 0; i < t->nblocks; i++) {
            if (t->blocks[i].kind != BK_USER) continue;
            int s = t->blocks[i].viz_start;
            if (s > top + 1) { target = s; break; }
        }
    }
    if (target >= 0) {
        int off = total - conv_h - target;
        if (off < 0) off = 0;
        if (off > t->max_scroll) off = t->max_scroll;
        t->scroll_from_bottom = off;
    } else if (dir > 0) {
        t->scroll_from_bottom = 0;
    }
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
}

static int tui_looks_like_command(const char *line) {
    if (!line || line[0] != '/') return 0;
    size_t n = 0;
    while (line[n] && !isspace((unsigned char)line[n])) n++;
    if (n < 2 || n > 41) return 0;
    for (size_t i = 1; i < n; i++) {
        unsigned char c = (unsigned char)line[i];
        if (i == 1) {
            if (!isalnum(c)) return 0;
        } else if (!(isalnum(c) || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

static void tui_follow_up_clear(Tui *t) {
    for (int i = 0; i < t->n_follow_ups; i++) free(t->follow_ups[i]);
    free(t->follow_ups);
    t->follow_ups = NULL;
    t->n_follow_ups = 0;
    t->cap_follow_ups = 0;
}

static void tui_follow_up_add(Tui *t, const char *text) {
    if (!text || !*text) return;
    if (t->n_follow_ups == t->cap_follow_ups) {
        t->cap_follow_ups = t->cap_follow_ups ? t->cap_follow_ups * 2 : 4;
        t->follow_ups = xrealloc(t->follow_ups, (size_t)t->cap_follow_ups * sizeof(char *));
    }
    t->follow_ups[t->n_follow_ups++] = xstrdup(text);
    char *note = xasprintf("[follow-up] queued: %s", text);
    pthread_mutex_lock(&t->mu);
    tui_add_block(t, BK_NOTICE, note);
    t->scroll_from_bottom = 0;
    t->dirty = 1;
    pthread_mutex_unlock(&t->mu);
    free(note);
    tui_wake(t);
}

static char *tui_follow_up_pop_first(Tui *t) {
    if (t->n_follow_ups <= 0) return NULL;
    char *out = t->follow_ups[0];
    memmove(&t->follow_ups[0], &t->follow_ups[1], (size_t)(t->n_follow_ups - 1) * sizeof(char *));
    t->n_follow_ups--;
    return out;
}

static char *tui_follow_up_pop_last(Tui *t) {
    if (t->n_follow_ups <= 0) return NULL;
    return t->follow_ups[--t->n_follow_ups];
}

/* 提交当前输入；返回 0 继续，1 退出 */
static int tui_submit_input(Tui *t) {
    int literal = t->input.len > 0 && (t->input.data[0] == ' ' || t->input.data[0] == '\t');
    char *trimmed = trim_dup(t->input.data ? t->input.data : "");
    if (!*trimmed) { free(trimmed); return 0; }
    const char *cwd = t->a->cfg.workdir && *t->a->cfg.workdir ? t->a->cfg.workdir : ".";
    int trusted = repl_session_trusted(t->a);
    if (t->turn_running) {
        /* 运行中：排队到下个模型步骤 */
        if (trimmed[0] == '/' && !starts_with(trimmed, "//")) {
            tui_append_command_output(t, "回合运行中不能执行斜杠命令；输入文本会作为 steer 排队。");
            free(trimmed);
            input_set(t, "");
            return 0;
        }
        agent_queue_user_text(t->a, trimmed);
        pthread_mutex_lock(&t->mu);
        t->queued_steers++;
        char *note = xasprintf("[steer] queued for the next step: %s", trimmed);
        tui_add_block(t, BK_NOTICE, note);
        free(note);
        t->scroll_from_bottom = 0;
        t->dirty = 1;
        pthread_mutex_unlock(&t->mu);
        free(trimmed);
        input_set(t, "");
        compl_clear(t);
        tui_wake(t);
        return 0;
    }
    char *orig_trimmed = trim_dup(trimmed);
    /* 保存 shell 历史 */
    tui_hist_add(t, orig_trimmed);
    input_set(t, "");
    compl_clear(t);
    if (!literal && trimmed[0] == '!') {
        int so, se, fd;
        FILE *tmp;
        if (tui_capture_begin(t, &so, &se, &tmp, &fd)) {
            repl_shell_line(t->a, trimmed);
            char *out = tui_capture_end(so, se, tmp, fd);
            pthread_mutex_lock(&t->mu);
            tui_add_block(t, BK_COMMAND, out ? out : "");
            t->scroll_from_bottom = 0;
            pthread_mutex_unlock(&t->mu);
            free(out);
        }
        free(trimmed);
        free(orig_trimmed);
        return 0;
    }
    if (!literal && trimmed[0] == '/') {
        /* 先判断是否内置/TUI 命令；否则尝试用户命令/技能展开 */
        char *copy = xstrdup(trimmed);
        char *save = NULL;
        char *cmd = strtok_r(copy, " \t", &save);
        int known = 0;
        if (cmd) {
            for (int i = 0; TUI_COMMANDS[i].name; i++) {
                if (strcmp(cmd, TUI_COMMANDS[i].name) == 0) { known = 1; break; }
            }
        }
        free(copy);
        if (known) {
            int cont = tui_handle_slash(t, trimmed);
            free(trimmed);
            free(orig_trimmed);
            return cont ? 0 : 1;
        }
        char *expanded = session_expand_command(cwd, trimmed, trusted);
        if (expanded) {
            /* 替换 trimmed 为展开文本，继续作为消息发送 */
            free(trimmed);
            trimmed = expanded;
        } else if (tui_looks_like_command(trimmed)) {
            /* 未知斜杠命令：像管道模式一样提示，不发送；路径等非命令文本照常发给模型 */
            size_t n = 0;
            while (trimmed[n] && !isspace((unsigned char)trimmed[n])) n++;
            char *tok = str_dup_n(trimmed, n);
            char *msg = xasprintf("No command %s. Type /help for the list; a space first sends it to the model.", tok);
            tui_append_command_output(t, msg);
            free(msg);
            free(tok);
            free(trimmed);
            free(orig_trimmed);
            return 0;
        }
    } else if (!literal && trimmed[0] != '/') {
        char *expanded = session_expand_inline_skills(cwd, trimmed, trusted);
        if (expanded) {
            free(trimmed);
            trimmed = expanded;
        }
    }
    /* 附件图片路径识别 */
    int nimages = 0;
    char **images = repl_extract_images(cwd, trimmed, &nimages);
    if (nimages > 8) {
        tui_append_command_output(t, "Only 8 images can be attached per message; extra images were ignored.");
        for (int i = 8; i < nimages; i++) free(images[i]);
        nimages = 8;
    }
    char *submit_text = NULL;
    if (j_len(t->a->items) == 0) {
        int include_project = j_get_bool(t->a->cfg.raw, "project_instructions", 0);
        char *ctx = session_context_block(cwd, include_project);
        submit_text = xasprintf("%s%s", ctx, trimmed);
        free(ctx);
    } else {
        submit_text = xstrdup(trimmed);
    }
    /* 在对话区显示用户消息（不含 context 前缀） */
    pthread_mutex_lock(&t->mu);
    tui_add_block(t, BK_USER, trimmed);
    for (int i = 0; i < nimages; i++) {
        char *note = xasprintf("[image] %s", images[i]);
        tui_add_block(t, BK_NOTICE, note);
        free(note);
    }
    t->scroll_from_bottom = 0;
    pthread_mutex_unlock(&t->mu);
    free(trimmed);
    free(orig_trimmed);
    tui_start_turn(t, submit_text, images, nimages);
    free(submit_text);
    return 0;
}

/* ------------------------------------------------------------------ 按键总处理 */

/* ------------------------------------------------------------------ 快捷键配置与动作 */

typedef struct { const char *id; const char *defaults; } ActionDef;
static const ActionDef TUI_ACTIONS[] = {
    {"app.interrupt", "escape"},
    {"app.clear", "ctrl+c"},
    {"app.exit", "ctrl+d"},
    {"app.suspend", "ctrl+z"},
    {"app.editor.external", "ctrl+g"},
    {"app.model.select", "alt+p"},
    {"app.tools.expand", "ctrl+o"},
    {"app.message.followUp", "alt+enter"},
    {"app.message.dequeue", "alt+up"},
    {"app.thinking.toggle", "ctrl+t"},
    {"tui.altScreen.pageUp", "pageup"},
    {"tui.altScreen.pageDown", "pagedown"},
    {"tui.altScreen.search", "ctrl+f"},
    {"app.session.new", ""},
    {"app.session.fork", ""},
    {"app.session.resume", ""},
    {NULL, NULL}
};

static int action_def_find(const char *id) {
    for (int i = 0; TUI_ACTIONS[i].id; i++) if (strcmp(TUI_ACTIONS[i].id, id) == 0) return i;
    return -1;
}

static KeySpec parse_key_spec(const char *raw) {
    KeySpec sp;
    memset(&sp, 0, sizeof(sp));
    if (!raw) return sp;
    while (*raw == ' ') raw++;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", raw);
    char *parts[8];
    int np = 0;
    char *p = buf;
    while (np < 8) {
        parts[np++] = p;
        char *plus = strchr(p, '+');
        if (!plus) break;
        if (plus[1] == '\0') { /* 末尾的 + 视为按键本身 */ break; }
        *plus = '\0';
        p = plus + 1;
    }
    if (np == 0) return sp;
    const char *key = parts[np - 1];
    for (int i = 0; i < np - 1; i++) {
        if (strcasecmp(parts[i], "ctrl") == 0 || strcasecmp(parts[i], "control") == 0) sp.ctrl = 1;
        else if (strcasecmp(parts[i], "alt") == 0 || strcasecmp(parts[i], "option") == 0 || strcasecmp(parts[i], "meta") == 0) sp.alt = 1;
        else if (strcasecmp(parts[i], "shift") == 0) sp.shift = 1;
        else if (strcasecmp(parts[i], "super") == 0 || strcasecmp(parts[i], "cmd") == 0 || strcasecmp(parts[i], "command") == 0) sp.super = 1;
    }
    if (strlen(key) == 1 && key[0] != '\0') {
        sp.kind = K_CHAR;
        sp.ch = (char)tolower((unsigned char)key[0]);
        sp.valid = 1;
        return sp;
    }
    if (strcasecmp(key, "escape") == 0 || strcasecmp(key, "esc") == 0) { sp.kind = K_ESC; sp.valid = 1; }
    else if (strcasecmp(key, "enter") == 0 || strcasecmp(key, "return") == 0) { sp.kind = K_ENTER; sp.valid = 1; }
    else if (strcasecmp(key, "tab") == 0) { sp.kind = K_TAB; sp.valid = 1; }
    else if (strcasecmp(key, "space") == 0) { sp.kind = K_CHAR; sp.ch = ' '; sp.valid = 1; }
    else if (strcasecmp(key, "backspace") == 0) { sp.kind = K_BACKSPACE; sp.valid = 1; }
    else if (strcasecmp(key, "delete") == 0 || strcasecmp(key, "del") == 0) { sp.kind = K_DELETE; sp.valid = 1; }
    else if (strcasecmp(key, "insert") == 0) { sp.kind = K_NONE; sp.valid = 0; }
    else if (strcasecmp(key, "home") == 0) { sp.kind = K_HOME; sp.valid = 1; }
    else if (strcasecmp(key, "end") == 0) { sp.kind = K_END; sp.valid = 1; }
    else if (strcasecmp(key, "pageup") == 0 || strcasecmp(key, "page-up") == 0) { sp.kind = K_PGUP; sp.valid = 1; }
    else if (strcasecmp(key, "pagedown") == 0 || strcasecmp(key, "page-down") == 0) { sp.kind = K_PGDN; sp.valid = 1; }
    else if (strcasecmp(key, "up") == 0) { sp.kind = K_UP; sp.valid = 1; }
    else if (strcasecmp(key, "down") == 0) { sp.kind = K_DOWN; sp.valid = 1; }
    else if (strcasecmp(key, "left") == 0) { sp.kind = K_LEFT; sp.valid = 1; }
    else if (strcasecmp(key, "right") == 0) { sp.kind = K_RIGHT; sp.valid = 1; }
    return sp;
}

static int key_matches_spec(const Key *k, const KeySpec *sp) {
    if (!sp->valid) return 0;
    if (sp->kind == K_CHAR) {
        if (sp->ctrl && !sp->alt) {
            if (k->kind == K_CTRL && k->ch[0] && (char)tolower((unsigned char)k->ch[0]) == sp->ch) return 1;
            return 0;
        }
        if (sp->alt && !sp->ctrl) {
            if (k->kind == K_ALT && k->ch[0] && (char)tolower((unsigned char)k->ch[0]) == sp->ch) return 1;
            return 0;
        }
        if (k->kind == K_CHAR && k->ch[0]) {
            if ((char)tolower((unsigned char)k->ch[0]) == sp->ch) return 1;
        }
        return 0;
    }
    if (sp->kind == K_ENTER) {
        if (sp->alt && k->kind == K_ALT_ENTER) return 1;
        if (!sp->alt && !sp->ctrl && (k->kind == K_ENTER || (sp->shift && k->kind == K_NEWLINE))) return 1;
        if (sp->ctrl && k->kind == K_NEWLINE) return 1;
        return 0;
    }
    if (sp->kind == K_UP || sp->kind == K_DOWN) {
        if ((sp->alt || sp->ctrl)) {
            if (sp->kind == K_UP && k->kind == K_ALT_UP) return 1;
            if (sp->kind == K_DOWN && k->kind == K_ALT_DOWN) return 1;
            return 0;
        }
        return k->kind == sp->kind;
    }
    if (sp->kind == K_LEFT || sp->kind == K_RIGHT) {
        if (sp->alt || sp->ctrl) {
            if (sp->kind == K_LEFT && k->kind == K_CTRL_LEFT) return 1;
            if (sp->kind == K_RIGHT && k->kind == K_CTRL_RIGHT) return 1;
            return 0;
        }
        return k->kind == sp->kind;
    }
    return k->kind == sp->kind;
}

static void keybindings_add_specs(Tui *t, const char *action, const Json *val) {
    BindAction *b = &t->binds[t->nbinds++];
    memset(b, 0, sizeof(*b));
    b->action = xstrdup(action);
    b->overridden = 1;
    if (!val) return;
    if (val->type == J_STR) {
        KeySpec sp = parse_key_spec(val->u.str);
        if (sp.valid) {
            b->keys = xmalloc(sizeof(KeySpec));
            b->keys[0] = sp;
            b->nkeys = 1;
        }
    } else if (val->type == J_ARR) {
        for (size_t i = 0; i < j_len(val); i++) {
            Json *it = j_arr_get(val, i);
            if (!it || it->type != J_STR) continue;
            KeySpec sp = parse_key_spec(it->u.str);
            if (!sp.valid) continue;
            b->keys = xrealloc(b->keys, (size_t)(b->nkeys + 1) * sizeof(KeySpec));
            b->keys[b->nkeys++] = sp;
        }
    }
}

static void tui_keybindings_free(Tui *t) {
    for (int i = 0; i < t->nbinds; i++) {
        free(t->binds[i].action);
        free(t->binds[i].keys);
    }
    free(t->binds);
    t->binds = NULL;
    t->nbinds = 0;
}

static void tui_keybindings_load(Tui *t) {
    tui_keybindings_free(t);
    char *home = sl_home();
    char *path = path_join(home, "keybindings.json");
    free(home);
    Json *j = config_read_json(path);
    free(path);
    if (!j || j->type != J_OBJ) { j_free(j); return; }
    for (size_t i = 0; i < j_len(j); i++) {
        const char *action = j->u.obj.mem[i].key;
        if (action_def_find(action) < 0) continue;
        int exists = 0;
        for (int k = 0; k < t->nbinds; k++) if (strcmp(t->binds[k].action, action) == 0) exists = 1;
        if (exists) continue;
        t->binds = xrealloc(t->binds, (size_t)(t->nbinds + 1) * sizeof(BindAction));
        keybindings_add_specs(t, action, j->u.obj.mem[i].val);
    }
    j_free(j);
}

static int action_has_override(Tui *t, const char *action) {
    for (int i = 0; i < t->nbinds; i++) if (strcmp(t->binds[i].action, action) == 0) return 1;
    return 0;
}

static int defaults_match_key(const char *defaults, const Key *k) {
    if (!defaults || !*defaults) return 0;
    char *copy = xstrdup(defaults);
    char *save = NULL;
    int hit = 0;
    for (char *tok = strtok_r(copy, ",", &save); tok && !hit; tok = strtok_r(NULL, ",", &save)) {
        KeySpec sp = parse_key_spec(tok);
        if (key_matches_spec(k, &sp)) hit = 1;
    }
    free(copy);
    return hit;
}

/* 返回 0 无动作，1 命中自定义绑定（action_out 非空），2 命中的默认键已被覆盖（应吞掉） */
static int tui_action_lookup(Tui *t, const Key *k, const char **action_out) {
    for (int i = 0; i < t->nbinds; i++) {
        BindAction *b = &t->binds[i];
        for (int kk = 0; kk < b->nkeys; kk++) {
            if (key_matches_spec(k, &b->keys[kk])) {
                *action_out = b->action;
                return 1;
            }
        }
    }
    for (int i = 0; TUI_ACTIONS[i].id; i++) {
        if (!action_has_override(t, TUI_ACTIONS[i].id)) continue;
        if (defaults_match_key(TUI_ACTIONS[i].defaults, k)) return 2;
    }
    return 0;
}

static int tui_queue_follow_up_from_input(Tui *t) {
    char *trimmed = trim_dup(t->input.data ? t->input.data : "");
    int handled = 0;
    if (*trimmed) {
        if (trimmed[0] == '/') {
            tui_append_command_output(t, "回合运行中不能执行斜杠命令；Alt-Enter 只排队普通 follow-up 消息。");
        } else {
            tui_hist_add(t, trimmed);
            tui_follow_up_add(t, trimmed);
            input_set(t, "");
            compl_clear(t);
        }
        handled = 1;
    }
    free(trimmed);
    return handled;
}

static int tui_restore_queued_to_input(Tui *t) {
    char *restored = tui_follow_up_pop_last(t);
    if (!restored) restored = agent_dequeue_steer(t->a);
    if (!restored) return 0;
    if (t->input.len > 0) input_insert_bytes(t, "\n", 1);
    input_insert_text(t, restored);
    free(restored);
    tui_append_command_output(t, "已将排队消息取回输入框。");
    t->dirty = 1;
    return 1;
}

static void tui_action_clear_input(Tui *t) {
    if (t->compl.active) {
        t->compl.dismissed = 1;
        compl_clear(t);
    }
    input_set(t, "");
    t->dirty = 1;
}

static void tui_action_toggle_thinking(Tui *t) {
    if (strcmp(t->show_thinking, "titles") == 0) snprintf(t->show_thinking, sizeof(t->show_thinking), "full");
    else if (strcmp(t->show_thinking, "full") == 0) snprintf(t->show_thinking, sizeof(t->show_thinking), "off");
    else snprintf(t->show_thinking, sizeof(t->show_thinking), "titles");
    tui_setting_set("show_thinking", t->show_thinking);
    char *msg = xasprintf("thinking display set to %s", t->show_thinking);
    tui_append_command_output(t, msg);
    free(msg);
    t->dirty = 1;
}

static void tui_action_page(Tui *t, int up) {
    int step = t->last_conv_h > 2 ? t->last_conv_h / 2 : 1;
    if (up) {
        t->scroll_from_bottom += step;
        if (t->scroll_from_bottom > t->max_scroll) t->scroll_from_bottom = t->max_scroll;
    } else {
        t->scroll_from_bottom -= step;
        if (t->scroll_from_bottom < 0) t->scroll_from_bottom = 0;
    }
    t->dirty = 1;
}

static void tui_action_start_search(Tui *t) {
    t->find_active = 1;
    t->find_count = 0;
    t->find_sel = 0;
    sb_reset(&t->find_query);
    t->dirty = 1;
}

static void tui_action_dispatch(Tui *t, const char *action) {
    if (!action) return;
    if (strcmp(action, "app.interrupt") == 0) {
        if (t->turn_running) {
            agent_request_cancel();
            pthread_mutex_lock(&t->mu);
            tui_add_block(t, BK_NOTICE, "正在中断当前回合…");
            t->dirty = 1;
            pthread_mutex_unlock(&t->mu);
        } else {
            tui_action_clear_input(t);
        }
    } else if (strcmp(action, "app.clear") == 0) {
        if (t->turn_running) {
            agent_request_cancel();
            pthread_mutex_lock(&t->mu);
            tui_add_block(t, BK_NOTICE, "正在中断当前回合…");
            t->dirty = 1;
            pthread_mutex_unlock(&t->mu);
        } else {
            tui_action_clear_input(t);
        }
    } else if (strcmp(action, "app.exit") == 0) {
        if (t->input.len > 0) {
            input_delete(t);
        } else if (t->turn_running) {
            if (t->quit_armed) {
                agent_request_cancel();
                t->exit_requested = 1;
            } else {
                t->quit_armed = 1;
                tui_append_command_output(t, "回合仍在运行：再按一次退出，或按 Ctrl-C 停止。");
            }
        } else {
            t->exit_requested = 1;
        }
    } else if (strcmp(action, "app.suspend") == 0) {
        tui_term_suspend(t);
        signal(SIGTSTP, SIG_DFL);
        raise(SIGTSTP);
        tui_term_resume(t);
    } else if (strcmp(action, "app.editor.external") == 0) {
        tui_edit_external(t);
    } else if (strcmp(action, "app.model.select") == 0) {
        if (!t->turn_running) tui_model_picker(t);
    } else if (strcmp(action, "app.tools.expand") == 0) {
        t->expand_outputs = !t->expand_outputs;
        t->dirty = 1;
    } else if (strcmp(action, "app.message.followUp") == 0) {
        if (t->turn_running) tui_queue_follow_up_from_input(t);
        else input_insert_bytes(t, "\n", 1);
    } else if (strcmp(action, "app.message.dequeue") == 0) {
        if (!tui_restore_queued_to_input(t)) tui_jump_user(t, -1);
    } else if (strcmp(action, "app.thinking.toggle") == 0) {
        tui_action_toggle_thinking(t);
    } else if (strcmp(action, "tui.altScreen.pageUp") == 0) {
        tui_action_page(t, 1);
    } else if (strcmp(action, "tui.altScreen.pageDown") == 0) {
        tui_action_page(t, 0);
    } else if (strcmp(action, "tui.altScreen.search") == 0) {
        tui_action_start_search(t);
    } else if (strcmp(action, "app.session.new") == 0) {
        if (!t->turn_running) tui_new_session(t, "");
    } else if (strcmp(action, "app.session.fork") == 0) {
        if (!t->turn_running) tui_fork_session(t);
    } else if (strcmp(action, "app.session.resume") == 0) {
        if (!t->turn_running) tui_resume_picker(t);
    }
}

static int handle_key_normal(Tui *t, Key *k) {
    if (t->qq.active && !t->qq.result) {
        handle_question_key(t, k);
        return 0;
    }
    if (t->search_hist_active || t->find_active) {
        handle_search_key(t, k);
        return 0;
    }
    if (k->kind == K_MOUSE) {
        if (k->wheel) {
            int step = t->wheel_lines > 0 ? t->wheel_lines : 3;
            if (t->turn_running) {
                /* 滚动时也允许查看历史 */
            }
            t->scroll_from_bottom += (k->wheel > 0 ? step : -step);
            if (t->scroll_from_bottom < 0) t->scroll_from_bottom = 0;
            if (t->scroll_from_bottom > t->max_scroll) t->scroll_from_bottom = t->max_scroll;
            t->dirty = 1;
        }
        return 0;
    }
    {
        const char *action = NULL;
        int ar = tui_action_lookup(t, k, &action);
        if (ar == 1) { tui_action_dispatch(t, action); return 0; }
        if (ar == 2) return 0;
    }
    if (t->ctrl_x_pending) {
        t->ctrl_x_pending = 0;
        if (k->kind == K_CTRL && k->ch[0] == 'e') {
            tui_edit_external(t);
            return 0;
        }
        /* 继续处理这个键 */
    }
    if (k->kind == K_CTRL) {
        char c = k->ch[0];
        if (c == 'c') {
            if (t->turn_running) {
                agent_request_cancel();
                pthread_mutex_lock(&t->mu);
                tui_add_block(t, BK_NOTICE, "正在中断当前回合…");
                t->dirty = 1;
                pthread_mutex_unlock(&t->mu);
            } else if (t->input.len > 0) {
                /* 与旧行编辑一致：打印 ^C 提示后清空当前输入 */
                input_set(t, "");
                t->compl.dismissed = 1;
                compl_clear(t);
                tui_append_command_output(t, "^C");
            } else {
                input_set(t, "");
            }
            return 0;
        }
        if (c == 'd') {
            if (t->input.len > 0) {
                input_delete(t);
            } else if (t->turn_running) {
                if (t->quit_armed) {
                    agent_request_cancel();
                    t->exit_requested = 1;
                } else {
                    t->quit_armed = 1;
                    tui_append_command_output(t, "回合仍在运行：再按一次 Ctrl-D 停止并退出，或按 Ctrl-C 停止。");
                }
            } else {
                t->exit_requested = 1;
            }
            return 0;
        }
        if (c == 'a') { input_home(t); return 0; }
        if (c == 'e') { input_end(t); return 0; }
        if (c == 'k') {
            if (t->cursor < t->input.len) {
                t->input.len = t->cursor;
                if (t->input.data) t->input.data[t->cursor] = '\0';
                t->dirty = 1;
            }
            return 0;
        }
        if (c == 'u') {
            if (t->cursor > 0) {
                memmove(t->input.data, t->input.data + t->cursor, t->input.len - t->cursor);
                t->input.len -= t->cursor;
                t->input.data[t->input.len] = '\0';
                t->cursor = 0;
                t->dirty = 1;
            }
            return 0;
        }
        if (c == 'w') { input_kill_word(t); return 0; }
        if (c == 'l') { t->dirty = 1; return 0; }
        if (c == 'o') { t->expand_outputs = !t->expand_outputs; t->dirty = 1; return 0; }
        if (c == 'r') { tui_hist_search_start(t); return 0; }
        if (c == 'f') {
            tui_action_start_search(t);
            return 0;
        }
        if (c == 't') {
            tui_action_toggle_thinking(t);
            return 0;
        }
        if (c == 'x') { t->ctrl_x_pending = 1; return 0; }
        if (c == 'g') { tui_edit_external(t); return 0; }
        if (c == 'v') {
            char *err = NULL;
            char *ins = repl_paste_image(t->a, &err);
            if (ins && *ins) input_insert_text(t, ins);
            else if (err) tui_append_command_output(t, err);
            free(ins);
            free(err);
            return 0;
        }
        if (c == 'z') {
            tui_term_suspend(t);
            signal(SIGTSTP, SIG_DFL);
            raise(SIGTSTP);
            tui_term_resume(t);
            return 0;
        }
        if (c == 'j') {
            input_insert_bytes(t, "\n", 1);
            return 0;
        }
        return 0;
    }
    if (k->kind == K_ALT) {
        char c = k->ch[0];
        if (c == 'p') {
            if (!t->turn_running) tui_model_picker(t);
            return 0;
        }
        if (c == 'b') { input_word_left(t); return 0; }
        if (c == 'f') { input_word_right(t); return 0; }
        if (c == 'd') { input_kill_word(t); return 0; }
        return 0;
    }
    if (k->kind == K_ALT_UP) {
        if (!tui_restore_queued_to_input(t)) tui_jump_user(t, -1);
        return 0;
    }
    if (k->kind == K_ALT_DOWN) { tui_jump_user(t, 1); return 0; }
    if (k->kind == K_ESC) {
        if (t->compl.active) {
            t->compl.dismissed = 1;
            compl_clear(t);
            t->dirty = 1;
        } else if (t->turn_running) {
            agent_request_cancel();
            pthread_mutex_lock(&t->mu);
            tui_add_block(t, BK_NOTICE, "正在中断当前回合…");
            t->dirty = 1;
            pthread_mutex_unlock(&t->mu);
        } else if (t->input.len > 0) {
            input_set(t, "");
        } else {
            t->scroll_from_bottom = 0;
            t->dirty = 1;
        }
        return 0;
    }
    if (k->kind == K_ALT_ENTER && t->turn_running) {
        tui_queue_follow_up_from_input(t);
        return 0;
    }
    if (k->kind == K_ALT_ENTER || k->kind == K_NEWLINE) {
        input_insert_bytes(t, "\n", 1);
        return 0;
    }
    if (k->kind == K_TAB || k->kind == K_BTAB) {
        update_completion(t);
        if (t->compl.active) {
            if (k->kind == K_BTAB) {
                t->compl.sel = (t->compl.sel + t->compl.count - 1) % t->compl.count;
            } else {
                /* Tab 接受当前候选；目录保持补全打开以继续输入 */
                int keep = compl_accept(t);
                if (keep) {
                    t->compl.dismissed = 0;
                    update_completion(t);
                }
            }
            t->dirty = 1;
        }
        return 0;
    }
    if (k->kind == K_UP) {
        if (t->compl.active && t->compl.count > 0) {
            t->compl.sel = (t->compl.sel + t->compl.count - 1) % t->compl.count;
            t->dirty = 1;
            return 0;
        }
        if (!move_cursor_vertical(t, -1)) {
            history_prev(t);
        }
        return 0;
    }
    if (k->kind == K_DOWN) {
        if (t->compl.active && t->compl.count > 0) {
            t->compl.sel = (t->compl.sel + 1) % t->compl.count;
            t->dirty = 1;
            return 0;
        }
        if (!move_cursor_vertical(t, 1)) history_next(t);
        return 0;
    }
    if (k->kind == K_LEFT || k->kind == K_CTRL_LEFT) {
        if (k->kind == K_CTRL_LEFT) input_word_left(t);
        else { t->cursor = utf8_prev_cp(t->input.data ? t->input.data : "", t->cursor); t->dirty = 1; }
        return 0;
    }
    if (k->kind == K_RIGHT || k->kind == K_CTRL_RIGHT) {
        if (k->kind == K_CTRL_RIGHT) input_word_right(t);
        else { t->cursor = utf8_next_cp(t->input.data ? t->input.data : "", t->input.len, t->cursor); t->dirty = 1; }
        return 0;
    }
    if (k->kind == K_HOME) { input_home(t); return 0; }
    if (k->kind == K_END) { input_end(t); return 0; }
    if (k->kind == K_PGUP) {
        int step = t->last_conv_h > 2 ? t->last_conv_h / 2 : 1;
        t->scroll_from_bottom += step;
        if (t->scroll_from_bottom > t->max_scroll) t->scroll_from_bottom = t->max_scroll;
        t->dirty = 1;
        return 0;
    }
    if (k->kind == K_PGDN) {
        int step = t->last_conv_h > 2 ? t->last_conv_h / 2 : 1;
        t->scroll_from_bottom -= step;
        if (t->scroll_from_bottom < 0) t->scroll_from_bottom = 0;
        t->dirty = 1;
        return 0;
    }
    if (k->kind == K_BACKSPACE) { input_backspace(t); update_completion(t); return 0; }
    if (k->kind == K_DELETE) { input_delete(t); update_completion(t); return 0; }
    if (k->kind == K_PASTE) {
        input_insert_text(t, k->paste);
        update_completion(t);
        return 0;
    }
    if (k->kind == K_CHAR) {
        if (t->compl.active && t->compl.count > 0) {
            /* 输入字符继续过滤；若字符不在候选前缀内仍正常输入 */
        }
        input_insert_bytes(t, k->ch, strlen(k->ch));
        /* 空输入下的 ? 打开快捷键（不插入） */
        if (t->input.len == 1 && t->input.data[0] == '?' && !t->turn_running) {
            input_set(t, "");
            tui_shortcuts_modal(t);
            return 0;
        }
        update_completion(t);
        return 0;
    }
    if (k->kind == K_ENTER) {
        if (t->compl.active && t->compl.count > 0) {
            const char *val = t->compl.values[t->compl.sel];
            const char *cur = t->input.data ? t->input.data : "";
            size_t tstart = t->compl.token_start, tend = t->compl.token_end;
            char *token = str_dup_n(cur + tstart, tend - tstart);
            int same = strcmp(token, val) == 0;
            free(token);
            if (!same) {
                int keep = compl_accept(t);
                if (!keep) {
                    t->compl.dismissed = 1;
                    compl_clear(t);
                } else {
                    t->compl.dismissed = 0;
                    update_completion(t);
                }
                t->dirty = 1;
                return 0;
            }
            t->compl.dismissed = 1;
            compl_clear(t);
        }
        t->quit_armed = 0;
        return tui_submit_input(t);
    }
    return 0;
}

/* ------------------------------------------------------------------ 初始化与主循环 */

static void tui_load_settings(Tui *t) {
    Json *s = settings_read();
    const char *th = j_get_str(s, "theme");
    snprintf(t->theme, sizeof(t->theme), "%s", th && *th ? th : "dark");
    const char *st = j_get_str(s, "show_thinking");
    snprintf(t->show_thinking, sizeof(t->show_thinking), "%s", st && *st ? st : "titles");
    t->mouse_enabled = j_get(s, "mouse") ? j_get_bool(s, "mouse", 1) : 1;
    double wl = j_get_num(s, "tui_wheel_lines", 3);
    if (wl < 1) wl = 1;
    if (wl > 50) wl = 50;
    t->wheel_lines = (int)wl;
    t->expand_outputs = j_get_bool(s, "tui_expanded_outputs", 0);
    j_free(s);
    tui_keybindings_load(t);
    tui_apply_theme(t);
}

static void tui_banner(Tui *t) {
    SessionInfo info;
    memset(&info, 0, sizeof(info));
    session_read_info(t->a->root, &info);
    StrBuf sb;
    sb_init(&sb);
    sb_addf(&sb, "%s %s · session %s", SL_NAME, SL_VERSION, info.id ? info.id : "");
    if (info.worktree_branch && *info.worktree_branch) sb_addf(&sb, " · branch %s", info.worktree_branch);
    sb_addf(&sb, "\nworkdir %s", t->a->cfg.workdir ? t->a->cfg.workdir : "");
    if (t->a->cfg.api_base && *t->a->cfg.api_base) sb_addf(&sb, "\napi     %s", t->a->cfg.api_base);
    sb_add(&sb, "\n输入消息开始对话；/help 查看命令，? 查看快捷键，Ctrl-C 中断运行中的回合。");
    pthread_mutex_lock(&t->mu);
    tui_add_block(t, BK_NOTICE, sb.data ? sb.data : "");
    t->scroll_from_bottom = 0;
    pthread_mutex_unlock(&t->mu);
    sb_free(&sb);
    session_info_free(&info);
}

static void tui_install_callbacks(Tui *t) {
    t->a->log_stderr = 0;
    t->a->cb.delta = cb_delta;
    t->a->cb.tool_start = cb_tool_start;
    t->a->cb.tool_end = cb_tool_end;
    t->a->cb.tool_output = cb_tool_output;
    t->a->cb.retry = cb_retry;
    t->a->cb.usage = cb_usage;
    t->a->cb.context_edit = cb_context_edit;
    t->a->cb.compaction = cb_compaction;
    t->a->cb.model_call = (void (*)(long, void *))cb_model_call;
    t->a->cb.user_input = tui_user_input_cb;
    t->a->cb.ud = t;
}

int tui_run(Agent *a, const char *initial_message) {
    Tui *t = xcalloc(1, sizeof(Tui));
    t->a = a;
    pthread_mutex_init(&t->mu, NULL);
    pthread_cond_init(&t->qcond, NULL);
    sb_init(&t->input);
    sb_init(&t->search_query);
    sb_init(&t->find_query);
    t->wake_pipe[0] = t->wake_pipe[1] = -1;
    if (pipe(t->wake_pipe) == 0) {
        fcntl(t->wake_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(t->wake_pipe[1], F_SETFL, O_NONBLOCK);
    }
    t->live_assistant = t->live_thinking = -1;
    t->hist_pos = 0;
    t->scroll_from_bottom = 0;
    t->cursor = 0;
    tui_load_settings(t);
    tui_hist_load(t);
    t->hist_pos = t->nhist;
    stats_sync(t);
    {
        SessionInfo info;
        memset(&info, 0, sizeof(info));
        session_read_info(a->root, &info);
        t->session_id = info.id ? xstrdup(info.id) : xstrdup("");
        t->session_branch = info.worktree_branch ? xstrdup(info.worktree_branch) : xstrdup("");
        session_info_free(&info);
    }

    /* 安装 SIGWINCH，保存旧处理 */
    struct sigaction sa, old_winch;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = tui_on_winch;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGWINCH, &sa, &old_winch);

    tui_term_size(t);
    tui_raw_enter(t);
    tui_screen_enter(t);
    tui_request_background(t);
    tui_install_callbacks(t);
    tui_banner(t);
    tui_load_history_blocks(t);
    config_catalog_sync_later();
    if (initial_message && *initial_message) {
        input_set(t, initial_message);
        tui_submit_input(t);
    }
    while (!t->exit_requested) {
        qq_begin_if_needed(t);
        tui_finish_turn_if_done(t);
        if (t->exit_requested) break;
        render_frame(t);
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        pfds[nfds].fd = STDIN_FILENO;
        pfds[nfds].events = POLLIN;
        nfds++;
        if (t->wake_pipe[0] >= 0) {
            pfds[nfds].fd = t->wake_pipe[0];
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        int timeout = t->turn_running || t->search_hist_active || t->find_active ? 80 : 200;
        int pr = poll(pfds, nfds, timeout);
        if (g_tui_resize) {
            g_tui_resize = 0;
            tui_term_size(t);
            tui_apply_theme(t);
        }
        if (pr < 0) {
            if (errno == EINTR) {
                if (g_tui_resize) {
                    g_tui_resize = 0;
                    tui_term_size(t);
                    tui_apply_theme(t);
                }
                if (t->turn_running) {
                    if (t->qq.active && !t->qq.result) qq_finish(t, 1);
                    agent_request_cancel();
                } else {
                    agent_reset_cancel();
                }
                continue;
            }
            break;
        }
        if (pr > 0 && nfds > 1 && (pfds[1].revents & POLLIN)) {
            char tmp[128];
            while (read(t->wake_pipe[0], tmp, sizeof(tmp)) > 0) {}
        }
        if (pr > 0 && (pfds[0].revents & (POLLIN | POLLHUP))) {
            Key k = tui_read_key(t, 20);
            if (k.kind != K_NONE) {
                if (handle_key_normal(t, &k)) break;
            }
            free(k.paste);
            t->dirty = t->dirty ? 1 : 0;
            /* 重新计算补全弹窗 */
            if (!t->qq.active && !t->search_hist_active && !t->find_active && !t->turn_running) {
                size_t before = t->compl.count;
                (void)before;
                update_completion(t);
            }
            /* 运行中计时刷新 */
        } else if (t->turn_running) {
            t->dirty = t->dirty ? 1 : 0;
        }
        if (t->exit_requested) {
            if (t->turn_running) {
                agent_request_cancel();
                pthread_mutex_lock(&t->mu);
                if (t->qq.active && !t->qq.result) {
                    t->qq.result = xstrdup("{\"status\":\"skipped\"}");
                    t->qq.active = 0;
                    pthread_cond_broadcast(&t->qcond);
                }
                pthread_mutex_unlock(&t->mu);
                /* 等待 worker 结束 */
                for (int i = 0; i < 200; i++) {
                    tui_finish_turn_if_done(t);
                    if (!t->turn_running) break;
                    usleep(20000);
                }
            }
            break;
        }
    }
    /* 清理运行中的 worker */
    if (t->turn_running) {
        agent_request_cancel();
        if (t->qq.active && !t->qq.result) {
            pthread_mutex_lock(&t->mu);
            t->qq.result = xstrdup("{\"status\":\"skipped\"}");
            t->qq.active = 0;
            pthread_cond_broadcast(&t->qcond);
            pthread_mutex_unlock(&t->mu);
        }
        if (t->worker_started) pthread_join(t->worker, NULL);
        pthread_mutex_lock(&t->mu);
        t->worker_started = 0;
        t->turn_running = 0;
        free(t->turn_status);
        free(t->turn_summary);
        pthread_mutex_unlock(&t->mu);
    }
    tui_term_suspend(t);
    sigaction(SIGWINCH, &old_winch, NULL);
    agent_session_end(a);
    /* 清理 */
    for (int i = 0; i < t->nblocks; i++) block_free(&t->blocks[i]);
    free(t->blocks);
    vlines_clear(t);
    free(t->vlines);
    compl_clear(t);
    qq_free_questions(t);
    free(t->qq_saved_input);
    free(t->qq.result);
    if (t->qq.answers) j_free(t->qq.answers);
    free(t->turn_status);
    free(t->turn_summary);
    tui_hist_free(t);
    free(t->search_orig);
    sb_free(&t->search_query);
    sb_free(&t->find_query);
    sb_free(&t->input);
    free(t->session_id);
    free(t->session_branch);
    for (int i = 0; i < t->prev_n; i++) free(t->prev_rows[i]);
    free(t->prev_rows);
    free(t->find_hits);
    tui_follow_up_clear(t);
    free(t->pick.matches);
    free(t->pick.query);
    free(t->settings.matches);
    free(t->settings.query);
    tui_keybindings_free(t);
    if (t->wake_pipe[0] >= 0) close(t->wake_pipe[0]);
    if (t->wake_pipe[1] >= 0) close(t->wake_pipe[1]);
    pthread_cond_destroy(&t->qcond);
    pthread_mutex_destroy(&t->mu);
    free(t);
    return 0;
}
