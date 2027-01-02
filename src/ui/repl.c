#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "repl.h"
#include "auth.h"
#include "config.h"
#include "lineedit.h"
#include "session.h"
#include "tui.h"
#include "util.h"
#include "worktree.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

typedef struct {
    int at_line_start;
    int text_shown;
} ReplUi;

static void ui_ensure_nl(ReplUi *ui) {
    if (!ui->at_line_start) {
        fputc('\n', stdout);
        fflush(stdout);
        ui->at_line_start = 1;
    }
}

static void ui_delta(const char *kind, const char *text, void *ud) {
    ReplUi *ui = ud;
    if (strcmp(kind, "text") != 0 || !text || !*text) return;
    fputs(text, stdout);
    fflush(stdout);
    ui->text_shown = 1;
    size_t n = strlen(text);
    if (text[n - 1] == '\n') ui->at_line_start = 1;
    else ui->at_line_start = 0;
}

static void print_first_line_preview(const char *cmd, size_t max) {
    size_t n = 0;
    while (cmd[n] && cmd[n] != '\n' && n < max) n++;
    fwrite(cmd, 1, n, stdout);
    if (cmd[n] && cmd[n] != '\n') fputs("…", stdout);
}

static void ui_tool_start(const char *name, const Json *args, const char *opath, void *ud) {
    (void)opath;
    ReplUi *ui = ud;
    ui_ensure_nl(ui);
    const char *cmd = (args && args->type == J_OBJ) ? j_get_str(args, "command") : NULL;
    if (name && strcmp(name, "bash") == 0 && cmd) {
        fputs("$ ", stdout);
        print_first_line_preview(cmd, 200);
        fputc('\n', stdout);
    } else {
        fprintf(stdout, "[%s]\n", name ? name : "tool");
    }
    fflush(stdout);
    ui->at_line_start = 1;
}

static void ui_tool_end(const char *name, const Json *args, const char *result, void *ud) {
    (void)name; (void)args;
    ReplUi *ui = ud;
    ui_ensure_nl(ui);
    if (result && *result) {
        /* 展示最后一行状态，如 [exit 0, 0.2s]；若还有开头几行，也给出简短预览。 */
        const char *last = result;
        const char *p = result;
        while ((p = strchr(p, '\n')) != NULL) {
            if (p[1] != '\0') last = p + 1;
            p++;
        }
        size_t lines = 1;
        for (const char *q = result; *q; q++) if (*q == '\n') lines++;
        if (lines > 2) {
            const char *nl = result;
            int shown = 0;
            while (nl && shown < 4) {
                const char *e = strchr(nl, '\n');
                if (!e) break;
                fputs("  ", stdout);
                fwrite(nl, 1, (size_t)(e - nl), stdout);
                fputc('\n', stdout);
                nl = e + 1;
                shown++;
            }
            if ((int)lines - 1 > shown) fprintf(stdout, "  … (%zu more lines)\n", lines - 1 - (size_t)shown);
        }
        fputs("  ", stdout);
        fputs(last, stdout);
        fputc('\n', stdout);
    }
    fflush(stdout);
    ui->at_line_start = 1;
}

static void ui_retry(const char *reason, double wait_s, int attempt, int max_attempts, void *ud) {
    (void)ud;
    ui_ensure_nl((ReplUi *)ud);
    if (max_attempts > 0)
        fprintf(stdout, "[retry %d/%d in %.1fs: %s]\n", attempt, max_attempts, wait_s, reason ? reason : "");
    else
        fprintf(stdout, "[retry %d/∞ in %.1fs: %s]\n", attempt, wait_s, reason ? reason : "");
    fflush(stdout);
    ((ReplUi *)ud)->at_line_start = 1;
}

static void repl_help(void) {
    puts("Commands:\n"
         "  /help                 show this help\n"
         "  /model [NAME]         show or switch the model (saved to this session)\n"
         "  /profile [NAME|list|save NAME]  switch, list or save connection profiles\n"
         "  /provider [NAME] [API_BASE]  switch between openai-responses, anthropic and openai-chat\n"
         "  /effort [LEVEL]       show or set reasoning effort (none|low|medium|high|xhigh|max)\n"
         "  /context              open transcript.json in $EDITOR; your edit is adopted before the next call\n"
         "  /undo                 restore files to before your last message (git snapshot)\n"
         "  /rewind               restore files and conversation to before your last message\n"
         "  /worktree [merge]     show this session's git worktree, or merge its branch back\n"
         "  /export [FILE]        export this session as Markdown (or HTML when FILE ends in .html)\n"
         "  /cost                 show context, token and cost totals\n"
         "  /status               show session, model and provider settings\n"
         "  /quit, /exit          leave the session\n"
         "  !command              run a shell command and share its output with the model\n"
         "  !!command             run a shell command without sharing it\n"
         "  /name [args]          send a user command, skill, /init or /review to the model\n"
         "\n"
         "Tab completes commands; Ctrl-V pastes a clipboard image; Ctrl-C interrupts a running turn.\n"
         "Anything else is sent to the model.");
}

static int repl_trusted(Agent *a) {
    Json *v = j_get(a->cfg.raw, "project_instructions");
    if (v && v->type == J_BOOL) return v->u.b;
    return 1;
}

/* ------------------------------------------------------------------ 交互式图片路径识别与 Tab 补全 */

static int repl_has_image_ext(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    if (!dot) return 0;
    return strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".jpg") == 0 ||
           strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".gif") == 0 ||
           strcasecmp(dot, ".webp") == 0;
}

static char *repl_resolve_image(const char *cwd, const char *token) {
    if (!token || !*token) return NULL;
    size_t tl = strlen(token);
    while (tl > 0 && strchr(",.;:!?)]}", token[tl - 1])) tl--;
    char *clean = xstrndup(token, tl);
    if (!repl_has_image_ext(clean)) { free(clean); return NULL; }
    char *path = NULL;
    if (clean[0] == '~' && (clean[1] == '/' || clean[1] == '\0')) {
        char *home = home_dir();
        path = clean[1] ? xasprintf("%s%s", home, clean + 1) : xstrdup(home);
        free(home);
    } else if (clean[0] == '/') {
        path = xstrdup(clean);
    } else {
        path = path_join(cwd, clean);
    }
    free(clean);
    if (!file_exists(path) || is_dir(path)) { free(path); return NULL; }
    char resolved[PATH_MAX];
    if (realpath(path, resolved)) {
        free(path);
        return xstrdup(resolved);
    }
    return path;
}

static char **repl_find_images(const char *cwd, const char *text, int *count_out) {
    char **found = NULL;
    int n = 0, cap = 0;
    const char *p = text ? text : "";
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        StrBuf tok;
        sb_init(&tok);
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            while (*p && *p != q) {
                if (*p == '\\' && q == '"' && p[1]) p++;
                sb_addch(&tok, *p++);
            }
            if (*p == q) p++;
        } else {
            while (*p && !isspace((unsigned char)*p)) {
                if (*p == '\\' && p[1]) p++;
                sb_addch(&tok, *p++);
            }
        }
        char *token = sb_detach(&tok);
        char *path = repl_resolve_image(cwd, token);
        free(token);
        if (!path) continue;
        int dup = 0;
        for (int i = 0; i < n; i++) if (strcmp(found[i], path) == 0) dup = 1;
        if (dup) {
            free(path);
            continue;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 4;
            found = xrealloc(found, (size_t)cap * sizeof(char *));
        }
        found[n++] = path;
    }
    *count_out = n;
    return found;
}

static void repl_candidate_add(char ***arr, int *n, int *cap, const char *cand) {
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *arr = xrealloc(*arr, (size_t)*cap * sizeof(char *));
    }
    (*arr)[(*n)++] = xstrdup(cand);
}

static int repl_is_image_file(const char *path) {
    size_t len = 0;
    char *data = read_file(path, &len);
    if (!data) return 0;
    int ok = 0;
    if (len >= 8 && memcmp(data, "\211PNG\r\n\032\n", 8) == 0) ok = 1;
    else if (len >= 3 && (unsigned char)data[0] == 0xFF && (unsigned char)data[1] == 0xD8 &&
             (unsigned char)data[2] == 0xFF) ok = 1;
    else if (len >= 6 && (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0)) ok = 1;
    else if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) ok = 1;
    free(data);
    return ok;
}

static char *repl_quote_path(const char *path) {
    if (!strpbrk(path, " \t\"'\\")) return xstrdup(path);
    StrBuf sb;
    sb_init(&sb);
    sb_addch(&sb, '"');
    for (const char *p = path; *p; p++) {
        if (*p == '"' || *p == '\\') sb_addch(&sb, '\\');
        sb_addch(&sb, *p);
    }
    sb_addch(&sb, '"');
    return sb_detach(&sb);
}

#if !defined(__APPLE__)
static int repl_capture_to_file(char *const argv[], const char *path) {
    char *out = NULL;
    size_t len = 0;
    int rc = run_capture(argv, NULL, &out, &len);
    int ok = 0;
    if (rc == 0 && out && len > 0 && write_file(path, out, len) == 0) ok = 1;
    free(out);
    return ok;
}
#endif

/* Ctrl-V：尝试从系统剪贴板读取图片并保存到会话 images/，返回要插入输入框的路径。
 * 失败时返回 NULL，并在 err_out（若非空）写入原因。 */
static char *repl_clipboard_image_impl(Agent *a, char **err_out) {
    if (err_out) *err_out = NULL;
    char *imgdir = path_join(a->root, "images");
    mkdir_p(imgdir, 0700);
    char rnd[9];
    random_hex(rnd, 4);
    char *path = xasprintf("%s/clipboard-%s.png", imgdir, rnd);
    free(imgdir);
    int ok = 0;
    {
        char *argv[] = {"pngpaste", path, NULL};
        char *out = NULL;
        size_t olen = 0;
        int rc = run_capture(argv, NULL, &out, &olen);
        free(out);
        if (rc == 0 && file_exists(path) && file_size(path) > 0) ok = 1;
    }
#if defined(__APPLE__)
    if (!ok) {
        unlink(path);
        StrBuf esc;
        sb_init(&esc);
        for (const char *p = path; *p; p++) {
            if (*p == '\\' || *p == '"') sb_addch(&esc, '\\');
            sb_addch(&esc, *p);
        }
        char *script = xasprintf("set pngData to the clipboard as «class PNGf»\n"
                                 "set outFile to open for access POSIX file \"%s\" with write permission\n"
                                 "write pngData to outFile\n"
                                 "close access outFile", esc.data ? esc.data : "");
        sb_free(&esc);
        char *argv[] = {"osascript", "-e", script, NULL};
        char *out = NULL;
        size_t olen = 0;
        int rc = run_capture(argv, NULL, &out, &olen);
        free(out);
        free(script);
        if (rc == 0 && file_exists(path) && file_size(path) > 0) ok = 1;
    }
#else
    if (!ok) {
        unlink(path);
        char *argv1[] = {"wl-paste", "--no-newline", "--type", "image/png", NULL};
        ok = repl_capture_to_file(argv1, path);
    }
    if (!ok) {
        unlink(path);
        char *argv2[] = {"xclip", "-selection", "clipboard", "-t", "image/png", "-o", NULL};
        ok = repl_capture_to_file(argv2, path);
    }
#endif
    if (ok && !repl_is_image_file(path)) ok = 0;
    if (!ok) {
        unlink(path);
        free(path);
        if (err_out) *err_out = xstrdup("No image on the clipboard.");
        return NULL;
    }
    char *quoted = repl_quote_path(path);
    free(path);
    return quoted;
}

static char *repl_clipboard_image(void *ud) {
    char *err = NULL;
    char *out = repl_clipboard_image_impl(ud, &err);
    if (!out && err) {
        fputs("\r\n", stdout);
        fputs(err, stdout);
        fputs("\r\n", stdout);
        fflush(stdout);
    }
    free(err);
    return out;
}

static char **repl_completer(const char *line, size_t cursor, void *ud) {
    Agent *a = ud;
    if (!line || cursor == 0 || line[0] != '/') return NULL;
    if (cursor >= 9 && strncasecmp(line, "/profile ", 9) == 0) {
        for (size_t i = 9; i < cursor; i++) if (isspace((unsigned char)line[i])) return NULL;
        char *pfx = xstrndup(line + 9, cursor - 9);
        size_t pl2 = strlen(pfx);
        int pn = 0;
        char **pnames = config_profile_names(&pn);
        char **pout = NULL;
        int poutn = 0, poutcap = 0;
        for (int i = 0; i < pn; i++) {
            if (strncasecmp(pnames[i], pfx, pl2) == 0) repl_candidate_add(&pout, &poutn, &poutcap, pnames[i]);
        }
        config_profile_names_free(pnames, pn);
        free(pfx);
        if (poutn == 0) {
            free(pout);
            return NULL;
        }
        pout = xrealloc(pout, (size_t)(poutn + 1) * sizeof(char *));
        pout[poutn] = NULL;
        return pout;
    }
    for (size_t i = 0; i < cursor; i++) if (isspace((unsigned char)line[i])) return NULL;
    char *prefix = xstrndup(line, cursor);
    size_t pl = strlen(prefix);
    char **out = NULL;
    int n = 0, cap = 0;
    static const char *builtins[] = {"/help", "/model", "/profile", "/provider", "/effort", "/context", "/undo",
                                     "/rewind", "/worktree", "/export", "/cost", "/status", "/quit", "/exit", NULL};
    for (int i = 0; builtins[i]; i++) {
        if (strncasecmp(builtins[i], prefix, pl) == 0) repl_candidate_add(&out, &n, &cap, builtins[i]);
    }
    const char *cwd = a && a->cfg.workdir && *a->cfg.workdir ? a->cfg.workdir : ".";
    int trusted = a ? repl_trusted(a) : 0;
    int ucn = 0;
    char **uc = session_user_command_names(cwd, trusted, &ucn);
    for (int i = 0; i < ucn; i++) {
        char *cand = xasprintf("/%s", uc[i]);
        if (strncasecmp(cand, prefix, pl) == 0) repl_candidate_add(&out, &n, &cap, cand);
        free(cand);
    }
    session_user_command_names_free(uc, ucn);
    free(prefix);
    if (n == 0) {
        free(out);
        return NULL;
    }
    out = xrealloc(out, (size_t)(n + 1) * sizeof(char *));
    out[n] = NULL;
    return out;
}

static int repl_is_builtin_command(const char *line) {
    size_t n = 0;
    while (line[n] && line[n] != ' ' && line[n] != '\t') n++;
    static const char *names[] = {"/quit", "/exit", "/help", "/model", "/profile", "/provider", "/effort",
                                  "/context", "/undo", "/rewind", "/worktree", "/export", "/cost", "/status", NULL};
    for (int i = 0; names[i]; i++) {
        if (strlen(names[i]) == n && strncmp(line, names[i], n) == 0) return 1;
    }
    return 0;
}

static int repl_looks_like_command(const char *line) {
    if (line[0] != '/') return 0;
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

static void repl_shell(Agent *a, const char *line) {
    int share = !(line[1] == '!');
    const char *cmd = share ? line + 1 : line + 2;
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    if (!*cmd) return;
    const char *cwd = a->cfg.workdir && *a->cfg.workdir ? a->cfg.workdir : ".";
    char *argv[] = {"bash", "-lc", (char *)cmd, NULL};
    char *out = NULL;
    int rc = run_capture_merged(argv, cwd, &out, NULL);
    if (!out) out = xstrdup("");
    printf("$ %s\n", cmd);
    if (*out) {
        fputs(out, stdout);
        if (out[strlen(out) - 1] != '\n') fputc('\n', stdout);
    }
    fflush(stdout);
    if (!share) {
        free(out);
        return;
    }
    size_t limit = (size_t)(a->cfg.tool_output_max_chars > 0 ? a->cfg.tool_output_max_chars : 40000);
    size_t olen = strlen(out);
    char *shown = olen > limit
        ? xasprintf("%.*s\n…[%zu chars truncated]", (int)limit, out, olen - limit)
        : xstrdup(out);
    size_t sl = strlen(shown);
    while (sl > 0 && (shown[sl - 1] == '\n' || shown[sl - 1] == '\r')) shown[--sl] = '\0';
    char *shared = xasprintf("I ran this command myself:\n$ %s\n%s\n[exit %d]", cmd, shown, rc);
    if (agent_add_user_context(a, shared) == 0) {
        fprintf(stderr, "The model will see this output with your next message (!! runs without sharing).\n");
    } else {
        fprintf(stderr, "The session is being used by another shellloom process; this output was not shared.\n");
    }
    fflush(stderr);
    free(shared);
    free(shown);
    free(out);
}

static int repl_slash(Agent *a, const char *line, ReplUi *ui) {
    /* 返回 1 表示继续，0 表示退出 */
    char *copy = xstrdup(line);
    char *save = NULL;
    char *cmd = strtok_r(copy, " \t", &save);
    char *rest = save ? trim_dup(save) : xstrdup("");
    int cont = 1;
    if (!cmd) {
        free(copy); free(rest);
        return 1;
    }
    if (strcmp(cmd, "/quit") == 0 || strcmp(cmd, "/exit") == 0) {
        cont = 0;
    } else if (strcmp(cmd, "/help") == 0 || strcmp(cmd, "?") == 0) {
        repl_help();
    } else if (strcmp(cmd, "/model") == 0) {
        if (!rest[0]) {
            printf("model: %s\nprovider: %s\ncontext window: %ld tokens\n", a->cfg.model ? a->cfg.model : "(unset)",
                   a->cfg.provider ? a->cfg.provider : "", a->cfg.context_window);
        } else {
            char *old = xstrdup(a->cfg.model ? a->cfg.model : "");
            int same = strcmp(old, rest) == 0;
            free(a->cfg.model);
            a->cfg.model = xstrdup(rest);
            config_apply_gateway_route(&a->cfg, rest);
            if (!same) config_apply_model_switch(&a->cfg, rest);
            char *note = xasprintf("[harness] the person switched the model from %s to %s.", old, rest);
            agent_add_note(a, note);
            Json *f = j_obj();
            j_obj_set_str(f, "model", rest);
            j_obj_set_str(f, "before", old);
            j_obj_set_str(f, "after", rest);
            agent_journal(a, "api_switch", f);
            agent_save_config(a);
            agent_save_transcript(a, 1);
            agent_save_meta(a);
            printf("model set to %s (context window: %ld)\n", rest, a->cfg.context_window);
            free(note);
            free(old);
        }
    } else if (strcmp(cmd, "/profile") == 0) {
        char *arg = trim_dup(rest);
        if (!arg[0] || strcmp(arg, "list") == 0) {
            int pn = 0;
            char **names = config_profile_names(&pn);
            Json *settings = settings_read();
            const char *active = j_get_str(settings, "active_profile");
            if (pn == 0) {
                printf("No profiles saved. Use /profile save NAME to save the current connection.\n");
            } else {
                printf("profiles:\n");
                for (int i = 0; i < pn; i++) {
                    printf("  %s%s\n", names[i],
                           active && strcmp(active, names[i]) == 0 ? " (active)" : "");
                }
            }
            config_profile_names_free(names, pn);
            j_free(settings);
        } else if (strcmp(arg, "save") == 0 || starts_with(arg, "save ")) {
            char *name = starts_with(arg, "save ") ? trim_dup(arg + 5) : xstrdup("");
            if (!*name) {
                fprintf(stderr, "Usage: /profile save NAME\n");
            } else {
                char *err = NULL;
                if (config_save_profile(&a->cfg, name, &err) != 0) {
                    fprintf(stderr, "%s\n", err ? err : "Could not save profile.");
                } else {
                    Json *f = j_obj();
                    j_obj_set_str(f, "profile", name);
                    agent_journal(a, "profile_save", f);
                    printf("profile saved as %s\n", name);
                }
                free(err);
            }
            free(name);
        } else {
            char *name = trim_dup(starts_with(arg, "use ") ? arg + 4 : arg);
            char *before_provider = xstrdup(a->cfg.provider ? a->cfg.provider : "");
            char *before_model = xstrdup(a->cfg.model ? a->cfg.model : "");
            char *err = NULL;
            if (config_apply_profile(&a->cfg, name, &err) != 0) {
                fprintf(stderr, "%s\n", err ? err : "Unknown profile.");
            } else {
                agent_reload_prompt(a);
                config_set_active_profile(name);
                char *note = xasprintf("[harness] the person switched to profile \"%s\" (provider %s, model %s).",
                                       name, a->cfg.provider ? a->cfg.provider : "",
                                       a->cfg.model ? a->cfg.model : "");
                agent_add_note(a, note);
                Json *f = j_obj();
                j_obj_set_str(f, "profile", name);
                j_obj_set_str(f, "provider_before", before_provider);
                j_obj_set_str(f, "provider_after", a->cfg.provider ? a->cfg.provider : "");
                j_obj_set_str(f, "model_before", before_model);
                j_obj_set_str(f, "model_after", a->cfg.model ? a->cfg.model : "");
                agent_journal(a, "profile_switch", f);
                agent_save_config(a);
                agent_save_transcript(a, 1);
                agent_save_meta(a);
                printf("profile set to %s (provider %s, model %s)\n", name,
                       a->cfg.provider ? a->cfg.provider : "", a->cfg.model ? a->cfg.model : "");
                free(note);
            }
            free(err);
            free(name);
            free(before_provider);
            free(before_model);
        }
        free(arg);
    } else if (strcmp(cmd, "/provider") == 0) {
        if (!rest[0]) {
            printf("provider: %s\napi_base: %s\n", a->cfg.provider ? a->cfg.provider : "", a->cfg.api_base ? a->cfg.api_base : "");
        } else {
            char *psave = NULL;
            char *name = strtok_r(rest, " \t", &psave);
            char *base = psave ? trim_dup(psave) : xstrdup("");
            if (!provider_valid_name(name)) {
                fprintf(stderr, "Unknown provider %s. Choose openai-responses, anthropic or openai-chat.\n", name ? name : "");
            } else {
                char *old = xstrdup(a->cfg.provider ? a->cfg.provider : "");
                free(a->cfg.provider);
                a->cfg.provider = xstrdup(name);
                free(a->cfg.api_base);
                a->cfg.api_base = base[0] ? xstrdup(base) : xstrdup(provider_default_api_base(name));
                free(a->cfg.api_key_env);
                a->cfg.api_key_env = NULL;
                agent_reload_prompt(a);
                char *note = xasprintf("[harness] the person switched the provider from %s to %s (api_base %s).",
                                       old, name, a->cfg.api_base);
                agent_add_note(a, note);
                Json *f = j_obj();
                j_obj_set_str(f, "model", a->cfg.model ? a->cfg.model : "");
                j_obj_set_str(f, "before", old);
                j_obj_set_str(f, "after", name);
                agent_journal(a, "api_switch", f);
                agent_save_config(a);
                agent_save_transcript(a, 1);
                agent_save_meta(a);
                printf("provider set to %s (api_base %s). Use /model NAME if the model belongs to another API.\n",
                       name, a->cfg.api_base);
                free(note); free(old);
            }
            free(base);
        }
    } else if (strcmp(cmd, "/effort") == 0) {
        if (!rest[0]) {
            printf("reasoning effort: %s\n", a->cfg.reasoning_effort ? a->cfg.reasoning_effort : "");
        } else {
            static const char *levels[] = {"none", "low", "medium", "high", "xhigh", "max", NULL};
            int ok = 0;
            for (int i = 0; levels[i]; i++) if (strcmp(rest, levels[i]) == 0) ok = 1;
            if (strcmp(rest, "persistent") == 0) {
                if (!config_supports_persistent(&a->cfg, a->cfg.model)) {
                    fprintf(stderr, "reasoning_effort=persistent requires model gpt-6.3-astra on openai-responses "
                                    "with an API key and no gateway.\n");
                } else {
                    free(a->cfg.reasoning_effort);
                    a->cfg.reasoning_effort = xstrdup("persistent");
                    agent_save_config(a);
                    printf("reasoning effort set to persistent\n");
                }
            } else if (!ok) {
                fprintf(stderr, "Unknown effort %s. Choose none, low, medium, high, xhigh, max or persistent.\n", rest);
            } else {
                char *fitted = config_fit_effort(&a->cfg, a->cfg.model, rest);
                free(a->cfg.reasoning_effort);
                a->cfg.reasoning_effort = fitted ? fitted : xstrdup(rest);
                agent_save_config(a);
                printf("reasoning effort set to %s\n", a->cfg.reasoning_effort);
            }
        }
    } else if (strcmp(cmd, "/context") == 0) {
        char *tp = path_join(a->root, "transcript.json");
        const char *ed = getenv("VISUAL");
        if (!ed || !*ed) ed = getenv("EDITOR");
        if (!ed || !*ed) ed = "vi";
        char *sh = xasprintf("%s \"%s\"", ed, tp);
        printf("Opening %s in %s…\n", tp, ed);
        fflush(stdout);
        int rc = system(sh);
        if (rc != 0) fprintf(stderr, "editor exited with status %d\n", rc);
        else printf("Edits to transcript.json will be adopted before the next model call.\n");
        free(sh); free(tp);
    } else if (strcmp(cmd, "/undo") == 0) {
        char *arg = trim_dup(rest);
        int force = 0;
        if (strcmp(arg, "--force") == 0) force = 1;
        else if (*arg) {
            fprintf(stderr, "Usage: /undo [--force]\n");
            free(arg);
            goto command_done;
        }
        free(arg);
        char *summary = NULL;
        int urc = agent_undo_files(a, force, &summary);
        if (urc == 0) {
            printf("%s\n", summary ? summary : "Undone.");
        } else if (urc == 1) {
            printf("%s\n", summary ? summary : "Nothing to undo in this session.");
        } else {
            fprintf(stderr, "%s\n", summary ? summary : "Could not undo.");
        }
        free(summary);
    } else if (strcmp(cmd, "/rewind") == 0) {
        char *arg = trim_dup(rest);
        int force = 0;
        if (strcmp(arg, "--force") == 0) force = 1;
        else if (*arg) {
            fprintf(stderr, "Usage: /rewind [--force]\n");
            free(arg);
            goto command_done;
        }
        free(arg);
        char *summary = NULL;
        int rrc = agent_rewind_files(a, force, &summary);
        if (rrc == 0) {
            printf("%s\n", summary ? summary : "Rewound.");
        } else if (rrc == 1) {
            printf("%s\n", summary ? summary : "Nothing to rewind in this session.");
        } else {
            fprintf(stderr, "%s\n", summary ? summary : "Could not rewind.");
        }
        free(summary);
    } else if (strcmp(cmd, "/worktree") == 0) {
        char *arg = trim_dup(rest);
        SessionInfo info;
        session_read_info(a->root, &info);
        if (!arg[0] || strcmp(arg, "show") == 0) {
            if (info.worktree_branch && *info.worktree_branch) {
                printf("worktree: %s\nproject:  %s\nbranch:   %s\nbase:     %s\n",
                       a->cfg.workdir ? a->cfg.workdir : "", info.project ? info.project : "",
                       info.worktree_branch, info.worktree_base ? info.worktree_base : "");
            } else {
                printf("This session is not in a linked worktree.\n");
            }
        } else if (strcmp(arg, "merge") == 0) {
            const char *wd = a->cfg.workdir && *a->cfg.workdir ? a->cfg.workdir : ".";
            char *msg = NULL;
            int mrc = worktree_merge(wd, &msg);
            Json *f = j_obj();
            j_obj_set_str(f, "branch", info.worktree_branch ? info.worktree_branch : "");
            j_obj_set_bool(f, "ok", mrc == 0);
            j_obj_set_str(f, "summary", msg ? msg : "");
            agent_journal(a, "worktree_merge", f);
            if (mrc == 0) printf("%s\n", msg ? msg : "Merged.");
            else fprintf(stderr, "%s\n", msg ? msg : "Could not merge worktree.");
            free(msg);
        } else {
            fprintf(stderr, "Usage: /worktree [show|merge]\n");
        }
        session_info_free(&info);
        free(arg);
    } else if (strcmp(cmd, "/export") == 0) {
        char *file = NULL;
        int html = 0;
        if (!rest[0]) file = xstrdup("shellloom-session.md");
        else if (strcmp(rest, "html") == 0) { file = xstrdup("shellloom-session.html"); html = 1; }
        else { file = xstrdup(rest); html = ends_with(rest, ".html") || ends_with(rest, ".htm"); }
        char *text = html ? session_export_html(a->root) : session_export_markdown(a->root, 60);
        if (write_file(file, text, strlen(text)) == 0) printf("Exported to %s\n", file);
        else fprintf(stderr, "Could not write %s\n", file);
        free(text); free(file);
    } else if (strcmp(cmd, "/cost") == 0) {
        char *sl = agent_status_line(a);
        printf("%s\n", sl);
        free(sl);
        printf("model calls: %ld | tool calls: %ld | bash calls: %ld | model: %s\n",
               (long)j_get_num(a->meta, "model_calls", 0), (long)j_get_num(a->meta, "tool_calls", 0),
               (long)j_get_num(a->meta, "bash_calls", 0), a->cfg.model ? a->cfg.model : "");
    } else if (strcmp(cmd, "/status") == 0) {
        SessionInfo info;
        session_read_info(a->root, &info);
        printf("session:  %s\nmodel:    %s\nprovider: %s\napi_base: %s\nworkdir:  %s\nturns:    %ld\nitems:    %zu\napi key:  %s\n",
               a->root, a->cfg.model ? a->cfg.model : "", a->cfg.provider ? a->cfg.provider : "",
               a->cfg.api_base ? a->cfg.api_base : "", a->cfg.workdir ? a->cfg.workdir : "",
               (long)j_get_num(a->meta, "turn", 0), j_len(a->items),
               a->cfg.api_key_env ? a->cfg.api_key_env : "(none)");
        if (info.worktree_branch && *info.worktree_branch)
            printf("project:  %s\nbranch:   %s\n", info.project ? info.project : "", info.worktree_branch);
        session_info_free(&info);
    } else {
        fprintf(stderr, "Unknown command %s. Type /help for the list.\n", cmd);
    }
command_done:
    (void)ui;
    free(copy);
    free(rest);
    return cont;
}

/* ------------------------------------------------------------------ 运行中插话（steer，仅真实终端） */

typedef struct {
    Agent *a;
    atomic_int stop;
    pthread_t thread;
    int active;
} SteerReader;

static void *steer_reader_main(void *ud) {
    SteerReader *sr = ud;
    StrBuf line;
    sb_init(&line);
    char buf[512];
    while (!atomic_load(&sr->stop)) {
        struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n' || c == '\r') {
                if (line.len > 0) {
                    char *trimmed = trim_dup(line.data ? line.data : "");
                    if (*trimmed) {
                        agent_queue_user_text(sr->a, trimmed);
                        fprintf(stderr, "\r\n[steer] queued for the next step: %s\r\n", trimmed);
                        fflush(stderr);
                    }
                    free(trimmed);
                    sb_reset(&line);
                }
            } else {
                sb_addch(&line, c);
            }
        }
    }
    sb_free(&line);
    return NULL;
}

static void steer_start(SteerReader *sr, Agent *a) {
    memset(sr, 0, sizeof(*sr));
    sr->a = a;
    atomic_init(&sr->stop, 0);
    if (!a || !a->interactive) return;
    if (!is_tty(stdin) || !is_tty(stdout)) return;
    if (pthread_create(&sr->thread, NULL, steer_reader_main, sr) == 0) sr->active = 1;
}

static void steer_stop(SteerReader *sr) {
    if (!sr->active) return;
    atomic_store(&sr->stop, 1);
    pthread_join(sr->thread, NULL);
    sr->active = 0;
}

static void repl_banner(Agent *a) {
    SessionInfo info;
    session_read_info(a->root, &info);
    printf("\n%s %s — %s · %s\n", SL_NAME, SL_VERSION, a->cfg.model ? a->cfg.model : "(no model)",
           a->cfg.provider ? a->cfg.provider : "");
    printf("session %s\nworkdir %s\n", info.id ? info.id : "", a->cfg.workdir ? a->cfg.workdir : "");
    if (info.worktree_branch && *info.worktree_branch)
        printf("branch  %s (worktree of %s)\n", info.worktree_branch, info.project ? info.project : "");
    if (a->cfg.api_base && *a->cfg.api_base) printf("api     %s\n", a->cfg.api_base);
    printf("Type /help for commands, /quit to leave. Ctrl-C interrupts a running turn.\n\n");
    session_info_free(&info);
    fflush(stdout);
}

/* ------------------------------------------------------------------ 供 TUI 复用的入口 */

int repl_command_line(Agent *a, const char *line) {
    ReplUi ui = {.at_line_start = 1, .text_shown = 0};
    return repl_slash(a, line, &ui);
}

void repl_shell_line(Agent *a, const char *line) {
    repl_shell(a, line);
}

int repl_session_trusted(Agent *a) {
    return repl_trusted(a);
}

char **repl_extract_images(const char *cwd, const char *text, int *count_out) {
    return repl_find_images(cwd, text, count_out);
}

char *repl_paste_image(Agent *a, char **err_out) {
    return repl_clipboard_image_impl(a, err_out);
}

int repl_run(Agent *a, const char *initial_message) {
    if (is_tty(stdin) && is_tty(stdout)) return tui_run(a, initial_message);
    ReplUi ui = {.at_line_start = 1, .text_shown = 0};
    a->log_stderr = 0;
    a->cb.delta = ui_delta;
    a->cb.tool_start = ui_tool_start;
    a->cb.tool_end = ui_tool_end;
    a->cb.retry = ui_retry;
    a->cb.ud = &ui;
    le_set_completer(repl_completer, a);
    le_set_paste_provider(repl_clipboard_image, a);
    config_catalog_sync_later();
    repl_banner(a);
    char *pending = initial_message && *initial_message ? xstrdup(initial_message) : NULL;
    int exit_code = 0;
    while (1) {
        char *line = NULL;
        if (pending) {
            printf("> %s\n", pending);
            line = pending;
            pending = NULL;
        } else {
            LeStatus st = le_readline("> ", &line);
            if (st == LE_EOF) break;
            if (st == LE_INTERRUPT) continue;
        }
        int literal = line && (line[0] == ' ' || line[0] == '\t');
        char *trimmed = trim_dup(line);
        free(line);
        if (!trimmed[0]) { free(trimmed); continue; }
        le_add_history(trimmed);
        const char *cwd = a->cfg.workdir && *a->cfg.workdir ? a->cfg.workdir : ".";
        int trusted = repl_trusted(a);
        if (!literal && trimmed[0] == '!') {
            repl_shell(a, trimmed);
            free(trimmed);
            continue;
        }
        if (trimmed[0] == '/' && repl_is_builtin_command(trimmed)) {
            int cont = repl_slash(a, trimmed, &ui);
            free(trimmed);
            if (!cont) break;
            continue;
        }
        if (!literal && trimmed[0] == '/') {
            char *expanded = session_expand_command(cwd, trimmed, trusted);
            if (expanded) {
                free(trimmed);
                trimmed = expanded;
            } else if (repl_looks_like_command(trimmed)) {
                size_t n = 0;
                while (trimmed[n] && !isspace((unsigned char)trimmed[n])) n++;
                char *token = xstrndup(trimmed, n);
                fprintf(stderr, "No command %s. Type /help for the list; a space first sends it to the model.\n", token);
                free(token);
                free(trimmed);
                continue;
            }
        } else if (!literal && trimmed[0] != '/') {
            char *expanded = session_expand_inline_skills(cwd, trimmed, trusted);
            if (expanded) {
                free(trimmed);
                trimmed = expanded;
            }
        }
        agent_reset_cancel();
        ui.at_line_start = 1;
        ui.text_shown = 0;
        int nimages = 0;
        char **images = repl_find_images(cwd, trimmed, &nimages);
        if (nimages > 8) {
            fprintf(stderr, "Only 8 images can be attached per message; extra images were ignored.\n");
            for (int i = 8; i < nimages; i++) free(images[i]);
            nimages = 8;
        }
        for (int i = 0; i < nimages; i++) fprintf(stderr, "[image] %s\n", images[i]);
        if (nimages > 0) fflush(stderr);
        char *submit_text = NULL;
        if (j_len(a->items) == 0) {
            /* 新交互会话的首条消息与无界面模式一样，先附上环境与项目说明上下文。 */
            const char *cwd = a->cfg.workdir && *a->cfg.workdir ? a->cfg.workdir : ".";
            int include_project = j_get_bool(a->cfg.raw, "project_instructions", 0);
            char *ctx = session_context_block(cwd, include_project);
            submit_text = xasprintf("%s%s", ctx, trimmed);
            free(ctx);
        } else {
            submit_text = xstrdup(trimmed);
        }
        char *status = NULL, *summary = NULL;
        SteerReader steer;
        steer_start(&steer, a);
        agent_submit_with_images(a, submit_text, images, nimages, 1, &status, &summary);
        steer_stop(&steer);
        for (int i = 0; i < nimages; i++) free(images[i]);
        free(images);
        free(submit_text);
        free(trimmed);
        ui_ensure_nl(&ui);
        if (status && strcmp(status, "replied") == 0) {
            /* 文本已流式输出；这里无需重复。 */
        } else if (status && strcmp(status, "cancelled") == 0) {
            fprintf(stderr, "[interrupted]\n");
        } else {
            if (summary && *summary) fprintf(stderr, "\n[%s] %s\n", status ? status : "error", summary);
            else fprintf(stderr, "\n[%s]\n", status ? status : "error");
        }
        fflush(stdout);
        fflush(stderr);
        free(status);
        free(summary);
        ui.at_line_start = 1;
    }
    le_set_completer(NULL, NULL);
    le_set_paste_provider(NULL, NULL);
    le_clear_history();
    agent_session_end(a);
    return exit_code;
}
