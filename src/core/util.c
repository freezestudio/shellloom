#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "shellloom: out of memory\n");
        abort();
    }
    return p;
}

void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (!p) {
        fprintf(stderr, "shellloom: out of memory\n");
        abort();
    }
    return p;
}

void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "shellloom: out of memory\n");
        abort();
    }
    return q;
}

char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

char *xstrndup(const char *s, size_t n) {
    if (!s) s = "";
    size_t len = 0;
    while (len < n && s[len]) len++;
    char *p = xmalloc(len + 1);
    memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static size_t utf8_char_width(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

size_t utf8_trim_len(const char *s, size_t len) {
    if (!s || len == 0) return 0;
    size_t back = 1;
    while (back <= 4 && back <= len) {
        unsigned char c = (unsigned char)s[len - back];
        if ((c & 0xC0) != 0x80) {
            size_t w = utf8_char_width(c);
            if (back < w) return len - back;
            return len;
        }
        back++;
    }
    return len;
}

size_t utf8_truncate_len(const char *s, size_t max_bytes) {
    if (!s) return 0;
    size_t len = strlen(s);
    size_t i = 0;
    while (i < len) {
        size_t w = utf8_char_width((unsigned char)s[i]);
        if (i + w > max_bytes || i + w > len) break;
        i += w;
    }
    return i;
}

char *utf8_truncate_dup(const char *s, size_t max_bytes) {
    if (!s) s = "";
    return xstrndup(s, utf8_truncate_len(s, max_bytes));
}

char *xasprintf(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    char *out = xmalloc((size_t)n + 1);
    vsnprintf(out, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    return out;
}

void sb_init(StrBuf *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

void sb_reset(StrBuf *sb) {
    sb->len = 0;
    if (sb->data) sb->data[0] = '\0';
}

void sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return;
    size_t cap = sb->cap ? sb->cap : 64;
    while (cap < sb->len + extra + 1) cap *= 2;
    sb->data = xrealloc(sb->data, cap);
    sb->cap = cap;
}

void sb_addn(StrBuf *sb, const char *s, size_t n) {
    sb_reserve(sb, n);
    if (n) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

void sb_add(StrBuf *sb, const char *s) {
    if (!s) return;
    sb_addn(sb, s, strlen(s));
}

void sb_addch(StrBuf *sb, char c) {
    sb_reserve(sb, 1);
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

void sb_addf(StrBuf *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    sb_reserve(sb, (size_t)n);
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap2);
    sb->len += (size_t)n;
    va_end(ap2);
}

char *sb_detach(StrBuf *sb) {
    if (!sb->data) {
        char *empty = xstrdup("");
        sb_init(sb);
        return empty;
    }
    char *out = sb->data;
    sb_init(sb);
    return out;
}

char *read_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = xmalloc((size_t)sz + 1);
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    if (len_out) *len_out = got;
    return buf;
}

int write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

int write_file_atomic(const char *path, const char *data, size_t len, int mode) {
    char *tmp = xasprintf("%s.tmp.%d", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode ? mode : 0644);
    if (fd < 0) {
        free(tmp);
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            free(tmp);
            return -1;
        }
        off += (size_t)n;
    }
    if (mode) (void)fchmod(fd, (mode_t)mode);
    if (close(fd) != 0) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int file_size(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (int)st.st_size;
}

int mkdir_p(const char *path, int mode) {
    if (!path || !*path) return -1;
    char *tmp = xstrdup(path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, (mode_t)mode) != 0 && errno != EEXIST) {
                free(tmp);
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, (mode_t)mode) != 0 && errno != EEXIST) {
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

char *path_join(const char *a, const char *b) {
    if (!a || !*a) return xstrdup(b ? b : "");
    if (!b || !*b) return xstrdup(a);
    if (b[0] == '/') return xstrdup(b);
    size_t na = strlen(a);
    if (a[na - 1] == '/') return xasprintf("%s%s", a, b);
    return xasprintf("%s/%s", a, b);
}

char *path_dirname(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) return xstrdup(".");
    if (slash == path) return xstrdup("/");
    return xstrndup(path, (size_t)(slash - path));
}

const char *path_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

char *home_dir(void) {
    const char *h = getenv("HOME");
    if (!h || !*h) h = ".";
    return xstrdup(h);
}

char *sl_home(void) {
    char *home = NULL;
    const char *env = getenv("SHELLLOOM_HOME");
    if (env && *env) {
        home = xstrdup(env);
    } else {
        char *h = home_dir();
        home = path_join(h, ".shellloom");
        free(h);
    }
    mkdir_p(home, 0700);
    (void)chmod(home, 0700);
    return home;
}

int copy_file(const char *src, const char *dst) {
    size_t len = 0;
    char *data = read_file(src, &len);
    if (!data) return -1;
    int rc = write_file_atomic(dst, data, len, 0644);
    free(data);
    return rc;
}

static int rm_rf_inner(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return unlink(path) == 0 ? 0 : -1;
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char *child = path_join(path, ent->d_name);
        if (rm_rf_inner(child) != 0) rc = -1;
        free(child);
    }
    closedir(d);
    if (rmdir(path) != 0) rc = -1;
    return rc;
}

int rm_rf(const char *path) {
    if (!path || !*path || strcmp(path, "/") == 0) return -1;
    return rm_rf_inner(path);
}

double now_ts(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

double mono_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void random_bytes(void *buf, size_t n) {
    unsigned char *p = buf;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < n) {
            ssize_t r = read(fd, p + got, n - got);
            if (r <= 0) {
                if (r < 0 && errno == EINTR) continue;
                break;
            }
            got += (size_t)r;
        }
        close(fd);
        if (got == n) return;
    }
    /* 退化路径：仅用于无法打开 /dev/urandom 的环境。 */
    struct timeval tv;
    gettimeofday(&tv, NULL);
    unsigned long seed = (unsigned long)tv.tv_sec * 1000003UL ^ (unsigned long)tv.tv_usec ^ (unsigned long)getpid();
    for (size_t i = 0; i < n; i++) {
        seed = seed * 6364136223846793005UL + 1442695040888963407UL;
        p[i] = (unsigned char)(seed >> 33);
    }
}

void random_hex(char *out, size_t nbytes) {
    static const char hex[] = "0123456789abcdef";
    unsigned char *buf = xmalloc(nbytes ? nbytes : 1);
    random_bytes(buf, nbytes);
    for (size_t i = 0; i < nbytes; i++) {
        out[i * 2] = hex[buf[i] >> 4];
        out[i * 2 + 1] = hex[buf[i] & 15];
    }
    out[nbytes * 2] = '\0';
    free(buf);
}

char *uuid_dashed_from_hex(const char *hex32) {
    size_t n = strlen(hex32);
    if (n != 32) return xstrdup(hex32);
    return xasprintf("%.8s-%.4s-%.4s-%.4s-%.12s", hex32, hex32 + 8, hex32 + 12, hex32 + 16, hex32 + 20);
}

void format_commas(long long v, char *out, size_t n) {
    char raw[32];
    int neg = v < 0;
    unsigned long long u = neg ? (unsigned long long)(-(v + 1)) + 1ULL : (unsigned long long)v;
    snprintf(raw, sizeof(raw), "%llu", u);
    size_t len = strlen(raw);
    StrBuf sb;
    sb_init(&sb);
    if (neg) sb_addch(&sb, '-');
    for (size_t i = 0; i < len; i++) {
        if (i > 0 && (len - i) % 3 == 0) sb_addch(&sb, ',');
        sb_addch(&sb, raw[i]);
    }
    snprintf(out, n, "%s", sb.data ? sb.data : "");
    sb_free(&sb);
}

char *str_replace_all(const char *s, const char *from, const char *to) {
    if (!from || !*from) return xstrdup(s);
    size_t fl = strlen(from), tl = strlen(to);
    StrBuf sb;
    sb_init(&sb);
    const char *p = s;
    while (1) {
        const char *hit = strstr(p, from);
        if (!hit) {
            sb_add(&sb, p);
            break;
        }
        sb_addn(&sb, p, (size_t)(hit - p));
        sb_addn(&sb, to, tl);
        p = hit + fl;
    }
    return sb_detach(&sb);
}

char *trim_dup(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    return xstrndup(s, n);
}

int starts_with(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

int ends_with(const char *s, const char *suffix) {
    size_t ns = strlen(s), nf = strlen(suffix);
    return ns >= nf && strcmp(s + ns - nf, suffix) == 0;
}

char *str_lower_dup(const char *s) {
    char *out = xstrdup(s);
    for (char *p = out; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    return out;
}

void html_escape(StrBuf *out, const char *s) {
    for (const char *p = s; p && *p; p++) {
        switch (*p) {
            case '&': sb_add(out, "&amp;"); break;
            case '<': sb_add(out, "&lt;"); break;
            case '>': sb_add(out, "&gt;"); break;
            case '"': sb_add(out, "&quot;"); break;
            case '\'': sb_add(out, "&#39;"); break;
            default: sb_addch(out, *p); break;
        }
    }
}

static int run_capture_impl(char *const argv[], const char *cwd, char **out, size_t *out_len, int merged) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        if (merged) {
            dup2(pipefd[1], STDERR_FILENO);
            int in = open("/dev/null", O_RDONLY);
            if (in >= 0) {
                dup2(in, STDIN_FILENO);
                if (in > 2) close(in);
            }
        } else {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
        }
        close(pipefd[1]);
        if (cwd && chdir(cwd) != 0) _exit(127);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    StrBuf sb;
    sb_init(&sb);
    char buf[4096];
    ssize_t n;
    while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) sb_addn(&sb, buf, (size_t)n);
    close(pipefd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (out) {
        if (out_len) *out_len = sb.len;
        *out = sb_detach(&sb);
    } else {
        sb_free(&sb);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int run_capture(char *const argv[], const char *cwd, char **out, size_t *out_len) {
    return run_capture_impl(argv, cwd, out, out_len, 0);
}

int run_capture_merged(char *const argv[], const char *cwd, char **out, size_t *out_len) {
    return run_capture_impl(argv, cwd, out, out_len, 1);
}

char *git_root(const char *cwd) {
    char *argv[] = {"git", "rev-parse", "--show-toplevel", NULL};
    char *out = NULL;
    size_t len = 0;
    int rc = run_capture(argv, cwd, &out, &len);
    if (rc != 0 || !out) {
        free(out);
        return NULL;
    }
    char *trimmed = trim_dup(out);
    free(out);
    if (!*trimmed) {
        free(trimmed);
        return NULL;
    }
    return trimmed;
}

int is_tty(FILE *f) {
    return isatty(fileno(f));
}
