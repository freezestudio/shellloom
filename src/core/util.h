/* shellloom — 通用工具：内存、字符串、文件、路径、时间与进程辅助。 */
#ifndef SHELLLOOM_UTIL_H
#define SHELLLOOM_UTIL_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#define SL_NAME "shellloom"
#define SL_VERSION "0.1.0"

void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t sz);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
/* 返回不超过 max_bytes 且不切断 UTF-8 字符的前缀长度/副本。 */
size_t utf8_truncate_len(const char *s, size_t max_bytes);
char *utf8_truncate_dup(const char *s, size_t max_bytes);
/* 已知前缀长度时，去掉末尾不完整的 UTF-8 序列。 */
size_t utf8_trim_len(const char *s, size_t len);
char *xasprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

void sb_init(StrBuf *sb);
void sb_free(StrBuf *sb);
void sb_reset(StrBuf *sb);
void sb_reserve(StrBuf *sb, size_t extra);
void sb_addn(StrBuf *sb, const char *s, size_t n);
void sb_add(StrBuf *sb, const char *s);
void sb_addch(StrBuf *sb, char c);
void sb_addf(StrBuf *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
char *sb_detach(StrBuf *sb);

char *read_file(const char *path, size_t *len_out);
int write_file(const char *path, const char *data, size_t len);
int write_file_atomic(const char *path, const char *data, size_t len, int mode);
int file_exists(const char *path);
int is_dir(const char *path);
int mkdir_p(const char *path, int mode);
char *path_join(const char *a, const char *b);
char *path_dirname(const char *path);
const char *path_basename(const char *path);
char *home_dir(void);
char *sl_home(void);
int copy_file(const char *src, const char *dst);
int rm_rf(const char *path);
int file_size(const char *path);

double now_ts(void);
double mono_now(void);
void random_bytes(void *buf, size_t n);
void random_hex(char *out, size_t nbytes);
char *uuid_dashed_from_hex(const char *hex32);
void format_commas(long long v, char *out, size_t n);
char *str_replace_all(const char *s, const char *from, const char *to);
char *trim_dup(const char *s);
int starts_with(const char *s, const char *prefix);
int ends_with(const char *s, const char *suffix);
char *str_lower_dup(const char *s);
void html_escape(StrBuf *out, const char *s);
int run_capture(char *const argv[], const char *cwd, char **out, size_t *out_len);
/* 同 run_capture，但合并 stderr 且 stdin 接 /dev/null（交互式 !command 使用）。 */
int run_capture_merged(char *const argv[], const char *cwd, char **out, size_t *out_len);
char *git_root(const char *cwd);
int is_tty(FILE *f);

#endif
