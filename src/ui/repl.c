#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "repl.h"
#include "auth.h"
#include "lineedit.h"
#include "session.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    fprintf(stdout, "[retry %d/%d in %.1fs: %s]\n", attempt, max_attempts, wait_s, reason ? reason : "");
    fflush(stdout);
    ((ReplUi *)ud)->at_line_start = 1;
}

static void repl_help(void) {
    puts("Commands:\n"
         "  /help                 show this help\n"
         "  /model [NAME]         show or switch the model (saved to this session)\n"
         "  /provider [NAME] [API_BASE]  switch between openai-responses, anthropic and openai-chat\n"
         "  /effort [LEVEL]       show or set reasoning effort (none|low|medium|high|xhigh|max)\n"
         "  /context              open transcript.json in $EDITOR; your edit is adopted before the next call\n"
         "  /export [FILE]        export this session as Markdown (or HTML when FILE ends in .html)\n"
         "  /cost                 show context, token and cost totals\n"
         "  /status               show session, model and provider settings\n"
         "  /quit, /exit          leave the session\n"
         "  !command              run a shell command and share its output with the model\n"
         "  !!command             run a shell command without sharing it\n"
         "  /name [args]          send a user command, skill, /init or /review to the model\n"
         "\n"
         "Anything else is sent to the model. Press Ctrl-C while a turn runs to interrupt it.");
}

static int repl_trusted(Agent *a) {
    Json *v = j_get(a->cfg.raw, "project_instructions");
    if (v && v->type == J_BOOL) return v->u.b;
    return 1;
}

static int repl_is_builtin_command(const char *line) {
    size_t n = 0;
    while (line[n] && line[n] != ' ' && line[n] != '\t') n++;
    static const char *names[] = {"/quit", "/exit", "/help", "/model", "/provider", "/effort",
                                  "/context", "/export", "/cost", "/status", NULL};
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
            free(a->cfg.model);
            a->cfg.model = xstrdup(rest);
            long long w = context_window_for_model(rest);
            if (w > 0) a->cfg.context_window = (long)w;
            config_apply_gateway_route(&a->cfg, rest);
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
                fprintf(stderr, "reasoning_effort=persistent is not supported by this pure-C build; choose low..max or none.\n");
            } else if (!ok) {
                fprintf(stderr, "Unknown effort %s. Choose none, low, medium, high, xhigh or max.\n", rest);
            } else {
                free(a->cfg.reasoning_effort);
                a->cfg.reasoning_effort = xstrdup(rest);
                agent_save_config(a);
                printf("reasoning effort set to %s\n", rest);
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
        session_info_free(&info);
    } else {
        fprintf(stderr, "Unknown command %s. Type /help for the list.\n", cmd);
    }
    (void)ui;
    free(copy);
    free(rest);
    return cont;
}

static void repl_banner(Agent *a) {
    SessionInfo info;
    session_read_info(a->root, &info);
    printf("\n%s %s — %s · %s\n", SL_NAME, SL_VERSION, a->cfg.model ? a->cfg.model : "(no model)",
           a->cfg.provider ? a->cfg.provider : "");
    printf("session %s\nworkdir %s\n", info.id ? info.id : "", a->cfg.workdir ? a->cfg.workdir : "");
    if (a->cfg.api_base && *a->cfg.api_base) printf("api     %s\n", a->cfg.api_base);
    printf("Type /help for commands, /quit to leave. Ctrl-C interrupts a running turn.\n\n");
    session_info_free(&info);
    fflush(stdout);
}

int repl_run(Agent *a, const char *initial_message) {
    ReplUi ui = {.at_line_start = 1, .text_shown = 0};
    a->log_stderr = 0;
    a->cb.delta = ui_delta;
    a->cb.tool_start = ui_tool_start;
    a->cb.tool_end = ui_tool_end;
    a->cb.retry = ui_retry;
    a->cb.ud = &ui;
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
        agent_submit(a, submit_text, 1, &status, &summary);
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
    le_clear_history();
    agent_session_end(a);
    return exit_code;
}
