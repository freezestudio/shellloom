/* shellloom — 会话链接 git worktree：创建、合并回主目录与移除。 */
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "worktree.h"
#include "util.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int wt_git(const char *cwd, char *const args[], char **out, size_t *out_len) {
    int n = 0;
    while (args && args[n]) n++;
    char **argv = xcalloc((size_t)(n + 2), sizeof(char *));
    argv[0] = (char *)"git";
    for (int i = 0; i < n; i++) argv[i + 1] = args[i];
    argv[n + 1] = NULL;
    char *o = NULL;
    size_t ol = 0;
    int rc = run_capture_merged(argv, cwd, &o, &ol);
    if (out) {
        *out = o;
        if (out_len) *out_len = ol;
    } else {
        free(o);
    }
    free(argv);
    return rc;
}

static char *wt_err_with(const char *prefix, const char *detail) {
    char *d = detail ? trim_dup(detail) : NULL;
    if (!d || !*d) {
        free(d);
        return xstrdup(prefix);
    }
    char *msg = xasprintf("%s\n%s", prefix, d);
    free(d);
    return msg;
}

static char *wt_canonical(const char *path) {
    if (!path) return NULL;
    char resolved[PATH_MAX];
    return xstrdup(realpath(path, resolved) ? resolved : path);
}

static char *wt_sanitize(const char *s, size_t max) {
    StrBuf sb;
    sb_init(&sb);
    for (const char *p = s ? s : ""; p && *p && sb.len < max; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '_' || c == '.' || c == '-') sb_addch(&sb, (char)c);
        else sb_addch(&sb, '-');
    }
    if (sb.len == 0) sb_add(&sb, "worktree");
    return sb_detach(&sb);
}

static int wt_branch_exists(const char *root, const char *branch) {
    char *ref = xasprintf("refs/heads/%s", branch);
    char *args[] = {(char *)"rev-parse", (char *)"--verify", (char *)"--quiet", ref, NULL};
    int rc = wt_git(root, args, NULL, NULL);
    free(ref);
    return rc == 0;
}

static char *wt_auto_branch(const char *root) {
    for (int attempt = 0; attempt < 20; attempt++) {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        char ts[32];
        strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &tm);
        char rnd[7];
        random_hex(rnd, 3);
        char *branch = xasprintf("shellloom-%s-%s", ts, rnd);
        if (!wt_branch_exists(root, branch)) return branch;
        free(branch);
    }
    return NULL;
}

/* 读取 git worktree list --porcelain 的第一块，返回主工作树绝对路径。 */
static char *wt_main_worktree(const char *root) {
    char *args[] = {(char *)"worktree", (char *)"list", (char *)"--porcelain", NULL};
    char *out = NULL;
    if (wt_git(root, args, &out, NULL) != 0) {
        free(out);
        return NULL;
    }
    char *main = NULL;
    if (out && strncmp(out, "worktree ", 9) == 0) {
        char *nl = strchr(out, '\n');
        if (nl) *nl = '\0';
        char *p = trim_dup(out + 9);
        if (*p) main = wt_canonical(p);
        free(p);
    }
    free(out);
    return main;
}

char *worktree_create(const char *project_cwd, const char *branch_in, char **branch_out,
                      char **root_out, char **base_out, char **err_out) {
    if (branch_out) *branch_out = NULL;
    if (root_out) *root_out = NULL;
    if (base_out) *base_out = NULL;
    if (err_out) *err_out = NULL;
    const char *cwd = (project_cwd && *project_cwd) ? project_cwd : ".";
    char *root = git_root(cwd);
    if (!root) {
        if (err_out) *err_out = xstrdup("Not inside a Git repository (or git is not available).");
        return NULL;
    }
    char *canon_root = wt_canonical(root);
    free(root);
    root = canon_root;

    char *head_args[] = {(char *)"rev-parse", (char *)"--verify", (char *)"--quiet",
                         (char *)"HEAD^{commit}", NULL};
    char *base_raw = NULL;
    if (wt_git(root, head_args, &base_raw, NULL) != 0) {
        free(base_raw);
        if (err_out) *err_out = xstrdup("The repository has no commits yet; make an initial commit before creating a worktree.");
        free(root);
        return NULL;
    }
    char *base = trim_dup(base_raw ? base_raw : "");
    free(base_raw);
    if (!*base) {
        if (err_out) *err_out = xstrdup("The repository has no commits yet; make an initial commit before creating a worktree.");
        free(base);
        free(root);
        return NULL;
    }

    char *branch = NULL;
    if (branch_in && *branch_in) {
        if (branch_in[0] == '-' || strlen(branch_in) > 200) {
            if (err_out) *err_out = xasprintf("Invalid branch name \"%s\".", branch_in);
            free(base);
            free(root);
            return NULL;
        }
        char *fmt_args[] = {(char *)"check-ref-format", (char *)"--branch", (char *)branch_in, NULL};
        char *fmt_out = NULL;
        if (wt_git(root, fmt_args, &fmt_out, NULL) != 0) {
            if (err_out) *err_out = xasprintf("Invalid branch name \"%s\".", branch_in);
            free(fmt_out);
            free(base);
            free(root);
            return NULL;
        }
        free(fmt_out);
        if (wt_branch_exists(root, branch_in)) {
            if (err_out) *err_out = xasprintf("A branch named %s already exists. Choose another name.", branch_in);
            free(base);
            free(root);
            return NULL;
        }
        branch = xstrdup(branch_in);
    } else {
        branch = wt_auto_branch(root);
        if (!branch) {
            if (err_out) *err_out = xstrdup("Could not generate a unique branch name for the worktree.");
            free(base);
            free(root);
            return NULL;
        }
    }

    char *home = sl_home();
    char *worktrees = path_join(home, "worktrees");
    char *repo_name = wt_sanitize(path_basename(root), 80);
    char *parent = path_join(worktrees, repo_name);
    if (mkdir_p(parent, 0700) != 0) {
        if (err_out) *err_out = xasprintf("Could not create worktree directory %s.", parent);
        free(repo_name); free(worktrees); free(home); free(branch); free(base); free(root);
        return NULL;
    }
    char *san_branch = wt_sanitize(branch, 60);
    char *target = NULL;
    for (int attempt = 0; attempt < 20; attempt++) {
        char rnd[7];
        random_hex(rnd, 3);
        free(target);
        target = xasprintf("%s/%s-%s", parent, san_branch, rnd);
        if (!file_exists(target) && !is_dir(target)) break;
    }
    if (!target || file_exists(target) || is_dir(target)) {
        if (err_out) *err_out = xstrdup("Could not find an unused worktree directory name.");
        free(target); free(san_branch); free(parent); free(repo_name); free(worktrees); free(home);
        free(branch); free(base); free(root);
        return NULL;
    }

    char *add_args[] = {(char *)"worktree", (char *)"add", (char *)"-b", branch, target, base, NULL};
    char *out = NULL;
    int rc = wt_git(root, add_args, &out, NULL);
    if (rc != 0) {
        if (err_out) *err_out = wt_err_with("Could not create worktree:", out);
        free(out); free(target); free(san_branch); free(parent); free(repo_name);
        free(worktrees); free(home); free(branch); free(base); free(root);
        return NULL;
    }
    free(out);
    char *path = wt_canonical(target);
    if (branch_out) *branch_out = branch;
    else free(branch);
    if (root_out) *root_out = root;
    else free(root);
    if (base_out) *base_out = base;
    else free(base);
    free(target); free(san_branch); free(parent); free(repo_name); free(worktrees); free(home);
    return path;
}

static char *wt_current_branch(const char *dir, int *rc_out) {
    char *args[] = {(char *)"branch", (char *)"--show-current", NULL};
    char *out = NULL;
    int rc = wt_git(dir, args, &out, NULL);
    if (rc_out) *rc_out = rc;
    char *b = trim_dup(out ? out : "");
    free(out);
    return b;
}

int worktree_merge(const char *worktree_dir, char **message_out) {
    if (message_out) *message_out = NULL;
    const char *wd = (worktree_dir && *worktree_dir) ? worktree_dir : ".";
    char *root = git_root(wd);
    if (!root) {
        if (message_out) *message_out = xstrdup("Could not merge: not inside a Git worktree (or git is not available).");
        return -1;
    }
    char *canon_root = wt_canonical(root);
    free(root);
    root = canon_root;
    char *main = wt_main_worktree(root);
    if (!main || strcmp(main, root) == 0) {
        if (message_out) *message_out = xstrdup("This session is not in a linked worktree.");
        free(main); free(root);
        return -1;
    }
    int brc = 0;
    char *branch = wt_current_branch(root, &brc);
    if (brc != 0 || !*branch || branch[0] == '-') {
        if (message_out) *message_out = xstrdup("Could not merge: the worktree is not on a branch (detached HEAD).");
        free(branch); free(main); free(root);
        return -1;
    }
    int trc = 0;
    char *target = wt_current_branch(main, &trc);
    if (trc != 0 || !*target) {
        if (message_out) *message_out = xasprintf("Could not merge: the main folder (%s) is not on a branch.", main);
        free(target); free(branch); free(main); free(root);
        return -1;
    }
    if (strcmp(target, branch) == 0) {
        if (message_out) *message_out = xasprintf("The main folder has branch %s checked out already.", branch);
        free(target); free(branch); free(main); free(root);
        return -1;
    }

    char *status_args[] = {(char *)"status", (char *)"--porcelain=v1", (char *)"--untracked-files=no", NULL};
    char *out = NULL;
    if (wt_git(root, status_args, &out, NULL) != 0) {
        if (message_out) *message_out = xstrdup("Could not merge: could not inspect the worktree.");
        free(out); free(target); free(branch); free(main); free(root);
        return -1;
    }
    char *dirty = trim_dup(out ? out : "");
    free(out);
    if (*dirty) {
        if (message_out) *message_out = xstrdup("Commit the worktree's changes first: only commits are merged.");
        free(dirty); free(target); free(branch); free(main); free(root);
        return -1;
    }
    free(dirty);
    out = NULL;
    if (wt_git(main, status_args, &out, NULL) != 0) {
        if (message_out) *message_out = xstrdup("Could not merge: could not inspect the main folder.");
        free(out); free(target); free(branch); free(main); free(root);
        return -1;
    }
    dirty = trim_dup(out ? out : "");
    free(out);
    if (*dirty) {
        if (message_out) *message_out = xasprintf("The main folder (%s) has uncommitted changes. Commit or stash them, then merge again.", main);
        free(dirty); free(target); free(branch); free(main); free(root);
        return -1;
    }
    free(dirty);

    char *anc_args[] = {(char *)"merge-base", (char *)"--is-ancestor", branch, (char *)"HEAD", NULL};
    if (wt_git(main, anc_args, NULL, NULL) == 0) {
        if (message_out) *message_out = xasprintf("Branch %s is already merged into %s (nothing new to merge).", branch, target);
        free(target); free(branch); free(main); free(root);
        return 0;
    }

    char *merge_args[] = {(char *)"merge", (char *)"--no-ff", (char *)"--no-edit", branch, NULL};
    out = NULL;
    int mrc = wt_git(main, merge_args, &out, NULL);
    if (mrc != 0) {
        char *abort_args[] = {(char *)"merge", (char *)"--abort", NULL};
        wt_git(main, abort_args, NULL, NULL);
        char *detail = trim_dup(out ? out : "");
        if (message_out) {
            *message_out = xasprintf("The merge into %s conflicts, so it was undone; nothing changed in %s. "
                                     "Merge in a terminal to resolve it.%s%s",
                                     target, main, *detail ? "\n\n" : "", detail);
        }
        free(detail); free(out); free(target); free(branch); free(main); free(root);
        return -1;
    }
    free(out);
    if (message_out) *message_out = xasprintf("Merged branch %s into %s in %s.", branch, target, main);
    free(target); free(branch); free(main); free(root);
    return 0;
}

int worktree_remove(const char *worktree_dir, int force, char **message_out) {
    if (message_out) *message_out = NULL;
    const char *wd = (worktree_dir && *worktree_dir) ? worktree_dir : ".";
    char *root = git_root(wd);
    if (!root) {
        if (message_out) *message_out = xstrdup("Could not remove: not inside a Git worktree (or git is not available).");
        return -1;
    }
    char *canon_root = wt_canonical(root);
    free(root);
    root = canon_root;
    char *main = wt_main_worktree(root);
    if (!main || strcmp(main, root) == 0) {
        if (message_out) *message_out = xstrdup("This session is not in a linked worktree.");
        free(main); free(root);
        return -1;
    }
    int brc = 0;
    char *branch = wt_current_branch(root, &brc);
    char *args[6];
    int k = 0;
    args[k++] = (char *)"worktree";
    args[k++] = (char *)"remove";
    if (force) args[k++] = (char *)"--force";
    args[k++] = root;
    args[k] = NULL;
    char *out = NULL;
    int rc = wt_git(main, args, &out, NULL);
    if (rc != 0) {
        if (message_out) *message_out = wt_err_with("Could not remove the worktree:", out);
        free(out); free(branch); free(main); free(root);
        return -1;
    }
    free(out);
    if (message_out) {
        if (brc == 0 && branch && *branch)
            *message_out = xasprintf("Removed worktree %s (branch %s kept).", root, branch);
        else
            *message_out = xasprintf("Removed worktree %s.", root);
    }
    free(branch); free(main); free(root);
    return 0;
}
