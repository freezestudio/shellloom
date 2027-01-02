#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "session.h"
#include "config.h"
#include "prompt_text.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static const char *INTERACTIVE_NOTE =
    "\nThis is an interactive session with a person. A reply without a tool call ends your turn and is "
    "shown to them; their next message continues the session.\n";

char *sessions_dir(void) {
    char *home = sl_home();
    char *p = path_join(home, "sessions");
    free(home);
    mkdir_p(p, 0700);
    return p;
}

static void local_stamp(char *out, size_t n, const char *fmt) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, fmt, &tm);
}

char *session_new_id(void) {
    char ts[32];
    local_stamp(ts, sizeof(ts), "%Y%m%d-%H%M%S");
    char rnd[7];
    random_hex(rnd, 3);
    return xasprintf("%s-%s", ts, rnd);
}

char *session_create(const char *cwd, int interactive, const Json *config) {
    char *root = sessions_dir();
    char *id = session_new_id();
    char *dir = path_join(root, id);
    if (mkdir_p(dir, 0700) != 0) {
        free(root); free(id); free(dir);
        return NULL;
    }
    /* prompt.md：保留占位符，由 Agent 启动时展开 */
    char *prompt_path = path_join(dir, "prompt.md");
    StrBuf p;
    sb_init(&p);
    sb_add(&p, SL_PROMPT_TEXT);
    if (interactive) sb_add(&p, INTERACTIVE_NOTE);
    write_file_atomic(prompt_path, p.data, p.len, 0644);
    sb_free(&p);
    free(prompt_path);
    /* config.json */
    char *cfg_path = path_join(dir, "config.json");
    config_write_json(cfg_path, config);
    free(cfg_path);
    /* session.json */
    Json *info = j_obj();
    j_obj_set_str(info, "id", id);
    j_obj_set_str(info, "cwd", cwd);
    j_obj_set_str(info, "project", cwd);
    char created[64];
    local_stamp(created, sizeof(created), "%Y-%m-%dT%H:%M:%S%z");
    j_obj_set_str(info, "created", created);
    j_obj_set_bool(info, "interactive", interactive);
    char *info_path = path_join(dir, "session.json");
    config_write_json(info_path, info);
    free(info_path);
    j_free(info);
    free(root);
    free(id);
    return dir;
}

int session_read_info(const char *dir, SessionInfo *out) {
    memset(out, 0, sizeof(*out));
    out->path = xstrdup(dir);
    char *path = path_join(dir, "session.json");
    Json *j = config_read_json(path);
    free(path);
    if (j && j->type == J_OBJ) {
        const char *s;
        out->id = xstrdup((s = j_get_str(j, "id")) ? s : path_basename(dir));
        out->cwd = xstrdup((s = j_get_str(j, "cwd")) ? s : "");
        out->project = xstrdup((s = j_get_str(j, "project")) ? s : out->cwd);
        Json *wt = j_get(j, "worktree");
        if (wt && wt->type == J_OBJ) {
            out->worktree_branch = xstrdup((s = j_get_str(wt, "branch")) ? s : "");
            out->worktree_base = xstrdup((s = j_get_str(wt, "base")) ? s : "");
        }
        out->created = xstrdup((s = j_get_str(j, "created")) ? s : "");
        out->title = xstrdup((s = j_get_str(j, "title")) ? s : "");
        out->parent_id = xstrdup((s = j_get_str(j, "parent")) ? s : "");
        out->interactive = j_get_bool(j, "interactive", 0);
        j_free(j);
        return 0;
    }
    j_free(j);
    out->id = xstrdup(path_basename(dir));
    out->cwd = xstrdup("");
    out->project = xstrdup("");
    out->created = xstrdup("");
    out->title = xstrdup("");
    out->parent_id = xstrdup("");
    return -1;
}

void session_info_free(SessionInfo *info) {
    if (!info) return;
    free(info->path); free(info->id); free(info->cwd); free(info->project);
    free(info->worktree_branch); free(info->worktree_base);
    free(info->created); free(info->title); free(info->parent_id);
    memset(info, 0, sizeof(*info));
}

int session_set_worktree(const char *dir, const char *project, const char *workdir,
                         const char *branch, const char *base) {
    if (!dir || !*dir) return -1;
    char *path = path_join(dir, "session.json");
    Json *j = config_read_json(path);
    if (!j || j->type != J_OBJ) {
        j_free(j);
        j = j_obj();
    }
    if (workdir && *workdir) j_obj_set_str(j, "cwd", workdir);
    if (project && *project) j_obj_set_str(j, "project", project);
    Json *wt = j_obj();
    j_obj_set_str(wt, "branch", branch ? branch : "");
    j_obj_set_str(wt, "base", base ? base : "");
    j_obj_set(j, "worktree", wt);
    int rc = config_write_json(path, j);
    j_free(j);
    free(path);
    return rc;
}

int session_set_title(const char *dir, const char *title) {
    char *path = path_join(dir, "session.json");
    Json *j = config_read_json(path);
    if (!j || j->type != J_OBJ) { j_free(j); j = j_obj(); }
    j_obj_set_str(j, "title", title ? title : "");
    int rc = config_write_json(path, j);
    j_free(j);
    free(path);
    return rc;
}

static int cmp_str_desc(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sb, sa);
}

static int cmp_str_asc(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

char **session_list_all(int *count) {
    char *root = sessions_dir();
    DIR *d = opendir(root);
    char **arr = NULL;
    int n = 0, cap = 0;
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char *full = path_join(root, ent->d_name);
            if (!is_dir(full)) { free(full); continue; }
            if (n == cap) {
                cap = cap ? cap * 2 : 16;
                arr = xrealloc(arr, (size_t)cap * sizeof(char *));
            }
            arr[n++] = full;
        }
        closedir(d);
    }
    if (n > 1) qsort(arr, (size_t)n, sizeof(char *), cmp_str_desc);
    free(root);
    if (count) *count = n;
    return arr;
}

static void free_list(char **arr, int n) {
    for (int i = 0; i < n; i++) free(arr[i]);
    free(arr);
}

char *session_for_cwd(const char *cwd, int interactive_only) {
    char resolved[4096];
    const char *want = cwd;
    if (realpath(cwd, resolved)) want = resolved;
    int n = 0;
    char **all = session_list_all(&n);
    char *found = NULL;
    for (int i = 0; i < n; i++) {
        SessionInfo info;
        if (session_read_info(all[i], &info) == 0) {
            char target[4096];
            const char *tcwd = realpath(info.cwd, target) ? target : info.cwd;
            char ptarget[4096];
            const char *tproj = info.project && *info.project
                                    ? (realpath(info.project, ptarget) ? ptarget : info.project)
                                    : tcwd;
            if ((strcmp(tcwd, want) == 0 || strcmp(tproj, want) == 0) &&
                (!interactive_only || info.interactive)) {
                found = xstrdup(all[i]);
                session_info_free(&info);
                break;
            }
        }
        session_info_free(&info);
    }
    free_list(all, n);
    return found;
}

char *session_latest(void) {
    int n = 0;
    char **all = session_list_all(&n);
    char *out = n > 0 ? xstrdup(all[0]) : NULL;
    free_list(all, n);
    return out;
}

char *session_resolve(const char *prefix, int *matches) {
    int n = 0;
    char **all = session_list_all(&n);
    char *found = NULL;
    int hits = 0;
    for (int i = 0; i < n; i++) {
        const char *base = path_basename(all[i]);
        if (strncmp(base, prefix, strlen(prefix)) == 0) {
            hits++;
            if (!found) found = xstrdup(all[i]);
        }
    }
    free_list(all, n);
    if (matches) *matches = hits;
    if (hits != 1) {
        free(found);
        return NULL;
    }
    return found;
}

static int copy_tree(const char *src, const char *dst) {
    struct stat st;
    if (stat(src, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return copy_file(src, dst);
    mkdir_p(dst, 0700);
    DIR *d = opendir(src);
    if (!d) return -1;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char *s = path_join(src, ent->d_name);
        char *t = path_join(dst, ent->d_name);
        if (copy_tree(s, t) != 0) rc = -1;
        free(s); free(t);
    }
    closedir(d);
    return rc;
}

char *session_fork(const char *dir) {
    char *root = sessions_dir();
    char *id = session_new_id();
    char *dst = path_join(root, id);
    free(root);
    if (mkdir_p(dst, 0700) != 0 || copy_tree(dir, dst) != 0) {
        free(id); free(dst);
        return NULL;
    }
    /* 更新 session.json 与 meta.json 的 id，并记录来源会话 */
    char *parent_path = path_join(dir, "session.json");
    Json *parent_info = config_read_json(parent_path);
    const char *parent_id = parent_info ? j_get_str(parent_info, "id") : NULL;
    char *parent_copy = parent_id ? xstrdup(parent_id) : NULL;
    j_free(parent_info);
    free(parent_path);
    char *info_path = path_join(dst, "session.json");
    Json *info = config_read_json(info_path);
    if (info && info->type == J_OBJ) {
        j_obj_set_str(info, "id", id);
        if (parent_copy && *parent_copy) j_obj_set_str(info, "parent", parent_copy);
        char created[64];
        local_stamp(created, sizeof(created), "%Y-%m-%dT%H:%M:%S%z");
        j_obj_set_str(info, "created", created);
        config_write_json(info_path, info);
    }
    j_free(info);
    free(info_path);
    free(parent_copy);
    char *meta_path = path_join(dst, ".state/meta.json");
    Json *meta = config_read_json(meta_path);
    if (meta && meta->type == J_OBJ) {
        char sid[33];
        random_hex(sid, 16);
        j_obj_set_str(meta, "session_id", sid);
        config_write_json(meta_path, meta);
    }
    j_free(meta);
    free(meta_path);
    /* 删除锁文件，避免继承 */
    char *lock = path_join(dst, ".state/lock");
    unlink(lock);
    free(lock);
    free(id);
    return dst;
}

int session_trash(const char *dir) {
    char *root = sessions_dir();
    size_t rl = strlen(root);
    if (strncmp(dir, root, rl) != 0 || dir[rl] != '/') {
        free(root);
        return -1;
    }
    /* 会话被另一个进程持锁运行时拒绝删除，避免把正在写入的目录移走。返回 -2 表示被占用。 */
    char *lockpath = path_join(dir, ".state/lock");
    int lock_fd = open(lockpath, O_RDWR);
    free(lockpath);
    if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        free(root);
        return -2;
    }
    char *trash = path_join(root, ".trash");
    mkdir_p(trash, 0700);
    char *dst = path_join(trash, path_basename(dir));
    int rc = rename(dir, dst);
    if (rc != 0) rc = rm_rf(dir);
    if (lock_fd >= 0) {
        flock(lock_fd, LOCK_UN);
        close(lock_fd);
    }
    free(trash); free(dst); free(root);
    return rc;
}

/* ------------------------------------------------------------------ 项目文件与上下文 */

static char *read_truncated(const char *path, size_t max_chars) {
    size_t len = 0;
    char *text = read_file(path, &len);
    if (!text) return NULL;
    if (len > max_chars) {
        char *prefix = utf8_truncate_dup(text, max_chars);
        char *cut = xasprintf("%s\n…[truncated; full file: %s]", prefix, path);
        free(prefix);
        free(text);
        return cut;
    }
    return text;
}

/* 从 root 到 cwd 的目录链（含两者）。 */
static char **dir_chain(const char *root, const char *cwd, int *count) {
    char **dirs = NULL;
    int n = 0, cap = 0;
    char *rc = realpath(root, NULL);
    char *cc = realpath(cwd, NULL);
    const char *r = rc ? rc : root;
    const char *c = cc ? cc : cwd;
    if (strcmp(r, c) == 0) {
        dirs = xmalloc(sizeof(char *));
        dirs[0] = xstrdup(r);
        n = 1;
    } else {
        size_t rl = strlen(r);
        if (strncmp(c, r, rl) == 0 && (c[rl] == '/' || c[rl] == '\0')) {
            dirs = xmalloc(sizeof(char *));
            dirs[0] = xstrdup(r);
            n = 1; cap = 1;
            const char *p = c + rl;
            while (*p) {
                while (*p == '/') p++;
                if (!*p) break;
                const char *slash = strchr(p, '/');
                size_t seg = slash ? (size_t)(slash - p) : strlen(p);
                char *prefix = xstrndup(c, (size_t)(p - c) + seg);
                if (n == cap) { cap = cap ? cap * 2 : 8; dirs = xrealloc(dirs, (size_t)cap * sizeof(char *)); }
                dirs[n++] = prefix;
                p += seg;
            }
        } else {
            dirs = xmalloc(2 * sizeof(char *));
            dirs[0] = xstrdup(r);
            dirs[1] = xstrdup(c);
            n = 2;
        }
    }
    free(rc); free(cc);
    *count = n;
    return dirs;
}

char **session_project_files(const char *cwd, int *count) {
    char *root = git_root(cwd);
    char *r = root ? xstrdup(root) : xstrdup(cwd);
    int nd = 0;
    char **dirs = dir_chain(r, cwd, &nd);
    Json *settings = settings_read();
    char **names = NULL;
    int nn = 0;
    names = xrealloc(names, (size_t)(nn + 1) * sizeof(char *));
    names[nn++] = xstrdup("AGENTS.md");
    Json *fb = j_get(settings, "instruction_fallbacks");
    if (fb && fb->type == J_ARR) {
        for (size_t i = 0; i < fb->u.arr.len; i++) {
            Json *v = j_arr_get(fb, i);
            if (v && v->type == J_STR && v->u.str[0] && v->u.str[0] != '.' && !strchr(v->u.str, '/') && !strchr(v->u.str, '\\')) {
                int dup = 0;
                for (int k = 0; k < nn; k++) if (strcmp(names[k], v->u.str) == 0) dup = 1;
                if (!dup) {
                    names = xrealloc(names, (size_t)(nn + 1) * sizeof(char *));
                    names[nn++] = xstrdup(v->u.str);
                }
            }
        }
    } else if (!fb) {
        names = xrealloc(names, (size_t)(nn + 1) * sizeof(char *));
        names[nn++] = xstrdup("CLAUDE.md");
    }
    j_free(settings);
    char **found = NULL;
    int nf = 0;
    for (int i = 0; i < nd; i++) {
        for (int k = 0; k < nn; k++) {
            char *cand = path_join(dirs[i], names[k]);
            if (file_exists(cand)) {
                found = xrealloc(found, (size_t)(nf + 1) * sizeof(char *));
                found[nf++] = cand;
                break;
            }
            free(cand);
        }
    }
    for (int i = 0; i < nd; i++) free(dirs[i]);
    free(dirs);
    for (int k = 0; k < nn; k++) free(names[k]);
    free(names);
    free(r);
    free(root);
    if (count) *count = nf;
    return found;
}

/* 极简技能扫描：<dir>/<name>/SKILL.md 的 front matter 里读取 name、description。 */
typedef SessionSkill SkillRow;

static void skill_scan_dir(const char *base, SkillRow **rows, int *n, int *cap) {
    DIR *d = opendir(base);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char *sd = path_join(base, ent->d_name);
        char *f = path_join(sd, "SKILL.md");
        if (file_exists(f)) {
            char *text = read_file(f, NULL);
            char *name = NULL, *desc = NULL;
            int model = 1;
            if (text) {
                const char *p = text;
                int first_line = 1, in_header = 0;
                char *pending = NULL;   /* 正在收集多行值的键名 */
                int fold = 1;
                while (*p) {
                    const char *nl = strchr(p, '\n');
                    size_t ll = nl ? (size_t)(nl - p) : strlen(p);
                    char *raw = xstrndup(p, ll);
                    size_t rl = strlen(raw);
                    while (rl > 0 && raw[rl - 1] == '\r') raw[--rl] = '\0';
                    p = nl ? nl + 1 : p + ll;
                    if (first_line) {
                        first_line = 0;
                        char *t = trim_dup(raw);
                        int is_fm = strcmp(t, "---") == 0;
                        free(t); free(raw);
                        if (!is_fm) break;
                        in_header = 1;
                        continue;
                    }
                    if (!in_header) { free(raw); continue; }
                    if (raw[0] == ' ' || raw[0] == '\t') {
                        if (pending) {
                            char *piece = trim_dup(raw);
                            char **field = NULL;
                            if (strcmp(pending, "name") == 0) field = &name;
                            else if (strcmp(pending, "description") == 0) field = &desc;
                            if (field) {
                                if (!*field) *field = xstrdup(piece);
                                else {
                                    char *joined = xasprintf("%s%s%s", *field, fold ? " " : "\n", piece);
                                    free(*field);
                                    *field = joined;
                                }
                            }
                            free(piece);
                        }
                        free(raw);
                        continue;
                    }
                    free(pending);
                    pending = NULL;
                    char *t = trim_dup(raw);
                    free(raw);
                    if (strcmp(t, "---") == 0) { free(t); break; }
                    char *colon = strchr(t, ':');
                    if (colon) {
                        *colon = '\0';
                        char *key = trim_dup(t);
                        char *val = trim_dup(colon + 1);
                        if (strcmp(val, "|") == 0 || strcmp(val, "|-") == 0 || strcmp(val, ">") == 0 || strcmp(val, ">-") == 0) {
                            pending = xstrdup(key);
                            fold = val[0] == '>';
                            free(val);
                            val = xstrdup("");
                        } else {
                            size_t vl = strlen(val);
                            if (vl >= 2 && (val[0] == '"' || val[0] == '\'') && val[vl - 1] == val[0]) {
                                memmove(val, val + 1, vl - 2);
                                val[vl - 2] = '\0';
                            }
                        }
                        if (strcmp(key, "name") == 0) { free(name); name = xstrdup(val); }
                        else if (strcmp(key, "description") == 0) { free(desc); desc = xstrdup(val); }
                        else if (strcmp(key, "disable-model-invocation") == 0) {
                            if (strcmp(val, "true") == 0 || strcmp(val, "yes") == 0) model = 0;
                        }
                        free(key); free(val);
                    }
                    free(t);
                }
                free(pending);
                free(text);
            }
            if (name && *name) {
                /* 同名技能后出现者（更高优先级）覆盖前者 */
                int replaced = 0;
                for (int i = 0; i < *n; i++) {
                    if (strcmp((*rows)[i].name, name) == 0) {
                        free((*rows)[i].description); free((*rows)[i].path);
                        (*rows)[i].description = xstrdup(desc ? desc : "");
                        (*rows)[i].path = xstrdup(f);
                        (*rows)[i].model_invocation = model;
                        replaced = 1;
                        break;
                    }
                }
                if (!replaced) {
                    if (*n == *cap) {
                        *cap = *cap ? *cap * 2 : 8;
                        *rows = xrealloc(*rows, (size_t)*cap * sizeof(SkillRow));
                    }
                    (*rows)[*n].name = xstrdup(name);
                    (*rows)[*n].description = xstrdup(desc ? desc : "");
                    (*rows)[*n].path = xstrdup(f);
                    (*rows)[*n].model_invocation = model;
                    (*n)++;
                }
            }
            free(name); free(desc);
        }
        free(f); free(sd);
    }
    closedir(d);
}

static SkillRow *collect_skills(const char *cwd, int include_project, int *count) {
    SkillRow *rows = NULL;
    int n = 0, cap = 0;
    char *home = home_dir();
    char *shared = path_join(home, ".agents/skills");
    skill_scan_dir(shared, &rows, &n, &cap);
    free(shared); free(home);
    char *slh = sl_home();
    char *managed = path_join(slh, "skills");
    skill_scan_dir(managed, &rows, &n, &cap);
    free(managed); free(slh);
    if (include_project) {
        char *root = git_root(cwd);
        if (root) {
            char *p1 = path_join(root, ".shellloom/skills");
            skill_scan_dir(p1, &rows, &n, &cap);
            free(p1);
            char *p1b = path_join(root, ".agents/skills");
            skill_scan_dir(p1b, &rows, &n, &cap);
            free(p1b);
            free(root);
        }
        char *p2 = path_join(cwd, ".shellloom/skills");
        skill_scan_dir(p2, &rows, &n, &cap);
        free(p2);
        char *p3 = path_join(cwd, ".agents/skills");
        skill_scan_dir(p3, &rows, &n, &cap);
        free(p3);
    }
    if (count) *count = n;
    return rows;
}

static void free_skills(SkillRow *rows, int n) {
    for (int i = 0; i < n; i++) {
        free(rows[i].name); free(rows[i].description); free(rows[i].path);
    }
    free(rows);
}

SessionSkill *session_skills(const char *cwd, int include_project, int *count) {
    return collect_skills(cwd, include_project, count);
}

void session_skills_free(SessionSkill *skills, int count) {
    free_skills(skills, count);
}

char *session_skills_text(const char *cwd, int include_project) {
    int n = 0;
    SkillRow *rows = collect_skills(cwd, include_project, &n);
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < n; i++) {
        char *desc = utf8_truncate_dup(rows[i].description ? rows[i].description : "", 100);
        sb_addf(&sb, "%s  %s%s\n    %s\n", rows[i].name ? rows[i].name : "(unnamed)", desc,
                rows[i].model_invocation ? "" : "  (manual only)", rows[i].path ? rows[i].path : "");
        free(desc);
    }
    free_skills(rows, n);
    return sb_detach(&sb);
}

static char *skills_block(const char *cwd, int include_project) {
    int n = 0;
    SkillRow *rows = collect_skills(cwd, include_project, &n);
    StrBuf sb;
    sb_init(&sb);
    int listed = 0;
    for (int i = 0; i < n; i++) if (rows[i].model_invocation) listed++;
    if (listed > 0) {
        sb_add(&sb, "<skills>\nInstructions the person keeps for particular kinds of task, one file each. Read a "
                    "file when your task matches its description.\n");
        for (int i = 0; i < n; i++) {
            if (!rows[i].model_invocation) continue;
            sb_addf(&sb, "- %s: %s (%s)\n", rows[i].name, rows[i].description, rows[i].path);
        }
        sb_add(&sb, "</skills>");
    }
    free_skills(rows, n);
    return sb_detach(&sb);
}

static char *environment_text(const char *cwd) {
    struct utsname un;
    char osname[256] = "unknown";
    char machine[128] = "unknown";
    if (uname(&un) == 0) {
        snprintf(machine, sizeof(machine), "%s", un.machine);
#ifdef __APPLE__
        char *argv[] = {"sw_vers", "-productVersion", NULL};
        char *out = NULL;
        if (run_capture(argv, NULL, &out, NULL) == 0 && out) {
            char *v = trim_dup(out);
            snprintf(osname, sizeof(osname), "macOS %s", v);
            free(v);
        } else {
            snprintf(osname, sizeof(osname), "macOS (%s)", un.release);
        }
        free(out);
#else
        snprintf(osname, sizeof(osname), "Linux %s", un.release);
#endif
    }
    const char *shell_env = getenv("SHELL");
    const char *shell = (shell_env && *shell_env) ? path_basename(shell_env) : "sh";
    char date[32];
    local_stamp(date, sizeof(date), "%Y-%m-%d");
    char *root = git_root(cwd);
    StrBuf sb;
    sb_init(&sb);
    sb_addf(&sb, "cwd: %s\nos: %s (%s)\nshell: %s (commands run in bash -lc)\ndate: %s\n", cwd, osname, machine, shell, date);
    if (root) sb_addf(&sb, "git repository: %s\n", root);
    /* 去掉最后多余的换行，与 <environment> 内格式一致 */
    if (sb.len > 0 && sb.data[sb.len - 1] == '\n') sb.len--, sb.data[sb.len] = '\0';
    free(root);
    return sb_detach(&sb);
}

char *session_context_block(const char *cwd, int include_project) {
    StrBuf sb;
    sb_init(&sb);
    char *env = environment_text(cwd);
    sb_addf(&sb, "<context>\n<environment>\n%s\n</environment>", env);
    free(env);
    char *slh = sl_home();
    char *mine = path_join(slh, "AGENTS.md");
    free(slh);
    if (file_exists(mine)) {
        char *text = read_truncated(mine, 40000);
        if (text) {
            char *trimmed = trim_dup(text);
            sb_addf(&sb, "\n<user_instructions path=\"%s\">\n%s\n</user_instructions>", mine, trimmed);
            free(trimmed); free(text);
        }
    }
    free(mine);
    if (include_project) {
        int nf = 0;
        char **files = session_project_files(cwd, &nf);
        for (int i = 0; i < nf; i++) {
            char *text = read_truncated(files[i], 40000);
            if (text) {
                char *trimmed = trim_dup(text);
                sb_addf(&sb, "\n<project_instructions path=\"%s\">\n%s\n</project_instructions>", files[i], trimmed);
                free(trimmed); free(text);
            }
            free(files[i]);
        }
        free(files);
    }
    char *skills = skills_block(cwd, include_project);
    if (skills && *skills) sb_addf(&sb, "\n%s", skills);
    free(skills);
    {
        /* 不直接依赖 integrations/mcp.c：这里只读取 settings.mcp_servers 的服务器名注入上下文。 */
        Json *settings = settings_read();
        Json *servers = j_get(settings, "mcp_servers");
        char **names = NULL;
        int nn = 0;
        if (servers && servers->type == J_OBJ) {
            for (size_t i = 0; i < servers->u.obj.len; i++) {
                const char *k = servers->u.obj.mem[i].key;
                Json *v = servers->u.obj.mem[i].val;
                if (!k || !*k || !v || v->type != J_OBJ) continue;
                const char *cmd = j_get_str(v, "command");
                const char *url = j_get_str(v, "url");
                if ((!cmd || !*cmd) && (!url || !*url)) continue;
                names = xrealloc(names, (size_t)(nn + 1) * sizeof(char *));
                names[nn++] = xstrdup(k);
            }
        }
        if (nn > 0) {
            qsort(names, (size_t)nn, sizeof(char *), cmp_str_asc);
            sb_add(&sb, "\n<mcp_servers>\nMCP servers the person has set up, reached from bash: "
                        "`shellloom mcp tools <server>` lists a server's tools, `shellloom mcp tools <server> <tool>` "
                        "shows one with its input schema, and `shellloom mcp call <server> <tool> '<JSON arguments>'` "
                        "calls it.\n");
            for (int i = 0; i < nn; i++) sb_addf(&sb, "- %s\n", names[i]);
            sb_add(&sb, "</mcp_servers>");
        }
        for (int i = 0; i < nn; i++) free(names[i]);
        free(names);
        j_free(settings);
    }
    sb_add(&sb, "\n</context>\n\n");
    return sb_detach(&sb);
}

/* ------------------------------------------------------------------ 用户斜杠命令与技能展开 */

#define UC_BUILTIN_INIT_DESC "write an AGENTS.md for this repository"
#define UC_BUILTIN_INIT_BODY \
    "Look through this repository and write an AGENTS.md at its root for coding agents that work here: " \
    "how to set it up, build, lint and run the tests (the exact commands), how the code is laid out, and " \
    "the conventions and rules that matter here. Keep it short and specific to this repository. If there " \
    "is an AGENTS.md already, improve it rather than starting over.\n\n$ARGUMENTS"
#define UC_BUILTIN_REVIEW_DESC "review the uncommitted changes"
#define UC_BUILTIN_REVIEW_BODY \
    "Review my uncommitted changes (`git diff` and `git diff --staged`, and new files) as a careful " \
    "reviewer would: bugs, missed cases, and anything that does not do what it seems to mean, most " \
    "important first, each with the file and line. Do not change any file.\n\n$ARGUMENTS"

typedef struct {
    char *name;
    char *description;
    char *kind; /* builtin | skill | file */
    char *path;
} UserCommand;

static char *uc_lower_dup(const char *s) {
    char *out = xstrdup(s ? s : "");
    for (char *p = out; *p; p++) *p = (char)tolower((unsigned char)*p);
    return out;
}

static int uc_valid_name(const char *s) {
    size_t n = s ? strlen(s) : 0;
    if (n < 1 || n > 40) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if (i == 0) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return 0;
        } else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

static int uc_taken(const char *name) {
    static const char *taken[] = {"help", "model", "provider", "effort", "context", "export", "cost",
                                  "status", "quit", "exit", NULL};
    for (int i = 0; taken[i]; i++) if (strcmp(name, taken[i]) == 0) return 1;
    return 0;
}

static void uc_free_list(UserCommand *list, int n) {
    if (!list) return;
    for (int i = 0; i < n; i++) {
        free(list[i].name);
        free(list[i].description);
        free(list[i].kind);
        free(list[i].path);
    }
    free(list);
}

static void uc_set(UserCommand **list, int *n, const char *name, const char *desc, const char *kind,
                   const char *path) {
    for (int i = 0; i < *n; i++) {
        if (strcmp((*list)[i].name, name) == 0) {
            free((*list)[i].description);
            free((*list)[i].kind);
            free((*list)[i].path);
            (*list)[i].description = xstrdup(desc ? desc : "");
            (*list)[i].kind = xstrdup(kind);
            (*list)[i].path = xstrdup(path ? path : "");
            return;
        }
    }
    *list = xrealloc(*list, (size_t)(*n + 1) * sizeof(UserCommand));
    UserCommand *c = &(*list)[*n];
    c->name = xstrdup(name);
    c->description = xstrdup(desc ? desc : "");
    c->kind = xstrdup(kind);
    c->path = xstrdup(path ? path : "");
    (*n)++;
}

static UserCommand *uc_find(UserCommand *list, int n, const char *name) {
    for (int i = 0; i < n; i++) if (strcmp(list[i].name, name) == 0) return &list[i];
    return NULL;
}

/* 跳过 Markdown 开头的 front matter，返回正文起点。 */
static const char *uc_body_start(const char *text) {
    if (!text || strncmp(text, "---", 3) != 0) return text;
    const char *p = text + 3;
    if (*p != '\n' && *p != '\r') return text;
    while (*p == '\r' || *p == '\n') p++;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t ll = nl ? (size_t)(nl - p) : strlen(p);
        char *raw = xstrndup(p, ll);
        char *line = trim_dup(raw);
        free(raw);
        int close = strcmp(line, "---") == 0;
        free(line);
        if (close) return nl ? nl + 1 : p + ll;
        if (!nl) break;
        p = nl + 1;
    }
    return text;
}

static char *uc_description(const char *text) {
    char *desc = NULL;
    if (text && strncmp(text, "---", 3) == 0) {
        const char *p = text + 3;
        if (*p == '\n' || *p == '\r') {
            while (*p == '\r' || *p == '\n') p++;
            while (*p && !desc) {
                const char *nl = strchr(p, '\n');
                size_t ll = nl ? (size_t)(nl - p) : strlen(p);
                char *line = xstrndup(p, ll);
                size_t l = strlen(line);
                while (l && (line[l - 1] == '\r' || line[l - 1] == '\n')) line[--l] = '\0';
                if (strncmp(line, "---", 3) == 0) {
                    size_t ll2 = strlen(line);
                    int only_dashes = 1;
                    for (size_t k = 3; k < ll2; k++) if (line[k] != ' ' && line[k] != '\t') only_dashes = 0;
                    free(line);
                    if (only_dashes) break;
                    if (!nl) break;
                    p = nl + 1;
                    continue;
                }
                if (strncmp(line, "description:", 12) == 0) {
                    char *v = trim_dup(line + 12);
                    size_t vl = strlen(v);
                    if (vl >= 2 && (v[0] == '"' || v[0] == '\'') && v[vl - 1] == v[0]) {
                        memmove(v, v + 1, vl - 2);
                        v[vl - 2] = '\0';
                    }
                    desc = xstrdup(v);
                    free(v);
                }
                free(line);
                if (!nl) break;
                p = nl + 1;
            }
        }
    }
    if (!desc) {
        const char *body = uc_body_start(text ? text : "");
        const char *p = body;
        while (*p) {
            const char *nl = strchr(p, '\n');
            size_t ll = nl ? (size_t)(nl - p) : strlen(p);
            char *raw = xstrndup(p, ll);
            char *line = trim_dup(raw);
            free(raw);
            if (line[0]) {
                char *v = line;
                while (*v == '#') v++;
                while (*v == ' ' || *v == '\t') v++;
                desc = xstrdup(v);
                free(line);
                break;
            }
            free(line);
            if (!nl) break;
            p = nl + 1;
        }
    }
    return desc ? desc : xstrdup("");
}

static int uc_cmp_names(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void uc_scan_dir(const char *dir, UserCommand **list, int *n) {
    DIR *d = opendir(dir);
    if (!d) return;
    char **names = NULL;
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        const char *dot = strrchr(ent->d_name, '.');
        if (!dot || strcmp(dot, ".md") != 0) continue;
        names = xrealloc(names, (size_t)(count + 1) * sizeof(char *));
        names[count++] = xstrdup(ent->d_name);
    }
    closedir(d);
    if (count > 1) qsort(names, (size_t)count, sizeof(char *), uc_cmp_names);
    for (int i = 0; i < count; i++) {
        char *stem = xstrndup(names[i], strlen(names[i]) - 3);
        char *name = uc_lower_dup(stem);
        free(stem);
        if (uc_valid_name(name) && !uc_taken(name)) {
            char *path = path_join(dir, names[i]);
            char *text = read_file(path, NULL);
            if (text) {
                char *desc = uc_description(text);
                uc_set(list, n, name, desc, "file", path);
                free(desc);
                free(text);
            }
            free(path);
        }
        free(name);
    }
    for (int i = 0; i < count; i++) free(names[i]);
    free(names);
}

static UserCommand *uc_commands(const char *cwd, int include_project, int *count) {
    UserCommand *list = NULL;
    int n = 0;
    uc_set(&list, &n, "init", UC_BUILTIN_INIT_DESC, "builtin", "");
    uc_set(&list, &n, "review", UC_BUILTIN_REVIEW_DESC, "builtin", "");
    int sn = 0;
    SessionSkill *skills = session_skills(cwd, include_project, &sn);
    for (int i = 0; i < sn; i++) {
        char *name = uc_lower_dup(skills[i].name);
        if (uc_valid_name(name) && !uc_taken(name)) {
            uc_set(&list, &n, name, skills[i].description, "skill", skills[i].path);
        }
        free(name);
    }
    session_skills_free(skills, sn);
    char *home = sl_home();
    char *user_cmds = path_join(home, "commands");
    free(home);
    uc_scan_dir(user_cmds, &list, &n);
    free(user_cmds);
    if (include_project) {
        char *root = git_root(cwd);
        char *base = root ? xstrdup(root) : xstrdup(cwd);
        char *rc = path_join(base, ".shellloom/commands");
        uc_scan_dir(rc, &list, &n);
        free(rc);
        if (strcmp(base, cwd) != 0) {
            char *cc = path_join(cwd, ".shellloom/commands");
            uc_scan_dir(cc, &list, &n);
            free(cc);
        }
        free(base);
        free(root);
    }
    if (count) *count = n;
    return list;
}

/* 把 Markdown 代码块和行内代码替换为空格，内联技能扫描只看正文。 */
static char *uc_prose_dup(const char *text) {
    if (!text) return NULL;
    char *out = xstrdup(text);
    size_t len = strlen(text);
    int fence = 0;
    char fence_ch = 0;
    size_t fence_len = 0;
    size_t i = 0;
    while (i < len) {
        const char *nl = strchr(text + i, '\n');
        size_t ll = nl ? (size_t)(nl - (text + i)) : len - i;
        size_t j = i;
        while (j < i + ll && (text[j] == ' ' || text[j] == '\t')) j++;
        int opener = 0, closer = 0;
        if (j < i + ll && (text[j] == '`' || text[j] == '~')) {
            char ch = text[j];
            size_t run = 0;
            while (j + run < i + ll && text[j + run] == ch) run++;
            if (run >= 3) {
                if (!fence) {
                    fence = 1;
                    fence_ch = ch;
                    fence_len = run;
                    opener = 1;
                } else if (ch == fence_ch && run >= fence_len) {
                    fence = 0;
                    closer = 1;
                }
            }
        }
        if (fence || opener || closer) {
            for (size_t k = i; k < i + ll; k++) out[k] = ' ';
        } else {
            int in_code = 0;
            size_t code_run = 0;
            size_t k = i;
            while (k < i + ll) {
                if (text[k] == '`') {
                    size_t run = 0;
                    while (k + run < i + ll && text[k + run] == '`') run++;
                    if (!in_code) {
                        in_code = 1;
                        code_run = run;
                        for (size_t t = k; t < k + run; t++) out[t] = ' ';
                        k += run;
                        continue;
                    } else if (run == code_run) {
                        in_code = 0;
                        for (size_t t = k; t < k + run; t++) out[t] = ' ';
                        k += run;
                        continue;
                    }
                }
                if (in_code) out[k] = ' ';
                k++;
            }
        }
        i = nl ? i + ll + 1 : len;
    }
    return out;
}

static int uc_name_char(char c) {
    return isalnum((unsigned char)c) || c == '_' || c == '-';
}

static int uc_inline_boundary(char c) {
    return !(isalnum((unsigned char)c) || c == '_' || c == '/' || c == '.' || c == '-');
}

/* 按出现顺序返回正文中出现的唯一 /name（小写）。 */
static char **uc_inline_names(const char *text, int *count) {
    char **names = NULL;
    int n = 0;
    char *prose = uc_prose_dup(text);
    size_t len = prose ? strlen(prose) : 0;
    for (size_t i = 0; i < len; i++) {
        if (prose[i] != '/') continue;
        if (i > 0 && !isspace((unsigned char)prose[i - 1])) continue;
        size_t j = i + 1;
        if (j >= len || !isalnum((unsigned char)prose[j])) continue;
        size_t k = j;
        while (k < len && uc_name_char(prose[k]) && k - j < 40) k++;
        if (k - j > 40) continue;
        if (k < len && !uc_inline_boundary(prose[k])) continue;
        char *raw = xstrndup(prose + j, k - j);
        char *name = uc_lower_dup(raw);
        free(raw);
        int seen = 0;
        for (int x = 0; x < n; x++) if (strcmp(names[x], name) == 0) seen = 1;
        if (!seen) {
            names = xrealloc(names, (size_t)(n + 1) * sizeof(char *));
            names[n++] = name;
        } else {
            free(name);
        }
        i = k - 1;
    }
    free(prose);
    if (count) *count = n;
    return names;
}

static char *uc_skill_note(const char *name, const char *path) {
    return xasprintf("Use the `%s` skill: read %s first and follow it.", name, path);
}

static char *uc_rtrim_dup(const char *s) {
    size_t n = s ? strlen(s) : 0;
    while (n > 0 && isspace((unsigned char)s[n - 1])) n--;
    return xstrndup(s ? s : "", n);
}

/* 把技能说明追加到消息后；leading 非空时消息本身就是 /leading 命令的正文。 */
static char *uc_apply_skills(const char *cwd, int include_project, const char *full_text,
                             const char *leading, const char *leading_path, const char *args) {
    int cn = 0;
    UserCommand *cmds = uc_commands(cwd, include_project, &cn);
    int nn = 0;
    char **names = uc_inline_names(full_text ? full_text : "", &nn);
    StrBuf notes;
    sb_init(&notes);
    for (int i = 0; i < nn; i++) {
        if (leading && strcmp(names[i], leading) == 0) continue;
        UserCommand *c = uc_find(cmds, cn, names[i]);
        if (!c || strcmp(c->kind, "skill") != 0) continue;
        char *note = uc_skill_note(names[i], c->path);
        if (notes.len) sb_addch(&notes, '\n');
        sb_add(&notes, note);
        free(note);
    }
    char *note_text = notes.len ? sb_detach(&notes) : NULL;
    if (!notes.len) sb_free(&notes);
    for (int i = 0; i < nn; i++) free(names[i]);
    free(names);
    char *result = NULL;
    if (leading) {
        char *lead_note = uc_skill_note(leading, leading_path);
        StrBuf sb;
        sb_init(&sb);
        sb_add(&sb, lead_note);
        free(lead_note);
        if (args && *args) {
            sb_add(&sb, "\n\n");
            sb_add(&sb, args);
        }
        char *base = sb_detach(&sb);
        char *trimmed = uc_rtrim_dup(base);
        free(base);
        if (note_text) {
            result = xasprintf("%s\n\n%s", trimmed, note_text);
            free(trimmed);
        } else {
            result = trimmed;
        }
    } else if (note_text) {
        char *base = uc_rtrim_dup(full_text ? full_text : "");
        result = xasprintf("%s\n\n%s", base, note_text);
        free(base);
    }
    free(note_text);
    uc_free_list(cmds, cn);
    return result;
}

static char *uc_apply_arguments(const char *body, const char *args) {
    char *out = NULL;
    if (strstr(body, "$ARGUMENTS")) {
        out = str_replace_all(body, "$ARGUMENTS", args ? args : "");
    } else if (args && *args) {
        char *base = uc_rtrim_dup(body ? body : "");
        out = xasprintf("%s\n\n%s", base, args);
        free(base);
    } else {
        out = xstrdup(body ? body : "");
    }
    char *trimmed = trim_dup(out);
    free(out);
    return trimmed;
}

char *session_expand_inline_skills(const char *cwd, const char *text, int include_project) {
    if (!text) return NULL;
    char *trimmed = trim_dup(text);
    if (!trimmed[0] || trimmed[0] == '/') { free(trimmed); return NULL; }
    free(trimmed);
    return uc_apply_skills(cwd, include_project, text, NULL, NULL, NULL);
}

char *session_expand_command(const char *cwd, const char *text, int include_project) {
    if (!text) return NULL;
    char *trimmed = trim_dup(text);
    if (!trimmed[0]) { free(trimmed); return NULL; }
    if (trimmed[0] != '/') {
        free(trimmed);
        return uc_apply_skills(cwd, include_project, text, NULL, NULL, NULL);
    }
    char *p = trimmed;
    while (*p && !isspace((unsigned char)*p)) p++;
    char *args = *p ? trim_dup(p + 1) : xstrdup("");
    *p = '\0';
    char *name = uc_lower_dup(trimmed + 1);
    char *result = NULL;
    if (uc_valid_name(name) && !uc_taken(name)) {
        int cn = 0;
        UserCommand *cmds = uc_commands(cwd, include_project, &cn);
        UserCommand *c = uc_find(cmds, cn, name);
        if (c) {
            if (strcmp(c->kind, "builtin") == 0) {
                const char *body = strcmp(name, "init") == 0 ? UC_BUILTIN_INIT_BODY : UC_BUILTIN_REVIEW_BODY;
                result = uc_apply_arguments(body, args);
            } else if (strcmp(c->kind, "skill") == 0) {
                result = uc_apply_skills(cwd, include_project, text, name, c->path, args);
            } else if (strcmp(c->kind, "file") == 0) {
                char *raw = read_file(c->path, NULL);
                if (raw) {
                    const char *body = uc_body_start(raw);
                    result = uc_apply_arguments(body, args);
                    free(raw);
                }
            }
        }
        uc_free_list(cmds, cn);
    }
    free(name);
    free(args);
    free(trimmed);
    return result;
}

static int uc_name_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

char **session_user_command_names(const char *cwd, int include_project, int *count) {
    int n = 0;
    UserCommand *cmds = uc_commands(cwd, include_project, &n);
    char **names = xcalloc((size_t)(n ? n : 1), sizeof(char *));
    for (int i = 0; i < n; i++) names[i] = xstrdup(cmds[i].name);
    if (n > 1) qsort(names, (size_t)n, sizeof(char *), uc_name_cmp);
    uc_free_list(cmds, n);
    if (count) *count = n;
    return names;
}

void session_user_command_names_free(char **names, int count) {
    if (!names) return;
    for (int i = 0; i < count; i++) free(names[i]);
    free(names);
}

/* ------------------------------------------------------------------ 导出 */

const char *session_strip_context_prefix(const char *text) {
    if (!text || strncmp(text, "<context>", 9) != 0) return text;
    const char *end = strstr(text, "</context>");
    if (!end) return text;
    end += strlen("</context>");
    while (*end == '\n' || *end == '\r') end++;
    return end;
}

static void append_fenced(StrBuf *sb, const char *lang, const char *text, int max_lines) {
    sb_addf(sb, "```%s\n", lang ? lang : "");
    int lines = 0;
    const char *p = text ? text : "";
    const char *start = p;
    for (const char *q = p;; q++) {
        if (*q == '\n' || *q == '\0') {
            if (max_lines > 0 && lines >= max_lines && *q) {
                sb_addf(sb, "…[output truncated at %d lines]\n", max_lines);
                break;
            }
            sb_addn(sb, start, (size_t)(q - start));
            sb_addch(sb, '\n');
            lines++;
            if (*q == '\0') break;
            start = q + 1;
        }
    }
    if (p[0] && p[strlen(p) - 1] != '\n') { /* 已补换行 */ }
    sb_add(sb, "```\n");
}

char *session_export_markdown(const char *dir, int max_output_lines) {
    SessionInfo info;
    session_read_info(dir, &info);
    char *title_path = path_join(dir, "session.json");
    Json *sj = config_read_json(title_path);
    free(title_path);
    const char *title = sj ? j_get_str(sj, "title") : NULL;
    StrBuf sb;
    sb_init(&sb);
    sb_addf(&sb, "# %s\n\n- Session: `%s`\n- Directory: `%s`\n- Created: %s\n\n", (title && *title) ? title : "Session",
            info.id, info.cwd, info.created);
    char *jpath = path_join(dir, "log/journal.jsonl");
    size_t len = 0;
    char *journal = read_file(jpath, &len);
    free(jpath);
    if (journal) {
        char *save = NULL;
        for (char *line = strtok_r(journal, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            Json *rec = j_parse(line, strlen(line), NULL);
            if (!rec || rec->type != J_OBJ) { j_free(rec); continue; }
            const char *kind = j_get_str(rec, "kind");
            if (!kind) { j_free(rec); continue; }
            if (strcmp(kind, "user") == 0 && !j_get_bool(rec, "context_only", 0)) {
                const char *text = j_get_str(rec, "text");
                if (text && *text) {
                    text = session_strip_context_prefix(text);
                    sb_addf(&sb, "## User\n\n%s\n\n", text);
                }
            } else if (strcmp(kind, "assistant") == 0) {
                const char *text = j_get_str(rec, "text");
                if (text && *text) sb_addf(&sb, "## Assistant\n\n%s\n\n", text);
            } else if (strcmp(kind, "tool_call") == 0) {
                const char *tool = j_get_str(rec, "tool");
                const char *args_s = j_get_str(rec, "args");
                char *command = NULL;
                if (args_s) {
                    Json *args = j_parse(args_s, strlen(args_s), NULL);
                    if (args && args->type == J_OBJ) {
                        const char *cmd = j_get_str(args, "command");
                        if (cmd) command = xstrdup(cmd);
                    }
                    j_free(args);
                }
                sb_addf(&sb, "### Tool: %s\n\n", tool ? tool : "");
                if (command) {
                    append_fenced(&sb, "bash", command, 0);
                    free(command);
                }
                sb_add(&sb, "\n");
            } else if (strcmp(kind, "tool_result") == 0) {
                const char *tool = j_get_str(rec, "tool");
                if (tool && strcmp(tool, "bash") == 0) {
                    const char *outpath = j_get_str(rec, "output");
                    int rc = (int)j_get_num(rec, "exit_code", 0);
                    sb_addf(&sb, "Result (exit %d):\n\n", rc);
                    if (outpath && *outpath) {
                        size_t olen = 0;
                        char *out = read_file(outpath, &olen);
                        if (out) {
                            append_fenced(&sb, "text", out, max_output_lines);
                            free(out);
                        } else {
                            sb_add(&sb, "(output file missing)\n");
                        }
                    }
                    sb_add(&sb, "\n");
                }
            }
            j_free(rec);
        }
        free(journal);
    }
    j_free(sj);
    session_info_free(&info);
    return sb_detach(&sb);
}

static void md_inline_html(StrBuf *out, const char *text) {
    int in_code = 0;
    for (const char *p = text; *p; p++) {
        if (*p == '`') {
            sb_add(out, in_code ? "</code>" : "<code>");
            in_code = !in_code;
            continue;
        }
        if (in_code) {
            if (*p == '<') sb_add(out, "&lt;");
            else if (*p == '>') sb_add(out, "&gt;");
            else if (*p == '&') sb_add(out, "&amp;");
            else sb_addch(out, *p);
        } else {
            if (*p == '<') sb_add(out, "&lt;");
            else if (*p == '>') sb_add(out, "&gt;");
            else if (*p == '&') sb_add(out, "&amp;");
            else sb_addch(out, *p);
        }
    }
    if (in_code) sb_add(out, "</code>");
}

static char *markdown_to_html_fragment(const char *md) {
    StrBuf out;
    sb_init(&out);
    const char *p = md;
    int in_para = 0;
    int in_code = 0;
    int in_list = 0;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char *line = xstrndup(p, len);
        if (starts_with(line, "```")) {
            if (in_para) { sb_add(&out, "</p>\n"); in_para = 0; }
            if (in_list) { sb_add(&out, "</ul>\n"); in_list = 0; }
            if (!in_code) {
                sb_add(&out, "<pre><code>");
                in_code = 1;
            } else {
                sb_add(&out, "</code></pre>\n");
                in_code = 0;
            }
        } else if (in_code) {
            html_escape(&out, line);
            sb_addch(&out, '\n');
        } else if (line[0] == '\0') {
            if (in_para) { sb_add(&out, "</p>\n"); in_para = 0; }
            if (in_list) { sb_add(&out, "</ul>\n"); in_list = 0; }
        } else if (starts_with(line, "### ")) {
            if (in_para) { sb_add(&out, "</p>\n"); in_para = 0; }
            sb_add(&out, "<h3>"); md_inline_html(&out, line + 4); sb_add(&out, "</h3>\n");
        } else if (starts_with(line, "## ")) {
            if (in_para) { sb_add(&out, "</p>\n"); in_para = 0; }
            sb_add(&out, "<h2>"); md_inline_html(&out, line + 3); sb_add(&out, "</h2>\n");
        } else if (starts_with(line, "# ")) {
            if (in_para) { sb_add(&out, "</p>\n"); in_para = 0; }
            sb_add(&out, "<h1>"); md_inline_html(&out, line + 2); sb_add(&out, "</h1>\n");
        } else if (starts_with(line, "- ")) {
            if (in_para) { sb_add(&out, "</p>\n"); in_para = 0; }
            if (!in_list) { sb_add(&out, "<ul>\n"); in_list = 1; }
            sb_add(&out, "<li>"); md_inline_html(&out, line + 2); sb_add(&out, "</li>\n");
        } else {
            if (in_list) { sb_add(&out, "</ul>\n"); in_list = 0; }
            if (!in_para) { sb_add(&out, "<p>"); in_para = 1; } else sb_addch(&out, ' ');
            md_inline_html(&out, line);
        }
        free(line);
        if (!nl) break;
        p = nl + 1;
    }
    if (in_para) sb_add(&out, "</p>\n");
    if (in_list) sb_add(&out, "</ul>\n");
    if (in_code) sb_add(&out, "</code></pre>\n");
    return sb_detach(&out);
}

char *session_export_html(const char *dir) {
    char *md = session_export_markdown(dir, 60);
    char *frag = markdown_to_html_fragment(md);
    free(md);
    StrBuf out;
    sb_init(&out);
    sb_add(&out,
        "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n<title>ShellLoom session</title>\n"
        "<style>body{font:15px/1.6 -apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;max-width:860px;margin:2rem auto;"
        "padding:0 1rem;color:#1b1b1f;background:#fafaf8}h1,h2,h3{line-height:1.25}pre{background:#16161a;color:#eee;"
        "padding:1rem;border-radius:8px;overflow:auto;font-size:13px}code{font-family:ui-monospace,SFMono-Regular,Menlo,monospace}"
        "p code,li code{background:#eceae4;padding:.1em .3em;border-radius:4px}</style>\n</head>\n<body>\n");
    sb_add(&out, frag);
    sb_add(&out, "</body>\n</html>\n");
    free(frag);
    return sb_detach(&out);
}
