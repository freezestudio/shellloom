/* shellloom — 最小逐轮文件快照：会话私有的影子 git 仓库 + snapshots.json 索引。 */
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "snapshot.h"
#include "config.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SNAPSHOT_MAX 100

static char *snap_git_dir(const char *session_dir) {
    return path_join(session_dir, ".state/snapshots.git");
}

static char *snap_index_path(const char *session_dir) {
    return path_join(session_dir, ".state/snapshots.json");
}

static char *snap_disabled_path(const char *session_dir) {
    return path_join(session_dir, ".state/snapshots.disabled");
}

static void snap_mark_disabled(const char *session_dir) {
    char *p = snap_disabled_path(session_dir);
    write_file(p, "disabled\n", 9);
    free(p);
}

static int snap_commit_valid(const char *s) {
    if (!s) return 0;
    size_t n = strlen(s);
    if (n != 40 && n != 64) return 0;
    for (size_t i = 0; i < n; i++) if (!isxdigit((unsigned char)s[i])) return 0;
    return 1;
}

static int snap_path_safe(const char *p) {
    if (!p || !*p || p[0] == '/') return 0;
    const char *s = p;
    while (*s) {
        const char *slash = strchr(s, '/');
        size_t len = slash ? (size_t)(slash - s) : strlen(s);
        if (len == 2 && s[0] == '.' && s[1] == '.') return 0;
        if (!slash) break;
        s = slash + 1;
    }
    return 1;
}

/* 运行 git 命令；use_wt 控制是否显式带 --work-tree（init/config 时不需要）。 */
static int git_run(const char *gdir, const char *wdir, int use_wt, char *const extra[],
                   char **out, size_t *out_len) {
    int n = 0;
    while (extra && extra[n]) n++;
    char **argv = xcalloc((size_t)(n + 12), sizeof(char *));
    int k = 0;
    argv[k++] = (char *)"git";
    argv[k++] = (char *)"-c";
    argv[k++] = (char *)"core.fsmonitor=false";
    argv[k++] = (char *)"-c";
    argv[k++] = (char *)"core.quotePath=false";
    char *gd = xasprintf("--git-dir=%s", gdir);
    argv[k++] = gd;
    char *wt = NULL;
    if (use_wt && wdir && *wdir) {
        wt = xasprintf("--work-tree=%s", wdir);
        argv[k++] = wt;
    }
    for (int i = 0; i < n; i++) argv[k++] = extra[i];
    argv[k] = NULL;
    char *o = NULL;
    size_t ol = 0;
    int rc = run_capture(argv, (use_wt && wdir && *wdir) ? wdir : NULL, &o, &ol);
    if (out) *out = o;
    else free(o);
    if (out_len) *out_len = ol;
    free(gd);
    free(wt);
    free(argv);
    return rc;
}

static int git_ok(const char *gdir, const char *wdir, int use_wt, char *const extra[]) {
    return git_run(gdir, wdir, use_wt, extra, NULL, NULL) == 0;
}

static int snap_ensure_repo(const char *session_dir, const char *gdir, const char *wdir) {
    char *disabled = snap_disabled_path(session_dir);
    if (file_exists(disabled)) {
        free(disabled);
        return -1;
    }
    free(disabled);
    char *head = path_join(gdir, "HEAD");
    int exists = file_exists(head);
    free(head);
    if (!exists) {
        char *parent = path_dirname(gdir);
        mkdir_p(parent, 0700);
        free(parent);
        mkdir_p(gdir, 0700);
        char *init_args[] = {(char *)"init", (char *)"-q", NULL};
        if (!git_ok(gdir, wdir, 0, init_args)) {
            snap_mark_disabled(session_dir);
            return -1;
        }
        char *cfg_bare[] = {(char *)"config", (char *)"core.bare", (char *)"false", NULL};
        char *cfg_wt[] = {(char *)"config", (char *)"core.worktree", (char *)wdir, NULL};
        char *cfg_name[] = {(char *)"config", (char *)"user.name", (char *)"shellloom", NULL};
        char *cfg_email[] = {(char *)"config", (char *)"user.email", (char *)"shellloom@localhost", NULL};
        char *cfg_gpg[] = {(char *)"config", (char *)"commit.gpgsign", (char *)"false", NULL};
        char *cfg_fs[] = {(char *)"config", (char *)"core.fsmonitor", (char *)"false", NULL};
        if (!git_ok(gdir, wdir, 0, cfg_bare) || !git_ok(gdir, wdir, 0, cfg_wt) ||
            !git_ok(gdir, wdir, 0, cfg_name) || !git_ok(gdir, wdir, 0, cfg_email) ||
            !git_ok(gdir, wdir, 0, cfg_gpg) || !git_ok(gdir, wdir, 0, cfg_fs)) {
            snap_mark_disabled(session_dir);
            return -1;
        }
    }
    char *cfg_wt2[] = {(char *)"config", (char *)"core.worktree", (char *)wdir, NULL};
    git_ok(gdir, wdir, 0, cfg_wt2);
    return 0;
}

static Json *snap_load_entries(const char *session_dir) {
    char *path = snap_index_path(session_dir);
    Json *j = config_read_json(path);
    free(path);
    if (!j || j->type != J_ARR) {
        j_free(j);
        return j_arr();
    }
    return j;
}

static void snap_save_entries(const char *session_dir, Json *entries) {
    char *path = snap_index_path(session_dir);
    config_write_json(path, entries);
    free(path);
}

static char *snap_resolve_workdir(const char *workdir, char *buf) {
    if (!workdir || !*workdir) return NULL;
    if (realpath(workdir, buf)) return buf;
    return (char *)workdir;
}

/* 把工作目录当前状态提交到影子仓库并返回 commit 哈希（malloc）；失败返回 NULL。 */
static char *snap_commit_state(const char *gdir, const char *wdir, const char *message) {
    char *add_args[] = {(char *)"add", (char *)"-A", NULL};
    if (!git_ok(gdir, wdir, 1, add_args)) return NULL;
    char *msg = xstrdup(message ? message : "snapshot");
    for (char *p = msg; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    char *commit_args[] = {
        (char *)"-c", (char *)"user.name=shellloom",
        (char *)"-c", (char *)"user.email=shellloom@localhost",
        (char *)"-c", (char *)"commit.gpgsign=false",
        (char *)"commit", (char *)"--allow-empty", (char *)"-q", (char *)"-m", msg, NULL
    };
    if (!git_ok(gdir, wdir, 1, commit_args)) {
        free(msg);
        return NULL;
    }
    free(msg);
    char *rev_args[] = {(char *)"rev-parse", (char *)"HEAD", NULL};
    char *revout = NULL;
    size_t revlen = 0;
    if (git_run(gdir, wdir, 1, rev_args, &revout, &revlen) != 0 || !revout) {
        free(revout);
        return NULL;
    }
    char *commit = trim_dup(revout);
    free(revout);
    if (!snap_commit_valid(commit)) {
        free(commit);
        return NULL;
    }
    return commit;
}

char *snapshot_checkpoint(const char *session_dir, const char *workdir, const char *label, long items) {
    if (!session_dir || !*session_dir || !workdir || !*workdir) return NULL;
    char wbuf[PATH_MAX];
    char *wdir = snap_resolve_workdir(workdir, wbuf);
    if (!wdir || !is_dir(wdir)) return NULL;
    if (strcmp(wdir, "/") == 0) return NULL;
    char *gdir = snap_git_dir(session_dir);
    if (snap_ensure_repo(session_dir, gdir, wdir) != 0) {
        free(gdir);
        return NULL;
    }
    char *msg = xasprintf("before: %.200s", (label && *label) ? label : "turn");
    char *commit = snap_commit_state(gdir, wdir, msg);
    free(msg);
    if (!commit) {
        free(gdir);
        return NULL;
    }
    Json *entries = snap_load_entries(session_dir);
    Json *entry = j_obj();
    j_obj_set_str(entry, "commit", commit);
    j_obj_set_str(entry, "label", label ? label : "");
    if (items >= 0) j_obj_set_num(entry, "items", (double)items);
    j_obj_set_num(entry, "time", now_ts());
    j_arr_push(entries, entry);
    while (j_len(entries) > SNAPSHOT_MAX) {
        Json *first = j_arr_get(entries, 0);
        j_free(first);
        size_t len = j_len(entries);
        for (size_t i = 0; i + 1 < len; i++) entries->u.arr.items[i] = entries->u.arr.items[i + 1];
        entries->u.arr.len = len - 1;
    }
    snap_save_entries(session_dir, entries);
    j_free(entries);
    free(gdir);
    return commit;
}

void snapshot_finish_turn(const char *session_dir, const char *workdir) {
    if (!session_dir || !*session_dir || !workdir || !*workdir) return;
    char *disabled = snap_disabled_path(session_dir);
    int is_disabled = file_exists(disabled);
    free(disabled);
    if (is_disabled) return;
    Json *entries = snap_load_entries(session_dir);
    if (j_len(entries) == 0) {
        j_free(entries);
        return;
    }
    Json *last = j_arr_get(entries, j_len(entries) - 1);
    if (!last || last->type != J_OBJ) {
        j_free(entries);
        return;
    }
    Json *prev_after = j_get(last, "after");
    if (prev_after && prev_after->type == J_STR && snap_commit_valid(prev_after->u.str)) {
        j_free(entries);
        return;
    }
    char wbuf[PATH_MAX];
    char *wdir = snap_resolve_workdir(workdir, wbuf);
    if (!wdir || !is_dir(wdir) || strcmp(wdir, "/") == 0) {
        j_free(entries);
        return;
    }
    char *gdir = snap_git_dir(session_dir);
    if (snap_ensure_repo(session_dir, gdir, wdir) != 0) {
        free(gdir);
        j_free(entries);
        return;
    }
    char *commit = snap_commit_state(gdir, wdir, "after turn");
    if (commit) {
        j_obj_set_str(last, "after", commit);
        snap_save_entries(session_dir, entries);
    }
    free(commit);
    free(gdir);
    j_free(entries);
}

typedef struct {
    char status;
    char *path;
} SnapChange;

static void snap_changes_free(SnapChange *changes, int n) {
    if (!changes) return;
    for (int i = 0; i < n; i++) free(changes[i].path);
    free(changes);
}

static int parse_name_status(const char *data, size_t len, SnapChange **out, int *count_out) {
    SnapChange *changes = NULL;
    int n = 0, cap = 0;
    size_t off = 0;
    while (off < len) {
        char status = data[off++];
        if (off < len && data[off] == '\0') off++;
        else continue;
        const char *start = data + off;
        size_t plen = 0;
        while (off + plen < len && data[off + plen] != '\0') plen++;
        if (off + plen >= len) break;
        char *path = xstrndup(start, plen);
        off += plen + 1;
        if (!snap_path_safe(path)) {
            free(path);
            continue;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            changes = xrealloc(changes, (size_t)cap * sizeof(SnapChange));
        }
        changes[n].status = status;
        changes[n].path = path;
        n++;
    }
    *out = changes;
    *count_out = n;
    return 0;
}

static void snap_drop_last(Json *entries) {
    if (j_len(entries) == 0) return;
    Json *last = j_arr_get(entries, j_len(entries) - 1);
    j_free(last);
    entries->u.arr.len--;
}

int snapshot_undo(const char *session_dir, const char *workdir, int force, long *items_out, char **label_out,
                  char **summary_out, int *had_entry) {
    if (summary_out) *summary_out = NULL;
    if (label_out) *label_out = NULL;
    if (items_out) *items_out = -1;
    if (had_entry) *had_entry = 0;
    if (!session_dir || !*session_dir || !workdir || !*workdir) {
        if (summary_out) *summary_out = xstrdup("Could not undo: invalid session or workdir.");
        return -1;
    }
    char wbuf[PATH_MAX];
    char *wdir = snap_resolve_workdir(workdir, wbuf);
    if (!wdir || !is_dir(wdir)) {
        if (summary_out) *summary_out = xstrdup("Could not undo: workdir does not exist.");
        return -1;
    }
    char *gdir = snap_git_dir(session_dir);
    Json *entries = snap_load_entries(session_dir);
    if (j_len(entries) == 0) {
        if (summary_out) *summary_out = xstrdup("Nothing to undo in this session.");
        j_free(entries);
        free(gdir);
        return 1;
    }
    Json *last = j_arr_get(entries, j_len(entries) - 1);
    const char *commit = last && last->type == J_OBJ ? j_get_str(last, "commit") : NULL;
    const char *label = last && last->type == J_OBJ ? j_get_str(last, "label") : "";
    char label_buf[256];
    snprintf(label_buf, sizeof(label_buf), "%s", label ? label : "");
    const char *label_safe = label_buf;
    const char *after = last && last->type == J_OBJ ? j_get_str(last, "after") : NULL;
    Json *iv = last && last->type == J_OBJ ? j_get(last, "items") : NULL;
    long stored_items = (iv && iv->type == J_NUM && iv->u.num >= 0) ? (long)iv->u.num : -1;
    if (!snap_commit_valid(commit)) {
        if (summary_out) *summary_out = xstrdup("Could not undo: snapshot checkpoint is invalid.");
        j_free(entries);
        free(gdir);
        return -1;
    }
    if (snap_ensure_repo(session_dir, gdir, wdir) != 0) {
        if (summary_out) *summary_out = xstrdup("Could not undo: git snapshots are not available.");
        j_free(entries);
        free(gdir);
        return -1;
    }
    char *verify_args[] = {(char *)"cat-file", (char *)"-e", (char *)commit, NULL};
    if (!git_ok(gdir, wdir, 0, verify_args)) {
        if (summary_out) *summary_out = xstrdup("Could not undo: snapshot commit is missing.");
        j_free(entries);
        free(gdir);
        return -1;
    }
    char *add_args[] = {(char *)"add", (char *)"-A", NULL};
    if (!git_ok(gdir, wdir, 1, add_args)) {
        if (summary_out) *summary_out = xstrdup("Could not undo: could not inspect the working directory.");
        j_free(entries);
        free(gdir);
        return -1;
    }
    /* 回合结束后若文件被外部修改，默认拒绝覆盖，避免丢失其他人的改动。 */
    if (!force && snap_commit_valid(after)) {
        char *after_args[] = {(char *)"cat-file", (char *)"-e", (char *)after, NULL};
        if (git_ok(gdir, wdir, 0, after_args)) {
            char *adiff_args[] = {(char *)"diff", (char *)"--cached", (char *)"--name-status",
                                  (char *)"--no-renames", (char *)"-z", (char *)after, NULL};
            char *adiff = NULL;
            size_t adlen = 0;
            if (git_run(gdir, wdir, 1, adiff_args, &adiff, &adlen) == 0) {
                SnapChange *achanges = NULL;
                int nach = 0;
                parse_name_status(adiff ? adiff : "", adlen, &achanges, &nach);
                free(adiff);
                if (nach > 0) {
                    StrBuf sb;
                    sb_init(&sb);
                    sb_addf(&sb, "Undo refused: %d file(s) changed after the turn ended (", nach);
                    int shown = 0;
                    for (int i = 0; i < nach && shown < 8; i++) {
                        if (shown) sb_add(&sb, ", ");
                        sb_add(&sb, achanges[i].path);
                        shown++;
                    }
                    if (nach > shown) sb_addf(&sb, ", …(+%d more)", nach - shown);
                    sb_add(&sb, "). Nothing was restored; use /undo --force to overwrite them, or Git to restore manually.");
                    char *reset_args[] = {(char *)"reset", (char *)"-q", NULL};
                    git_ok(gdir, wdir, 1, reset_args);
                    if (summary_out) *summary_out = sb_detach(&sb);
                    else sb_free(&sb);
                    snap_changes_free(achanges, nach);
                    j_free(entries);
                    free(gdir);
                    return 2;
                }
                snap_changes_free(achanges, nach);
            } else {
                free(adiff);
            }
        }
    }
    char *diff_args[] = {(char *)"diff", (char *)"--cached", (char *)"--name-status",
                         (char *)"--no-renames", (char *)"-z", (char *)commit, NULL};
    char *diffout = NULL;
    size_t difflen = 0;
    if (git_run(gdir, wdir, 1, diff_args, &diffout, &difflen) != 0) {
        if (summary_out) *summary_out = xstrdup("Could not undo: could not diff the checkpoint.");
        free(diffout);
        j_free(entries);
        free(gdir);
        return -1;
    }
    SnapChange *changes = NULL;
    int nchanges = 0;
    parse_name_status(diffout ? diffout : "", difflen, &changes, &nchanges);
    free(diffout);
    if (had_entry) *had_entry = 1;
    if (items_out) *items_out = stored_items;
    if (label_out) *label_out = xstrdup(label_safe);
    if (nchanges == 0) {
        snap_drop_last(entries);
        snap_save_entries(session_dir, entries);
        char *sum = xasprintf("No file changes since before \"%.200s\". /undo again to go further back.",
                              (label_safe[0]) ? label_safe : "your message");
        if (summary_out) *summary_out = sum;
        else free(sum);
        snap_changes_free(changes, nchanges);
        j_free(entries);
        free(gdir);
        return 1;
    }
    int failed = 0;
    /* 新增文件：撤销时删除。 */
    for (int i = 0; i < nchanges; i++) {
        if (changes[i].status != 'A') continue;
        char *path = path_join(wdir, changes[i].path);
        struct stat st;
        if (lstat(path, &st) == 0) {
            if (S_ISDIR(st.st_mode)) rm_rf(path);
            else unlink(path);
        }
        free(path);
    }
    /* 修改/删除：从检查点恢复；分批传递路径，避免命令行过长。 */
    if (!failed) {
        char **restore = NULL;
        int nr = 0, capr = 0;
        for (int i = 0; i < nchanges; i++) {
            if (changes[i].status == 'A') continue;
            if (nr == capr) {
                capr = capr ? capr * 2 : 16;
                restore = xrealloc(restore, (size_t)capr * sizeof(char *));
            }
            restore[nr++] = changes[i].path;
        }
        int idx = 0;
        while (idx < nr && !failed) {
            char *args[70];
            int k = 0;
            args[k++] = (char *)"checkout";
            args[k++] = (char *)commit;
            args[k++] = (char *)"--";
            int batch = 0;
            while (idx < nr && batch < 64) {
                args[k++] = restore[idx++];
                batch++;
            }
            args[k] = NULL;
            if (!git_ok(gdir, wdir, 1, args)) failed = 1;
        }
        free(restore);
    }
    if (!failed) {
        char *reset_args[] = {(char *)"reset", (char *)"-q", (char *)commit, NULL};
        if (!git_ok(gdir, wdir, 1, reset_args)) failed = 1;
    }
    if (failed) {
        if (summary_out) *summary_out = xstrdup("Could not undo: restoring files failed.");
        snap_changes_free(changes, nchanges);
        j_free(entries);
        free(gdir);
        return -1;
    }
    snap_drop_last(entries);
    snap_save_entries(session_dir, entries);
    StrBuf sb;
    sb_init(&sb);
    sb_addf(&sb, "Undone: %d file(s) restored to before \"%.200s\"", nchanges,
            (label_safe[0]) ? label_safe : "your message");
    int shown = 0;
    for (int i = 0; i < nchanges && shown < 12; i++) {
        sb_add(&sb, shown == 0 ? ": " : ", ");
        sb_add(&sb, changes[i].path);
        shown++;
    }
    if (nchanges > shown) sb_addf(&sb, " …(+%d more)", nchanges - shown);
    char *sum = sb_detach(&sb);
    if (summary_out) *summary_out = sum;
    else free(sum);
    snap_changes_free(changes, nchanges);
    j_free(entries);
    free(gdir);
    return 0;
}
