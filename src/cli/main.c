#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "agent.h"
#include "auth.h"
#include "config.h"
#include "events.h"
#include "http.h"
#include "lineedit.h"
#include "provider.h"
#include "repl.h"
#include "session.h"
#include "sha256.h"
#include "util.h"
#include "worktree.h"

#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    const char *name;
    const char *label;
    const char *provider;
    const char *env;
    const char *api_base; /* NULL 表示提供方默认地址 */
    const char *model;    /* NULL 表示沿用提供方默认模型 */
} Service;

static const Service SERVICES[] = {
    {"openai", "OpenAI", SL_PROVIDER_RESPONSES, "OPENAI_API_KEY", NULL, NULL},
    {"anthropic", "Anthropic", SL_PROVIDER_ANTHROPIC, "ANTHROPIC_API_KEY", NULL, NULL},
    {"openrouter", "OpenRouter", SL_PROVIDER_CHAT, "OPENROUTER_API_KEY", "https://openrouter.ai/api/v1", "anthropic/claude-opus-5.5"},
    {"aimlapi", "AI/ML API", SL_PROVIDER_CHAT, "AIMLAPI_API_KEY", "https://api.aimlapi.com/v1", "anthropic/claude-opus-5.5"},
    {"gemini", "Google Gemini", SL_PROVIDER_CHAT, "GEMINI_API_KEY", "https://generativelanguage.googleapis.com/v1beta/openai", "gemini-4-neon"},
    {"deepseek", "DeepSeek", SL_PROVIDER_RESPONSES, "DEEPSEEK_API_KEY", "https://api.deepseek.com", "deepseek-flash"},
    {"kimi", "Moonshot Kimi", SL_PROVIDER_CHAT, "MOONSHOT_API_KEY", "https://api.moonshot.ai/v1", "kimi-k3.1-pro"},
    {"kimi-cn", "Moonshot Kimi (CN)", SL_PROVIDER_CHAT, "MOONSHOT_API_KEY", "https://api.moonshot.cn/v1", "kimi-k3.1-pro"},
    {"qwen", "Alibaba Qwen", SL_PROVIDER_CHAT, "DASHSCOPE_API_KEY", "https://dashscope-intl.aliyuncs.com/compatible-mode/v1", "qwen3.8-max"},
    {"qwen-cn", "Alibaba Qwen (CN)", SL_PROVIDER_CHAT, "DASHSCOPE_API_KEY", "https://dashscope.aliyuncs.com/compatible-mode/v1", "qwen3.8-max"},
    {"zai", "Z.ai GLM", SL_PROVIDER_CHAT, "ZAI_API_KEY", "https://api.z.ai/api/paas/v4", "glm-5.3"},
    {"zhipu", "Zhipu GLM (CN)", SL_PROVIDER_CHAT, "ZHIPU_API_KEY", "https://open.bigmodel.cn/api/paas/v4", "glm-5.3"},
    {"minimax", "MiniMax", SL_PROVIDER_CHAT, "MINIMAX_API_KEY", "https://api.minimax.io/v1", "MiniMax-M3"},
    {"minimax-cn", "MiniMax (CN)", SL_PROVIDER_CHAT, "MINIMAX_API_KEY", "https://api.minimax.cn/v1", "MiniMax-M3"},
    {"xai", "xAI", SL_PROVIDER_CHAT, "XAI_API_KEY", "https://api.x.ai/v1", "grok-4.7"},
    {"groq", "Groq", SL_PROVIDER_CHAT, "GROQ_API_KEY", "https://api.groq.com/openai/v1", "openai/gpt-oss-120b"},
    {"mistral", "Mistral", SL_PROVIDER_CHAT, "MISTRAL_API_KEY", "https://api.mistral.ai/v1", "mistral-large-4"},
    {NULL, NULL, NULL, NULL, NULL, NULL}};

static const Service *find_service(const char *name) {
    if (!name) return NULL;
    for (int i = 0; SERVICES[i].name; i++) {
        if (strcmp(SERVICES[i].name, name) == 0) return &SERVICES[i];
    }
    return NULL;
}

static void print_services(FILE *f) {
    fprintf(f, "Available services for API-key sign-in:\n");
    for (int i = 0; SERVICES[i].name; i++) {
        fprintf(f, "  %-12s %-22s (%s)\n", SERVICES[i].name, SERVICES[i].label, SERVICES[i].env);
    }
}

static void print_help(FILE *f) {
    fprintf(f,
        "ShellLoom %s — a pure-C agent harness: one bash tool, self-managed context, a meter.\n"
        "\n"
        "Usage:\n"
        "  shellloom                         start an interactive session in this folder\n"
        "  shellloom \"fix the failing test\"  start interactive with a first message\n"
        "  shellloom -c                      continue the latest session here\n"
        "  shellloom -p \"task\"               headless: activity on stderr, final reply on stdout\n"
        "  shellloom -p - < task.txt         read the task from standard input\n"
        "  shellloom --resume [ID]           resume a session by ID prefix (latest when omitted)\n"
        "  shellloom --fork                  continue in a copy of the selected session\n"
        "  shellloom --worktree[=BRANCH]     start a new session in a linked git worktree\n"
        "\n"
        "Options:\n"
        "  --model NAME        model sent to the API\n"
        "  --effort LEVEL      reasoning effort: none|low|medium|high|xhigh|max\n"
        "  --provider NAME     openai-responses | anthropic | openai-chat (new sessions only)\n"
        "  --api-base URL      API base address (new sessions only)\n"
        "  --api-key-env VAR   environment variable holding the API key (new sessions only)\n"
        "  --profile NAME      use a named connection profile from ~/.shellloom/config.json\n"
        "  --worktree[=BRANCH] new sessions only: create a linked git worktree on a new branch\n"
        "  --json              headless only: emit JSON Lines events on stdout\n"
        "  -h, --help          show this help\n"
        "  --version           show version\n"
        "\n"
        "Commands:\n"
        "  login [SERVICE] [--default]   save an API key in ~/.shellloom/auth.json\n"
        "  logout [SERVICE]              remove a saved API key\n"
        "  status                        show sign-in and default provider settings\n"
        "  sessions [--all]              list sessions (this folder by default)\n"
        "  sessions show ID              show one session's details and counters\n"
        "  sessions export ID [--html] [-o FILE]   export a session\n"
        "  sessions delete ID            move a session to the trash under ~/.shellloom\n"
        "  worktree merge [ID]           merge a session's worktree branch into the main folder\n"
        "  worktree remove [ID] [--force]  remove a session's linked worktree (keeps its branch)\n"
        "  export [--html] [ID] [-o FILE]          shortcut for sessions export\n"
        "  trace [ID] [--request N] [-o FILE]      show or dump recorded model requests\n"
        "  trace [ID] --verify                    verify stored request bodies against hashes\n"
        "  skills                        list the skills visible in this directory\n"
        "  stats [--days N] [--by-model]  token/cost usage across recent sessions\n"
        "  gc [--days N] [--dry-run]     clean old trash and orphan call traces\n"
        "  models [--provider NAME]      show the default model and built-in catalog\n"
        "  check [SERVICE] [--provider P] [--api-base URL] [--model M]  live tiny agent check\n"
        "  doctor                        offline environment self-check\n"
        "  version                       show version\n"
        "\n"
        "Environment:\n"
        "  SHELLLOOM_HOME     profile directory (default ~/.shellloom)\n"
        "  SHELLLOOM_SESSION  existing session directory to run task.md headlessly when no task is given\n",
        SL_VERSION);
}

static char *read_all_stdin(void) {
    StrBuf sb;
    sb_init(&sb);
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) sb_addn(&sb, buf, n);
    return sb_detach(&sb);
}

static Json *overrides_new(void) { return j_obj(); }

static void override_set(Json *ov, const char *key, const char *val) {
    if (val && *val) j_obj_set_str(ov, key, val);
}

static char *join_positionals(char **pos, int n) {
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < n; i++) {
        if (i) sb_addch(&sb, ' ');
        sb_add(&sb, pos[i]);
    }
    return sb_detach(&sb);
}

/* ------------------------------------------------------------------ 子命令 */

static int cmd_login(int argc, char **argv) {
    int make_default = 0;
    const char *service = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--default") == 0) make_default = 1;
        else if (argv[i][0] == '-') {
            fprintf(stderr, "login: unknown option %s\n", argv[i]);
            return 1;
        } else if (!service) service = argv[i];
        else {
            fprintf(stderr, "login: unexpected argument %s\n", argv[i]);
            return 1;
        }
    }
    if (!service) {
        printf("Sign in with an API key. (ChatGPT OAuth sign-in is not included in this pure-C build.)\n");
        printf("Usage: shellloom login SERVICE [--default]\n\n");
        print_services(stdout);
        return 1;
    }
    const Service *svc = find_service(service);
    if (!svc) {
        fprintf(stderr, "Unknown service %s.\n", service);
        print_services(stderr);
        return 1;
    }
    char *prompt = xasprintf("%s API key (not shown): ", svc->label);
    char *key = read_secret_line(prompt);
    free(prompt);
    if (!key || !*key) {
        fprintf(stderr, "No key given; nothing was saved.\n");
        free(key);
        return 1;
    }
    /* 去掉首尾空白 */
    char *trimmed = trim_dup(key);
    free(key);
    if (!trimmed[0]) {
        fprintf(stderr, "No key given; nothing was saved.\n");
        free(trimmed);
        return 1;
    }
    if (auth_set_api_key(svc->env, trimmed) != 0) {
        fprintf(stderr, "Could not write the key store.\n");
        free(trimmed);
        return 1;
    }
    char *store = auth_store_path();
    printf("Saved in %s (only your account can read it). It is used when %s is not set in the environment.\n", store, svc->env);
    free(store);
    free(trimmed);
    Json *settings = settings_read();
    const char *cur = j_get_str(settings, "provider");
    int make = make_default || !cur || !*cur;
    if (make) {
        const char *api_base = svc->api_base ? svc->api_base : provider_default_api_base(svc->provider);
        const char *model = svc->model ? svc->model : provider_default_model(svc->provider);
        j_obj_set_str(settings, "provider", svc->provider);
        j_obj_set_str(settings, "api_base", api_base);
        j_obj_set_str(settings, "api_key_env", svc->env);
        if (model) j_obj_set_str(settings, "model", model);
        settings_write(settings);
        printf("New sessions use %s (%s, model %s).\n", svc->label, api_base, model ? model : "(choose with --model)");
    } else {
        char *flags = xasprintf("--provider %s --api-base %s --api-key-env %s%s%s", svc->provider,
                                svc->api_base ? svc->api_base : provider_default_api_base(svc->provider), svc->env,
                                svc->model ? " --model " : "", svc->model ? svc->model : "");
        printf("Use it with `shellloom %s`, or make it the default: `shellloom login %s --default`.\n", flags, service);
        free(flags);
    }
    j_free(settings);
    return 0;
}

static int cmd_logout(int argc, char **argv) {
    const char *service = argc > 0 ? argv[0] : NULL;
    if (service) {
        const Service *svc = find_service(service);
        if (!svc) {
            fprintf(stderr, "Unknown service %s.\n", service);
            return 1;
        }
        int removed = 0;
        auth_remove_api_key(svc->env, &removed);
        if (removed) printf("Removed the saved %s key (%s).\n", svc->label, svc->env);
        else printf("No saved key for %s.\n", svc->label);
        return 0;
    }
    int any = 0;
    for (int i = 0; SERVICES[i].name; i++) {
        /* 同一个环境变量只删一次 */
        int seen = 0;
        for (int k = 0; k < i; k++) if (strcmp(SERVICES[k].env, SERVICES[i].env) == 0) seen = 1;
        if (seen) continue;
        int removed = 0;
        auth_remove_api_key(SERVICES[i].env, &removed);
        if (removed) { printf("Removed %s (%s).\n", SERVICES[i].env, SERVICES[i].label); any = 1; }
    }
    if (!any) printf("No saved API keys.\n");
    return 0;
}

static int cmd_status(void) {
    char *home = sl_home();
    char *settings_path = path_join(home, "config.json");
    char *store = auth_store_path();
    printf("home:     %s\nsettings: %s\nkeys:     %s\n", home, settings_path, store);
    Json *settings = settings_read();
    const char *provider = j_get_str(settings, "provider");
    if (!provider) provider = SL_PROVIDER_RESPONSES;
    const char *model = j_get_str(settings, "model");
    if (!model) model = provider_default_model(provider);
    const char *base = j_get_str(settings, "api_base");
    if (!base) base = provider_default_api_base(provider);
    printf("default:  %s · %s · %s\n", provider, model ? model : "(no model)", base);
    printf("API keys:\n");
    for (int i = 0; SERVICES[i].name; i++) {
        int seen = 0;
        for (int k = 0; k < i; k++) if (strcmp(SERVICES[k].env, SERVICES[i].env) == 0) seen = 1;
        if (seen) continue;
        const char *envv = getenv(SERVICES[i].env);
        char *store_key = auth_api_key(SERVICES[i].env);
        int has_saved = 0;
        if (envv && *envv) has_saved = 2;
        else if (store_key) has_saved = 1;
        if (has_saved) printf("  %-28s %s\n", SERVICES[i].env, has_saved == 2 ? "set in environment" : "saved in auth.json");
        free(store_key);
    }
    int n = 0;
    char **all = session_list_all(&n);
    printf("sessions: %d under %s/sessions\n", n, home);
    for (int i = 0; i < n; i++) free(all[i]);
    free(all);
    j_free(settings);
    free(home); free(settings_path); free(store);
    return 0;
}

static char *session_title_of(const char *dir, const SessionInfo *info) {
    if (info->title && *info->title) return xstrdup(info->title);
    char *jpath = path_join(dir, "log/journal.jsonl");
    size_t len = 0;
    char *journal = read_file(jpath, &len);
    free(jpath);
    char *title = NULL;
    if (journal) {
        char *save = NULL;
        for (char *line = strtok_r(journal, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            Json *rec = j_parse(line, strlen(line), NULL);
            if (rec && rec->type == J_OBJ) {
                const char *kind = j_get_str(rec, "kind");
                const char *text = j_get_str(rec, "text");
                if (kind && strcmp(kind, "user") == 0 && text && *text) {
                    text = session_strip_context_prefix(text);
                    char *prefix = utf8_truncate_dup(text, 64);
                    StrBuf sb;
                    sb_init(&sb);
                    for (const char *p = prefix; *p; p++) {
                        char c = *p;
                        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
                        sb_addch(&sb, c);
                    }
                    title = sb_detach(&sb);
                    free(prefix);
                    j_free(rec);
                    break;
                }
            }
            j_free(rec);
        }
        free(journal);
    }
    if (!title) {
        char *tpath = path_join(dir, "task.md");
        char *task = read_file(tpath, NULL);
        free(tpath);
        if (task) {
            char *trimmed = trim_dup(task);
            title = utf8_truncate_dup(trimmed, 64);
            free(trimmed); free(task);
        }
    }
    if (!title) title = xstrdup("(no messages yet)");
    return title;
}

static char *resolve_session_arg(const char *id) {
    if (!id || strcmp(id, "latest") == 0) return session_latest();
    int matches = 0;
    return session_resolve(id, &matches);
}

static int cmd_worktree(int argc, char **argv) {
    if (argc < 1 || (strcmp(argv[0], "merge") != 0 && strcmp(argv[0], "remove") != 0)) {
        fprintf(stderr, "Usage: shellloom worktree merge [ID]\n"
                        "       shellloom worktree remove [ID] [--force]\n");
        return 1;
    }
    int merge = strcmp(argv[0], "merge") == 0;
    int force = 0;
    const char *id = NULL;
    for (int i = 1; i < argc; i++) {
        if (!merge && strcmp(argv[i], "--force") == 0) force = 1;
        else if (!id) id = argv[i];
        else {
            fprintf(stderr, "worktree %s: unexpected argument %s\n", argv[0], argv[i]);
            return 1;
        }
    }
    char *dir = resolve_session_arg(id);
    if (!dir) {
        fprintf(stderr, "No single session matches %s (see `shellloom sessions --all`).\n", id ? id : "latest");
        return 1;
    }
    SessionInfo info;
    session_read_info(dir, &info);
    if (!info.worktree_branch || !*info.worktree_branch) {
        fprintf(stderr, "Session %s was not started in a linked worktree.\n", path_basename(dir));
        session_info_free(&info);
        free(dir);
        return 1;
    }
    char *msg = NULL;
    int rc = merge ? worktree_merge(info.cwd, &msg) : worktree_remove(info.cwd, force, &msg);
    if (rc == 0) printf("%s\n", msg ? msg : (merge ? "Merged." : "Removed."));
    else fprintf(stderr, "%s\n", msg ? msg : (merge ? "Could not merge worktree." : "Could not remove worktree."));
    free(msg);
    session_info_free(&info);
    free(dir);
    return rc == 0 ? 0 : 1;
}

static int cmd_sessions(int argc, char **argv) {
    if (argc > 0 && strcmp(argv[0], "show") == 0) {
        if (argc < 2) { fprintf(stderr, "Usage: shellloom sessions show ID\n"); return 1; }
        char *dir = resolve_session_arg(argv[1]);
        if (!dir) {
            fprintf(stderr, "No single session matches %s (see `shellloom sessions --all`).\n", argv[1]);
            return 1;
        }
        SessionInfo info;
        session_read_info(dir, &info);
        char *title = session_title_of(dir, &info);
        char *cfgpath = path_join(dir, "config.json");
        Json *cfg = config_read_json(cfgpath);
        free(cfgpath);
        char *metapath = path_join(dir, ".state/meta.json");
        Json *meta = config_read_json(metapath);
        free(metapath);
        const char *model = cfg ? j_get_str(cfg, "model") : NULL;
        const char *provider = cfg ? j_get_str(cfg, "provider") : NULL;
        const char *status = meta ? j_get_str(meta, "status") : NULL;
        printf("id: %s\n", info.id && *info.id ? info.id : path_basename(dir));
        printf("directory: %s\n", dir);
        printf("cwd: %s\n", info.cwd ? info.cwd : "");
        if (info.worktree_branch && *info.worktree_branch) {
            printf("project: %s\n", info.project ? info.project : "");
            printf("worktree: %s\n", info.worktree_branch);
            printf("worktree_base: %s\n", info.worktree_base ? info.worktree_base : "");
        }
        printf("created: %s\n", info.created ? info.created : "");
        printf("mode: %s\n", info.interactive ? "interactive" : "headless");
        printf("title: %s\n", title);
        printf("model: %s\n", model ? model : "");
        printf("provider: %s\n", provider ? provider : "");
        printf("turn: %ld\n", (long)j_get_num(meta, "turn", 0));
        printf("model_calls: %ld\n", (long)j_get_num(meta, "model_calls", 0));
        printf("tool_calls: %ld\n", (long)j_get_num(meta, "tool_calls", 0));
        printf("bash_calls: %ld\n", (long)j_get_num(meta, "bash_calls", 0));
        printf("status: %s\n", status ? status : "");
        int known = meta ? j_get_bool(meta, "cost_known", 1) : 1;
        printf("cost_usd: %s%.6f\n", known ? "" : "unknown ", j_get_num(meta, "cost_usd", 0));
        printf("cost_known: %s\n", known ? "true" : "false");
        printf("input_tokens: %ld\n", (long)j_get_num(meta, "input_tokens", 0));
        printf("cached_tokens: %ld\n", (long)j_get_num(meta, "cached_tokens", 0));
        printf("output_tokens: %ld\n", (long)j_get_num(meta, "output_tokens", 0));
        free(title);
        j_free(cfg);
        j_free(meta);
        session_info_free(&info);
        free(dir);
        return 0;
    }
    if (argc > 0 && strcmp(argv[0], "export") == 0) {
        argv++, argc--;
        const char *id = NULL, *outfile = NULL;
        int html = 0;
        for (int i = 0; i < argc; i++) {
            if (strcmp(argv[i], "--html") == 0) html = 1;
            else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) outfile = argv[++i];
            else if (!id) id = argv[i];
            else { fprintf(stderr, "sessions export: unexpected argument %s\n", argv[i]); return 1; }
        }
        char *dir = resolve_session_arg(id);
        if (!dir) {
            fprintf(stderr, "No single session matches %s (see `shellloom sessions --all`).\n", id ? id : "latest");
            return 1;
        }
        char *content = html ? session_export_html(dir) : session_export_markdown(dir, 60);
        char *default_name = xasprintf("shellloom-%s.%s", path_basename(dir), html ? "html" : "md");
        const char *path = outfile ? outfile : default_name;
        if (write_file(path, content, strlen(content)) != 0) {
            fprintf(stderr, "Could not write %s: %s\n", path, strerror(errno));
            free(content); free(default_name); free(dir);
            return 1;
        }
        printf("Exported %s\n", path);
        free(content); free(default_name); free(dir);
        return 0;
    }
    if (argc > 0 && strcmp(argv[0], "delete") == 0) {
        if (argc < 2) { fprintf(stderr, "Usage: shellloom sessions delete ID\n"); return 1; }
        char *dir = resolve_session_arg(argv[1]);
        if (!dir) { fprintf(stderr, "No single session matches %s.\n", argv[1]); return 1; }
        int trc = session_trash(dir);
        if (trc == -2) {
            fprintf(stderr, "Session is in use by another shellloom process: %s\n", dir);
            free(dir);
            return 1;
        }
        if (trc != 0) {
            fprintf(stderr, "Could not delete %s\n", dir);
            free(dir);
            return 1;
        }
        printf("Moved to trash: %s\n", dir);
        free(dir);
        return 0;
    }
    int all = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--all") == 0) all = 1;
        else { fprintf(stderr, "sessions: unknown option %s\n", argv[i]); return 1; }
    }
    char cwdbuf[PATH_MAX];
    const char *cwd = getcwd(cwdbuf, sizeof(cwdbuf)) ? cwdbuf : ".";
    char resolved[PATH_MAX];
    const char *want = realpath(cwd, resolved) ? resolved : cwd;
    int n = 0;
    char **all_dirs = session_list_all(&n);
    printf("%-26s %-8s %-19s %s\n", "ID", "MODE", "CREATED", "TITLE");
    int shown = 0;
    for (int i = 0; i < n; i++) {
        SessionInfo info;
        if (session_read_info(all_dirs[i], &info) != 0) { session_info_free(&info); continue; }
        char target[PATH_MAX];
        const char *tcwd = realpath(info.cwd, target) ? target : info.cwd;
        char ptarget[PATH_MAX];
        const char *tproj = info.project && *info.project
                                ? (realpath(info.project, ptarget) ? ptarget : info.project)
                                : tcwd;
        if (!all && strcmp(tcwd, want) != 0 && strcmp(tproj, want) != 0) { session_info_free(&info); continue; }
        char *title = session_title_of(all_dirs[i], &info);
        char created[20] = "";
        if (info.created && strlen(info.created) >= 19) memcpy(created, info.created, 19);
        printf("%-26s %-8s %-19s %s\n", info.id ? info.id : path_basename(all_dirs[i]), info.interactive ? "tty" : "print",
               created, title);
        if (all) printf("    cwd: %s\n", info.cwd);
        if (info.worktree_branch && *info.worktree_branch)
            printf("    worktree: %s (project %s)\n", info.worktree_branch,
                   info.project ? info.project : "");
        free(title);
        session_info_free(&info);
        shown++;
    }
    if (shown == 0) printf("(no sessions%s)\n", all ? "" : " in this folder; use --all to list every session");
    for (int i = 0; i < n; i++) free(all_dirs[i]);
    free(all_dirs);
    return 0;
}

static int cmd_doctor(void) {
    int problems = 0;
    char *home = sl_home();
    char *probe = path_join(home, ".doctor-probe");
    int ok = write_file(probe, "ok", 2) == 0;
    if (ok) unlink(probe);
    printf("[%s] profile directory writable: %s\n", ok ? "ok" : "FAIL", home);
    if (!ok) problems++;
    free(probe);
    Json *settings = settings_read();
    printf("[ok] settings readable: %s/config.json\n", home);
    j_free(settings);
    char *argv_bash[] = {"bash", "-lc", "echo ok", NULL};
    char *out = NULL;
    int rc = run_capture(argv_bash, NULL, &out, NULL);
    ok = rc == 0 && out && strstr(out, "ok") != NULL;
    printf("[%s] bash available for the bash tool\n", ok ? "ok" : "FAIL");
    if (!ok) problems++;
    free(out);
    char *argv_git[] = {"git", "--version", NULL};
    out = NULL;
    ok = run_capture(argv_git, NULL, &out, NULL) == 0;
    char *gitline = out ? trim_dup(out) : xstrdup("optional");
    printf("[%s] git available: %s\n", ok ? "ok" : "warn", gitline);
    free(gitline);
    free(out);
    printf("[ok] libcurl: %s\n", curl_version());
    int n = 0;
    Json *saved = auth_saved_key_names();
    for (int i = 0; SERVICES[i].name; i++) {
        int seen = 0;
        for (int k = 0; k < i; k++) if (strcmp(SERVICES[k].env, SERVICES[i].env) == 0) seen = 1;
        if (seen) continue;
        char *key = auth_api_key(SERVICES[i].env);
        if (key) { printf("[ok] credential: %s\n", SERVICES[i].env); n++; }
        free(key);
    }
    if (n == 0) printf("[info] no API key configured yet; run `shellloom login openai` or `shellloom login anthropic`\n");
    j_free(saved);
    free(home);
    return problems ? 1 : 0;
}

static int cmd_unavailable(const char *what) {
    fprintf(stderr, "`shellloom %s` is not implemented in this pure-C build. See README.md (parity table) for what is covered.\n", what);
    return 1;
}


static char *trace_pretty_json(const char *raw) {
    Json *j = j_parse(raw, strlen(raw), NULL);
    if (!j) return xstrdup(raw);
    char *out = j_stringify(j, 1, NULL);
    j_free(j);
    if (!out) return xstrdup(raw);
    size_t l = strlen(out);
    char *with_nl = xmalloc(l + 2);
    memcpy(with_nl, out, l);
    with_nl[l] = '\n';
    with_nl[l + 1] = '\0';
    free(out);
    return with_nl;
}

static int cmd_trace(int argc, char **argv) {
    const char *id = NULL, *outfile = NULL;
    long req_num = -1;
    int verify = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--verify") == 0) verify = 1;
        else if (strcmp(argv[i], "--request") == 0 && i + 1 < argc) req_num = atol(argv[++i]);
        else if (starts_with(argv[i], "--request=")) req_num = atol(argv[i] + 10);
        else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) && i + 1 < argc) outfile = argv[++i];
        else if (argv[i][0] == '-') { fprintf(stderr, "trace: unknown option %s\n", argv[i]); return 1; }
        else if (!id) id = argv[i];
        else { fprintf(stderr, "trace: unexpected argument %s\n", argv[i]); return 1; }
    }
    char *dir = NULL;
    if (id) {
        int matches = 0;
        dir = session_resolve(id, &matches);
        if (!dir) {
            fprintf(stderr, "No single session matches %s (see `shellloom sessions --all`).\n", id);
            return 1;
        }
    } else {
        char cwdbuf[PATH_MAX];
        const char *cwd = getcwd(cwdbuf, sizeof(cwdbuf)) ? cwdbuf : ".";
        dir = session_for_cwd(cwd, 0);
        if (!dir) {
            fprintf(stderr, "No session here yet (pass a session ID).\n");
            return 1;
        }
    }
    char *tdir = provider_trace_dir(dir);
    char *rpath = path_join(tdir, "requests.jsonl");
    size_t raw_len = 0;
    char *raw = read_file(rpath, &raw_len);
    free(rpath);
    if (!raw) {
        fprintf(stderr, "%s has no call trace.\n", path_basename(dir));
        free(tdir); free(dir);
        return 1;
    }
    Json **recs = NULL;
    size_t nrecs = 0, cap = 0;
    char *save = NULL;
    for (char *line = strtok_r(raw, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        Json *rec = j_parse(line, strlen(line), NULL);
        if (!rec || rec->type != J_OBJ) { j_free(rec); continue; }
        if (nrecs == cap) { cap = cap ? cap * 2 : 32; recs = xrealloc(recs, cap * sizeof(Json *)); }
        recs[nrecs++] = rec;
    }
    long nreq = 0, nedit = 0, nfailed = 0;
    double trace_bytes = 0;
    for (size_t i = 0; i < nrecs; i++) {
        const char *kind = j_get_str(recs[i], "kind");
        trace_bytes += j_get_num(recs[i], "bytes", 0);
        if (kind && strcmp(kind, "request") == 0) nreq++;
        else if (kind && strcmp(kind, "edit") == 0) nedit++;
        else if (kind && strcmp(kind, "response") == 0 && !j_get_bool(recs[i], "ok", 1)) nfailed++;
    }
    int rc = 0;
    if (req_num >= 0) {
        Json *wanted = NULL;
        for (size_t i = 0; i < nrecs; i++) {
            if (strcmp(j_get_str(recs[i], "kind") ? j_get_str(recs[i], "kind") : "", "request") == 0 &&
                (long)j_get_num(recs[i], "n", 0) == req_num) { wanted = recs[i]; break; }
        }
        if (!wanted) {
            fprintf(stderr, "No request %ld; this session has 1 to %ld.\n", req_num, nreq);
            rc = 1;
        } else {
            const char *rel = j_get_str(wanted, "file");
            char *fp = path_join(tdir, rel ? rel : "");
            char *body = read_file(fp, NULL);
            free(fp);
            if (!body) {
                fprintf(stderr, "Request %ld body is missing.\n", req_num);
                rc = 1;
            } else {
                char *pretty = trace_pretty_json(body);
                char sha[65];
                sha256_hex(body, strlen(body), sha);
                const char *want_sha = j_get_str(wanted, "sha");
                int matches = want_sha && strcmp(sha, want_sha) == 0;
                if (outfile) {
                    if (write_file(outfile, pretty, strlen(pretty)) != 0) {
                        fprintf(stderr, "Could not write %s\n", outfile);
                        rc = 1;
                    } else printf("Request %ld written to %s%s\n", req_num, outfile,
                                  matches ? "" : " (it does NOT match the recorded hash)");
                } else fputs(pretty, stdout);
                free(pretty);
                free(body);
            }
        }
    } else if (verify) {
        long good = 0, bad = 0;
        for (size_t i = 0; i < nrecs; i++) {
            if (strcmp(j_get_str(recs[i], "kind") ? j_get_str(recs[i], "kind") : "", "request") != 0) continue;
            const char *rel = j_get_str(recs[i], "file");
            char *fp = path_join(tdir, rel ? rel : "");
            char *body = read_file(fp, NULL);
            free(fp);
            char sha[65];
            sha256_hex(body ? body : "", body ? strlen(body) : 0, sha);
            const char *want = j_get_str(recs[i], "sha");
            if (body && want && strcmp(sha, want) == 0) good++;
            else bad++;
            free(body);
        }
        printf("%ld of %ld requests match recorded hash%s", good, nreq, bad ? "; some do not.\n" : ".\n");
        rc = bad ? 1 : 0;
    } else {
        printf("%s · %ld requests (%ld failed) · %ld context edits · trace %.2f MB\n",
               path_basename(dir), nreq, nfailed, nedit, trace_bytes / 1000000.0);
        printf("   #  turn    bytes  outcome\n");
        for (size_t i = 0; i < nrecs; i++) {
            if (strcmp(j_get_str(recs[i], "kind") ? j_get_str(recs[i], "kind") : "", "request") != 0) continue;
            long n = (long)j_get_num(recs[i], "n", 0);
            Json *resp = NULL;
            for (size_t k = 0; k < nrecs; k++) {
                if (strcmp(j_get_str(recs[k], "kind") ? j_get_str(recs[k], "kind") : "", "response") == 0 &&
                    (long)j_get_num(recs[k], "n", 0) == n) { resp = recs[k]; break; }
            }
            printf("%4ld  %4ld  %7.0f  ", n, (long)j_get_num(recs[i], "turn", 0), j_get_num(recs[i], "bytes", 0));
            if (!resp) printf("no outcome (cut short)\n");
            else if (j_get_bool(resp, "ok", 0)) printf("ok · HTTP %.0f\n", j_get_num(resp, "status", 0));
            else printf("failed: HTTP %.0f%s\n", j_get_num(resp, "status", 0),
                        j_get_str(resp, "error") ? j_get_str(resp, "error") : "");
        }
        printf("shellloom trace ID --request N prints a request as sent; --verify checks stored bodies.\n");
    }
    for (size_t i = 0; i < nrecs; i++) j_free(recs[i]);
    free(recs);
    free(raw);
    free(tdir);
    free(dir);
    return rc;
}


static int cmd_skills(void) {
    char cwdbuf[PATH_MAX];
    const char *cwd = getcwd(cwdbuf, sizeof(cwdbuf)) ? cwdbuf : ".";
    int tr = settings_trust(cwd);
    int trusted = tr == 1;
    char *text = session_skills_text(cwd, trusted);
    if (text && *text) fputs(text, stdout);
    else printf("No skills.\n");
    free(text);
    if (!trusted) printf("This folder is not trusted, so its own skills are left out.\n");
    return 0;
}

/* 严格解析 --days：拒绝非数字、NaN/inf 与负数，避免把非法输入当作 0 天清空数据。 */
static int parse_days_value(const char *s, double *out) {
    if (!s || !*s) return 0;
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (!end || end == s || *end != '\0' || errno == ERANGE) return 0;
    if (!(v >= 0.0) || v > 1e9) return 0;
    *out = v;
    return 1;
}

static long long meta_ll_clamped(const Json *meta, const char *key) {
    double d = j_get_num(meta, key, 0);
    if (!(d > 0)) return 0;
    if (d > 1e12) d = 1e12;
    return (long long)d;
}

static void sat_add_ll(long long *a, long long b) {
    if (*a > LLONG_MAX - b) *a = LLONG_MAX;
    else *a += b;
}

static double meta_cost_clamped(const Json *meta) {
    double d = j_get_num(meta, "cost_usd", 0);
    if (!(d > 0)) return 0;
    if (d > 1e9) d = 1e9;
    return d;
}

typedef struct {
    char *model;
    long calls;
    long long input, cached, output, reasoning;
    double cost;
    int cost_known;
} StatRow;

static StatRow *stats_row(StatRow **rows, size_t *n, size_t *cap, const char *model) {
    for (size_t i = 0; i < *n; i++) if (strcmp((*rows)[i].model, model) == 0) return &(*rows)[i];
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 8; *rows = xrealloc(*rows, *cap * sizeof(StatRow)); }
    StatRow *r = &(*rows)[(*n)++];
    memset(r, 0, sizeof(*r));
    r->model = xstrdup(model);
    r->cost_known = 1;
    return r;
}

static int cmd_stats(int argc, char **argv) {
    double days = 7;
    int by_model = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--by-model") == 0) by_model = 1;
        else if (strcmp(argv[i], "--days") == 0) {
            if (i + 1 >= argc || !parse_days_value(argv[++i], &days)) {
                fprintf(stderr, "stats: --days needs a non-negative number\n");
                return 1;
            }
        } else if (starts_with(argv[i], "--days=")) {
            if (!parse_days_value(argv[i] + 7, &days)) {
                fprintf(stderr, "stats: --days needs a non-negative number\n");
                return 1;
            }
        } else { fprintf(stderr, "stats: unknown option %s\n", argv[i]); return 1; }
    }
    int ns = 0;
    char **dirs = session_list_all(&ns);
    StatRow *all = NULL;
    size_t nall = 0, call = 0;
    StatRow *by = NULL;
    size_t nbym = 0, cbym = 0;
    long shown = 0;
    double now = now_ts();
    for (int i = 0; i < ns; i++) {
        char *mp = path_join(dirs[i], ".state/meta.json");
        Json *meta = config_read_json(mp);
        free(mp);
        if (!meta || meta->type != J_OBJ) { j_free(meta); continue; }
        double t0 = j_get_num(meta, "t0", 0);
        if (days > 0 && t0 > 0 && now - t0 > days * 86400.0) { j_free(meta); continue; }
        char *cp = path_join(dirs[i], "config.json");
        Json *cfg = config_read_json(cp);
        free(cp);
        const char *model = cfg && cfg->type == J_OBJ ? j_get_str(cfg, "model") : NULL;
        if (!model || !*model) model = "(unknown)";
        long calls = (long)meta_ll_clamped(meta, "model_calls");
        long long in = meta_ll_clamped(meta, "input_tokens");
        long long cached = meta_ll_clamped(meta, "cached_tokens");
        long long out = meta_ll_clamped(meta, "output_tokens");
        long long reasoning = meta_ll_clamped(meta, "reasoning_tokens");
        int known = j_get_bool(meta, "cost_known", 1);
        double cost = known ? meta_cost_clamped(meta) : 0;
        StatRow *a = stats_row(&all, &nall, &call, "total");
        if (a->calls > LONG_MAX - calls) a->calls = LONG_MAX; else a->calls += calls;
        sat_add_ll(&a->input, in); sat_add_ll(&a->cached, cached);
        sat_add_ll(&a->output, out); sat_add_ll(&a->reasoning, reasoning);
        a->cost += cost; if (a->cost > 1e12) a->cost = 1e12; if (!known) a->cost_known = 0;
        StatRow *b = stats_row(&by, &nbym, &cbym, model);
        if (b->calls > LONG_MAX - calls) b->calls = LONG_MAX; else b->calls += calls;
        sat_add_ll(&b->input, in); sat_add_ll(&b->cached, cached);
        sat_add_ll(&b->output, out); sat_add_ll(&b->reasoning, reasoning);
        b->cost += cost; if (b->cost > 1e12) b->cost = 1e12; if (!known) b->cost_known = 0;
        shown++;
        j_free(meta);
        j_free(cfg);
    }
    printf("Sessions: %ld", shown);
    if (days > 0) printf(" (last %.6g days)", days);
    printf("\n");
    if (nall == 0) {
        printf("Model calls: 0\nTokens: input 0 (cached 0), output 0\nCost: $0.00\n");
    } else {
        StatRow *t = &all[0];
        printf("Model calls: %ld\n", t->calls);
        printf("Tokens: input %lld (cached %lld), output %lld%s\n", t->input, t->cached, t->output,
               t->reasoning > 0 ? "" : "");
        if (t->reasoning > 0) printf("Reasoning tokens: %lld\n", t->reasoning);
        if (t->cost_known) printf("Cost: $%.4f\n", t->cost);
        else printf("Cost: $%.4f (some sessions have unknown cost)\n", t->cost);
    }
    if (by_model) {
        for (size_t i = 0; i < nbym; i++) {
            StatRow *r = &by[i];
            printf("  %-28s %4ld calls  %10lld in  %10lld out", r->model, r->calls, r->input, r->output);
            if (r->cost_known) printf("  $%.4f", r->cost);
            printf("\n");
        }
    }
    for (size_t i = 0; i < nall; i++) free(all[i].model);
    free(all);
    for (size_t i = 0; i < nbym; i++) free(by[i].model);
    free(by);
    for (int i = 0; i < ns; i++) free(dirs[i]);
    free(dirs);
    return 0;
}

static long long tree_bytes(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return (long long)st.st_size;
    long long total = 0;
    DIR *d = opendir(path);
    if (!d) return 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char *c = path_join(path, ent->d_name);
        total += tree_bytes(c);
        free(c);
    }
    closedir(d);
    return total;
}

static int cmd_gc(int argc, char **argv) {
    double days = 30;
    int dry = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
        else if (strcmp(argv[i], "--days") == 0) {
            if (i + 1 >= argc || !parse_days_value(argv[++i], &days)) {
                fprintf(stderr, "gc: --days needs a non-negative number\n");
                return 1;
            }
        } else if (starts_with(argv[i], "--days=")) {
            if (!parse_days_value(argv[i] + 7, &days)) {
                fprintf(stderr, "gc: --days needs a non-negative number\n");
                return 1;
            }
        } else { fprintf(stderr, "gc: unknown option %s\n", argv[i]); return 1; }
    }
    char *home = sl_home();
    char *sessions = path_join(home, "sessions");
    char *trash = path_join(sessions, ".trash");
    double now = now_ts();
    long long reclaimed = 0;
    int removed = 0;
    if (is_dir(trash)) {
        DIR *d = opendir(trash);
        struct dirent *ent;
        while (d && (ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char *p = path_join(trash, ent->d_name);
            struct stat st;
            if (lstat(p, &st) == 0 && (days <= 0 || now - (double)st.st_mtime > days * 86400.0)) {
                long long bytes = tree_bytes(p);
                if (dry) printf("would remove trash %s (%.1f KB)\n", p, (double)bytes / 1024.0);
                else if (rm_rf(p) == 0) { printf("removed trash %s (%.1f KB)\n", p, (double)bytes / 1024.0); reclaimed += bytes; removed++; }
            }
            free(p);
        }
        if (d) closedir(d);
    }
    char *trace_root = path_join(home, "trace");
    if (is_dir(trace_root)) {
        DIR *d = opendir(trace_root);
        struct dirent *ent;
        while (d && (ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char *sess = path_join(sessions, ent->d_name);
            int alive = is_dir(sess);
            free(sess);
            if (alive) continue;
            char *p = path_join(trace_root, ent->d_name);
            long long bytes = tree_bytes(p);
            if (dry) printf("would remove orphan trace %s (%.1f KB)\n", p, (double)bytes / 1024.0);
            else if (rm_rf(p) == 0) { printf("removed orphan trace %s (%.1f KB)\n", p, (double)bytes / 1024.0); reclaimed += bytes; removed++; }
            free(p);
        }
        if (d) closedir(d);
    }
    if (dry) printf("dry run: nothing removed.\n");
    else printf("removed %d item(s), reclaimed %.1f KB.\n", removed, (double)reclaimed / 1024.0);
    free(trace_root); free(trash); free(sessions); free(home);
    return 0;
}


static int cmd_models(int argc, char **argv) {
    const char *provider_arg = NULL, *catalog_url = NULL;
    int sync = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--provider") == 0 && i + 1 < argc) provider_arg = argv[++i];
        else if (starts_with(argv[i], "--provider=")) provider_arg = argv[i] + 11;
        else if (strcmp(argv[i], "--sync") == 0) sync = 1;
        else if (strcmp(argv[i], "--catalog-url") == 0 && i + 1 < argc) catalog_url = argv[++i];
        else if (starts_with(argv[i], "--catalog-url=")) catalog_url = argv[i] + 14;
        else { fprintf(stderr, "models: unknown option %s\n", argv[i]); return 1; }
    }
    if (sync) {
        int count = 0;
        char *err = NULL;
        int rc = config_models_sync(catalog_url, &count, &err);
        if (rc != 0) {
            fprintf(stderr, "Could not sync model catalog: %s\n", err ? err : "error");
            free(err);
            return 1;
        }
        char *home = sl_home();
        char *path = path_join(home, "models.json");
        printf("Synced %d model entries into %s.\n", count, path);
        free(path); free(home);
        return 0;
    }
    Json *settings = settings_read();
    const char *provider = provider_arg ? provider_arg : j_get_str(settings, "provider");
    if (!provider || !*provider) provider = SL_PROVIDER_RESPONSES;
    if (!provider_valid_name(provider)) {
        fprintf(stderr, "Unknown provider %s; choose openai-responses, anthropic or openai-chat.\n", provider);
        j_free(settings);
        return 2;
    }
    const char *settings_prov = j_get_str(settings, "provider");
    if (!settings_prov || !*settings_prov) settings_prov = SL_PROVIDER_RESPONSES;
    const char *model = (strcmp(settings_prov, provider) == 0) ? j_get_str(settings, "model") : NULL;
    if (!model || !*model) model = provider_default_model(provider);
    const char *base = j_get_str(settings, "api_base");
    if (!base || !*base) base = provider_default_api_base(provider);
    printf("Default: %s · %s · %s\n", provider, model ? model : "(no model)", base ? base : "");
    size_t np = sizeof(SL_PRICES) / sizeof(SL_PRICES[0]);
    size_t nw = sizeof(SL_CONTEXT_WINDOWS) / sizeof(SL_CONTEXT_WINDOWS[0]);
    printf("Built-in catalog: %zu priced models, %zu context-window models\n", np, nw);
    {
        char *home = sl_home();
        char *mp = path_join(home, "models.json");
        Json *mc = config_read_json(mp);
        free(mp); free(home);
        if (mc && mc->type == J_OBJ) {
            Json *mods = j_get(mc, "models");
            printf("Catalog cache: %zu model(s) from %s\n", mods ? j_len(mods) : 0,
                   j_get_str(mc, "source") ? j_get_str(mc, "source") : "models.json");
        }
        j_free(mc);
    }
    for (size_t i = 0; i < nw; i++) {
        const char *name = SL_CONTEXT_WINDOWS[i].name;
        const PriceEntry *pe = pricing_lookup(name);
        if (pe) {
            printf("  %-28s window %8lld  input $%.2f/M  output $%.2f/M\n", name, SL_CONTEXT_WINDOWS[i].window,
                   pe->input * 1e6, pe->output * 1e6);
        } else {
            printf("  %-28s window %8lld\n", name, SL_CONTEXT_WINDOWS[i].window);
        }
    }
    j_free(settings);
    return 0;
}

static int cmd_check(int argc, char **argv) {
    const char *service = NULL, *prov_arg = NULL, *base_arg = NULL, *env_arg = NULL, *model_arg = NULL;
    const char *effort_arg = "low";
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--provider") == 0 && i + 1 < argc) prov_arg = argv[++i];
        else if (starts_with(argv[i], "--provider=")) prov_arg = argv[i] + 11;
        else if (strcmp(argv[i], "--api-base") == 0 && i + 1 < argc) base_arg = argv[++i];
        else if (starts_with(argv[i], "--api-base=")) base_arg = argv[i] + 11;
        else if (strcmp(argv[i], "--api-key-env") == 0 && i + 1 < argc) env_arg = argv[++i];
        else if (starts_with(argv[i], "--api-key-env=")) env_arg = argv[i] + 14;
        else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) model_arg = argv[++i];
        else if (starts_with(argv[i], "--model=")) model_arg = argv[i] + 8;
        else if (strcmp(argv[i], "--effort") == 0 && i + 1 < argc) effort_arg = argv[++i];
        else if (starts_with(argv[i], "--effort=")) effort_arg = argv[i] + 9;
        else if (argv[i][0] == '-') { fprintf(stderr, "check: unknown option %s\n", argv[i]); return 2; }
        else if (!service) service = argv[i];
        else { fprintf(stderr, "check: unexpected argument %s\n", argv[i]); return 2; }
    }
    const Service *svc = service ? find_service(service) : NULL;
    if (service && !svc) {
        fprintf(stderr, "Unknown service %s.\n", service);
        return 2;
    }
    Json *settings = settings_read();
    Json *ov = j_obj();
    const char *provider = prov_arg ? prov_arg : (svc ? svc->provider : j_get_str(settings, "provider"));
    if (!provider || !*provider) provider = SL_PROVIDER_RESPONSES;
    if (!provider_valid_name(provider)) {
        fprintf(stderr, "Unknown provider %s.\n", provider);
        j_free(ov); j_free(settings);
        return 2;
    }
    const char *base = base_arg ? base_arg : (svc ? svc->api_base : j_get_str(settings, "api_base"));
    const char *env = env_arg ? env_arg : (svc ? svc->env : j_get_str(settings, "api_key_env"));
    const char *model = model_arg ? model_arg : (svc ? svc->model : j_get_str(settings, "model"));
    if (!model || !*model) model = provider_default_model(provider);
    if (!model || !*model) {
        fprintf(stderr, "check needs a model: pass --model NAME.\n");
        j_free(ov); j_free(settings);
        return 2;
    }
    override_set(ov, "provider", provider);
    if (base && *base) override_set(ov, "api_base", base);
    if (env && *env) override_set(ov, "api_key_env", env);
    override_set(ov, "model", model);
    override_set(ov, "effort", effort_arg);
    char tmpl[] = "/tmp/shellloom-check-XXXXXX";
    if (!mkdtemp(tmpl)) { fprintf(stderr, "check: could not create temporary directory\n"); j_free(ov); j_free(settings); return 1; }
    char *td = xstrdup(tmpl);
    char *sdir = path_join(td, "session");
    char *work = path_join(td, "work");
    mkdir_p(sdir, 0700);
    mkdir_p(work, 0755);
    Json *cfg = config_new_session_json(work, 0, settings, ov);
    j_obj_set_num(cfg, "max_turns", 6);
    j_obj_set_bool(cfg, "status_line", 0);
    char *cpath = path_join(sdir, "config.json");
    config_write_json(cpath, cfg);
    free(cpath);
    const char *base_now = j_get_str(cfg, "api_base");
    const char *model_now = j_get_str(cfg, "model");
    printf("ShellLoom %s check: %s at %s (model %s, effort %s)\n", SL_VERSION, provider,
           base_now ? base_now : "", model_now ? model_now : "", effort_arg);
    char *tpath = path_join(sdir, "task.md");
    const char *task = "Use the bash tool to run: printf 'shellloom-check\\n'\nThen reply with the command output.\n";
    write_file_atomic(tpath, task, strlen(task), 0644);
    free(tpath);
    Agent *a = agent_new(sdir, 0);
    char *status = NULL, *summary = NULL;
    int rc = agent_run_headless(a, &status, &summary);
    Json *meta = a->meta;
    long calls = (long)j_get_num(meta, "model_calls", 0);
    int done = status && strcmp(status, "done") == 0;
    printf("  %s agent run: status %s after %ld model calls\n", done ? "OK" : "FAIL", status ? status : "error", calls);
    Json *items = a->items;
    int outputs = 0;
    for (size_t i = 0; i < j_len(items); i++) {
        Json *it = j_arr_get(items, i);
        if (it && strcmp(j_get_str(it, "type") ? j_get_str(it, "type") : "", "function_call_output") == 0) outputs++;
    }
    printf("  %s function tool call (bash) accepted and executed (%d result%s)\n", outputs > 0 ? "OK" : "FAIL",
           outputs, outputs == 1 ? "" : "s");
    if (!done && summary && *summary) printf("  detail: %s\n", summary);
    long in = (long)j_get_num(meta, "input_tokens", 0), cached = (long)j_get_num(meta, "cached_tokens", 0);
    long out = (long)j_get_num(meta, "output_tokens", 0);
    printf("  tokens: input %ld (cached %ld), output %ld\n", in, cached, out);
    int ok = rc == 0 && done && outputs > 0;
    printf("%s\n", ok ? "All checks passed." : "Some checks failed.");
    agent_free(a);
    free(status); free(summary);
    j_free(cfg); j_free(ov); j_free(settings);
    rm_rf(td);
    free(sdir); free(work); free(td);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ 运行辅助 */

static int ask_trust(const char *cwd) {
    int tr = settings_trust(cwd);
    if (tr != -1) return tr;
    int nf = 0;
    char **files = session_project_files(cwd, &nf);
    for (int i = 0; i < nf; i++) free(files[i]);
    free(files);
    if (nf == 0) return 1;
    fprintf(stderr, "This folder has instructions for the model (AGENTS.md). Trust this folder and load them? [y/N] ");
    fflush(stderr);
    char buf[64];
    if (!fgets(buf, sizeof(buf), stdin)) return 0;
    int yes = buf[0] == 'y' || buf[0] == 'Y';
    settings_set_trust(cwd, yes);
    return yes;
}

/* 新会话：把 CLI --profile 或 settings.active_profile 合并进 settings 副本。 */
static int apply_profile_settings(Json *settings, const char *cli_profile) {
    const char *name = (cli_profile && *cli_profile) ? cli_profile : j_get_str(settings, "active_profile");
    if (!name || !*name) return 0;
    char *err = NULL;
    if (config_profile_merge_settings(settings, name, &err) != 0) {
        if (cli_profile && *cli_profile) {
            fprintf(stderr, "%s\n", err ? err : "Unknown profile.");
            free(err);
            return -1;
        }
        fprintf(stderr, "shellloom: warning: %s\n", err ? err : "active profile not found");
    }
    free(err);
    return 0;
}

/* 续跑会话：把 CLI --profile 应用到已有 Agent。 */
static int apply_profile_agent(Agent *a, const char *profile) {
    if (!profile || !*profile) return 0;
    char *err = NULL;
    if (config_apply_profile(&a->cfg, profile, &err) != 0) {
        fprintf(stderr, "%s\n", err ? err : "Unknown profile.");
        free(err);
        return -1;
    }
    agent_reload_prompt(a);
    agent_save_config(a);
    return 0;
}

static void apply_overrides_agent(Agent *a, const Json *ov) {
    int changed = 0;
    const char *m = j_get_str(ov, "model");
    if (m && *m) {
        int same = a->cfg.model && strcmp(a->cfg.model, m) == 0;
        free(a->cfg.model);
        a->cfg.model = xstrdup(m);
        if (!same) config_apply_model_switch(&a->cfg, m);
        changed = 1;
    }
    const char *e = j_get_str(ov, "effort");
    if (e && *e) {
        const char *wanted = strcmp(e, "persistent") == 0 ? "high" : e;
        free(a->cfg.reasoning_effort);
        a->cfg.reasoning_effort = xstrdup(wanted);
        char *fitted = config_fit_effort(&a->cfg, a->cfg.model, wanted);
        if (fitted) {
            free(a->cfg.reasoning_effort);
            a->cfg.reasoning_effort = fitted;
        }
        changed = 1;
    }
    if (changed) agent_save_config(a);
}

static int headless_fail_code(int json_mode, const char *message, int code, const char *error_code) {
    if (json_mode) events_result_error(message, error_code);
    else fprintf(stderr, "%s\n", message);
    return code;
}

/* 新会话：如果请求了 --worktree，创建链接工作树并更新 cfgjson、config.json 与 session.json。
 * worktree_req 为 NULL 表示不使用 worktree；"" 表示自动生成分支名；其他为分支名。
 * 成功返回 0，workdir_out/branch_out 可为 NULL；失败返回 -1 并写 err_out。 */
static int session_apply_worktree(Json *cfgjson, const char *session_dir, const char *project_cwd,
                                  const char *worktree_req, char **workdir_out, char **branch_out,
                                  char **err_out) {
    if (workdir_out) *workdir_out = xstrdup(project_cwd);
    if (branch_out) *branch_out = NULL;
    if (err_out) *err_out = NULL;
    if (!worktree_req) return 0;
    const char *branch_in = *worktree_req ? worktree_req : NULL;
    char *branch = NULL, *root = NULL, *base = NULL, *err = NULL;
    char *path = worktree_create(project_cwd, branch_in, &branch, &root, &base, &err);
    free(root);
    if (!path) {
        if (err_out) *err_out = err ? err : xstrdup("Could not create worktree.");
        else free(err);
        return -1;
    }
    j_obj_set_str(cfgjson, "workdir", path);
    char *cfg_path = path_join(session_dir, "config.json");
    int wrc = config_write_json(cfg_path, cfgjson);
    free(cfg_path);
    int src = wrc == 0 ? session_set_worktree(session_dir, project_cwd, path, branch, base) : -1;
    if (wrc != 0 || src != 0) {
        char *msg = NULL;
        worktree_remove(path, 1, &msg);
        free(msg);
        if (err_out) *err_out = xstrdup("Could not save worktree metadata for the session.");
        free(path); free(branch); free(base);
        return -1;
    }
    if (workdir_out) {
        free(*workdir_out);
        *workdir_out = xstrdup(path);
    }
    if (branch_out) *branch_out = branch;
    else free(branch);
    free(base);
    free(path);
    return 0;
}

static int run_headless_new(const char *cwd, Json *cfgjson, const char *task, int json_mode,
                            const char *worktree_req) {
    if (!task || !*task) {
        return headless_fail_code(json_mode, "No task: give it after -p, or use `shellloom -p -` and write it to standard input.", 1, "empty_task");
    }
    char *dir = session_create(cwd, 0, cfgjson);
    if (!dir) {
        return headless_fail_code(json_mode, "Could not create a session directory.", 1, "session_create");
    }
    Config check;
    memset(&check, 0, sizeof(check));
    config_init_defaults(&check);
    config_load(&check, dir, NULL);
    char *problem = agent_credentials_problem(&check);
    config_free(&check);
    if (problem) {
        int rc = headless_fail_code(json_mode, problem, 1, "credentials");
        free(problem);
        rm_rf(dir);
        free(dir);
        return rc;
    }
    char *workdir = NULL, *wt_branch = NULL, *wt_err = NULL;
    if (session_apply_worktree(cfgjson, dir, cwd, worktree_req, &workdir, &wt_branch, &wt_err) != 0) {
        int rc = headless_fail_code(json_mode, wt_err ? wt_err : "Could not create worktree.", 1, "worktree");
        free(wt_err); free(workdir); free(wt_branch);
        rm_rf(dir);
        free(dir);
        return rc;
    }
    if (wt_branch && !json_mode)
        fprintf(stderr, "Worktree: %s (branch %s)\n", workdir ? workdir : "", wt_branch);
    const char *session_cwd = workdir ? workdir : cwd;
    int tr = settings_trust(cwd);
    int trusted = tr == 1;
    if (!trusted) {
        int nf = 0;
        char **files = session_project_files(cwd, &nf);
        for (int i = 0; i < nf; i++) free(files[i]);
        free(files);
        if (nf > 0 && !json_mode) {
            fprintf(stderr, "This folder is not trusted, so its AGENTS.md and project skills are left out. To load them, "
                            "run `shellloom` here once and trust the folder.\n");
        }
    }
    char *expanded = session_expand_command(session_cwd, task, trusted);
    const char *final_task = expanded ? expanded : task;
    char *context = session_context_block(session_cwd, trusted);
    char *taskmd = xasprintf("%s%s\n", context, final_task);
    char *tpath = path_join(dir, "task.md");
    write_file_atomic(tpath, taskmd, strlen(taskmd), 0644);
    free(tpath); free(taskmd); free(context);
    free(expanded);
    free(workdir);
    free(wt_branch);
    Agent *a = agent_new(dir, 0);
    EventStream *events = json_mode ? events_attach(a) : NULL;
    char *status = NULL, *summary = NULL;
    int rc = agent_run_headless(a, &status, &summary);
    if (json_mode) {
        events_result(a, status, summary, rc);
        events_free(events);
    } else if (summary && *summary) {
        FILE *out = rc == 0 ? stdout : stderr;
        fprintf(out, "%s\n", summary);
    }
    free(status); free(summary);
    agent_free(a);
    free(dir);
    return rc;
}

static int run_interactive(const char *cwd, const char *session_dir, Json *cfgjson, const Json *overrides,
                           const char *profile, const char *initial_message, int new_session,
                           const char *worktree_req) {
    char *dir = NULL;
    Agent *a = NULL;
    if (session_dir) {
        dir = xstrdup(session_dir);
        a = agent_new(dir, 1);
        agent_start(a);
        if (apply_profile_agent(a, profile) != 0) {
            agent_free(a);
            free(dir);
            return 2;
        }
        apply_overrides_agent(a, overrides);
    } else {
        int trusted = ask_trust(cwd);
        j_obj_set_bool(cfgjson, "project_instructions", trusted);
        char *problem = NULL;
        {
            Config check;
            memset(&check, 0, sizeof(check));
            config_init_defaults(&check);
            /* 用临时解析模拟 config_load 的合并结果需要目录；直接在创建后由 agent 读取更简单，
             * 这里仅根据传入的 cfgjson 检查官方地址缺 key 的情况。 */
            const char *prov = j_get_str(cfgjson, "provider");
            const char *base = j_get_str(cfgjson, "api_base");
            const char *env = j_get_str(cfgjson, "api_key_env");
            const char *own = provider_default_api_base(prov);
            int official = 0;
            if (own && *own && base) {
                size_t bl = strlen(base), ol = strlen(own);
                while (bl > 0 && base[bl - 1] == '/') bl--;
                while (ol > 0 && own[ol - 1] == '/') ol--;
                official = bl == ol && strncmp(base, own, ol) == 0;
            }
            if (official && prov && strcmp(prov, SL_PROVIDER_CHAT) != 0) {
                char *key = auth_api_key(env);
                if (key) free(key);
                else {
                    const char *use_env = env ? env : provider_default_api_key_env(prov);
                    if (strcmp(prov, SL_PROVIDER_ANTHROPIC) == 0) {
                        problem = xasprintf("No Anthropic API key. Save one with `shellloom login anthropic`, or set %s.",
                                            use_env);
                    } else {
                        problem = xasprintf("Not signed in. Save an API key with `shellloom login openai` (or set %s).", use_env);
                    }
                }
            }
            config_free(&check);
        }
        if (problem) {
            fprintf(stderr, "shellloom: warning: %s\n", problem);
            free(problem);
        }
        dir = session_create(cwd, 1, cfgjson);
        if (!dir) {
            fprintf(stderr, "Could not create a session directory.\n");
            return 1;
        }
        char *workdir = NULL, *wt_branch = NULL, *wt_err = NULL;
        if (session_apply_worktree(cfgjson, dir, cwd, worktree_req, &workdir, &wt_branch, &wt_err) != 0) {
            fprintf(stderr, "%s\n", wt_err ? wt_err : "Could not create worktree.");
            free(wt_err); free(workdir); free(wt_branch);
            rm_rf(dir);
            free(dir);
            return 1;
        }
        if (wt_branch && !is_tty(stdout))
            fprintf(stderr, "Worktree: %s (branch %s)\n", workdir ? workdir : "", wt_branch);
        free(workdir);
        free(wt_branch);
        a = agent_new(dir, 1);
        agent_start(a);
    }
    int rc = repl_run(a, initial_message);
    agent_free(a);
    free(dir);
    (void)new_session;
    return rc;
}

int main(int argc, char **argv) {
    agent_install_signal_handlers();
    http_global_init();

    if (argc >= 2) {
        const char *cmd = argv[1];
        if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
            print_help(stdout);
            return 0;
        }
        if (strcmp(cmd, "version") == 0 || strcmp(cmd, "--version") == 0 || strcmp(cmd, "-V") == 0) {
            printf("%s %s\n", SL_NAME, SL_VERSION);
            return 0;
        }
        if (strcmp(cmd, "login") == 0) return cmd_login(argc - 2, argv + 2);
        if (strcmp(cmd, "logout") == 0) return cmd_logout(argc - 2, argv + 2);
        if (strcmp(cmd, "status") == 0) return cmd_status();
        if (strcmp(cmd, "sessions") == 0) return cmd_sessions(argc - 2, argv + 2);
        if (strcmp(cmd, "worktree") == 0) return cmd_worktree(argc - 2, argv + 2);
        if (strcmp(cmd, "export") == 0) {
            char **nargv = xmalloc((size_t)(argc + 2) * sizeof(char *));
            nargv[0] = (char *)"export";
            for (int i = 2; i < argc; i++) nargv[i - 1] = argv[i];
            int rc = cmd_sessions(argc - 1, nargv);
            free(nargv);
            return rc;
        }
        if (strcmp(cmd, "doctor") == 0) return cmd_doctor();
        if (strcmp(cmd, "trace") == 0) return cmd_trace(argc - 2, argv + 2);
        if (strcmp(cmd, "skills") == 0) return cmd_skills();
        if (strcmp(cmd, "stats") == 0) return cmd_stats(argc - 2, argv + 2);
        if (strcmp(cmd, "gc") == 0) return cmd_gc(argc - 2, argv + 2);
        if (strcmp(cmd, "models") == 0) return cmd_models(argc - 2, argv + 2);
        if (strcmp(cmd, "check") == 0) return cmd_check(argc - 2, argv + 2);
        if (strcmp(cmd, "web") == 0 || strcmp(cmd, "mcp") == 0 || strcmp(cmd, "acp") == 0 ||
            strcmp(cmd, "update") == 0) {
            return cmd_unavailable(cmd);
        }
    }

    int start = 1;
    if (argc >= 2 && strcmp(argv[1], "run") == 0) start = 2;

    int has_print = 0, cont = 0, fork_flag = 0, has_resume = 0, json_mode = 0, worktree_flag = 0;
    const char *print_task = NULL;
    const char *resume_id = NULL;
    const char *profile_arg = NULL;
    const char *worktree_branch = NULL;
    Json *ov = overrides_new();
    char **pos = xcalloc((size_t)(argc + 1), sizeof(char *));
    int npos = 0;
    for (int i = start; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) { print_help(stdout); return 0; }
        if (strcmp(arg, "--version") == 0) { printf("%s %s\n", SL_NAME, SL_VERSION); return 0; }
        if (strcmp(arg, "-p") == 0 || strcmp(arg, "--print") == 0) {
            if (i + 1 >= argc) { fprintf(stderr, "%s needs a task\n", arg); return 2; }
            has_print = 1;
            print_task = argv[++i];
        } else if (strcmp(arg, "-c") == 0 || strcmp(arg, "--continue") == 0) {
            cont = 1;
        } else if (strcmp(arg, "--resume") == 0) {
            has_resume = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') resume_id = argv[++i];
        } else if (starts_with(arg, "--resume=")) {
            has_resume = 1;
            resume_id = arg + 9;
        } else if (strcmp(arg, "--session") == 0) {
            if (i + 1 >= argc) { fprintf(stderr, "--session needs an ID\n"); return 2; }
            has_resume = 1;
            resume_id = argv[++i];
        } else if (strcmp(arg, "--fork") == 0) {
            fork_flag = 1;
        } else if (strcmp(arg, "--json") == 0) {
            json_mode = 1;
        } else if (strcmp(arg, "--profile") == 0) {
            if (i + 1 >= argc) { fprintf(stderr, "--profile needs a name\n"); return 2; }
            profile_arg = argv[++i];
        } else if (starts_with(arg, "--profile=")) {
            profile_arg = arg + 10;
        } else if (strcmp(arg, "--worktree") == 0) {
            worktree_flag = 1;
        } else if (starts_with(arg, "--worktree=")) {
            worktree_flag = 1;
            worktree_branch = arg + 11;
            if (!*worktree_branch) {
                fprintf(stderr, "--worktree= needs a branch name (use --worktree for an automatic one)\n");
                return 2;
            }
        } else if (strcmp(arg, "--model") == 0 || strcmp(arg, "--effort") == 0 || strcmp(arg, "--provider") == 0 ||
                   strcmp(arg, "--api-base") == 0 || strcmp(arg, "--api-key-env") == 0) {
            if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", arg); return 2; }
            const char *val = argv[++i];
            if (strcmp(arg, "--model") == 0) override_set(ov, "model", val);
            else if (strcmp(arg, "--effort") == 0) override_set(ov, "effort", val);
            else if (strcmp(arg, "--provider") == 0) override_set(ov, "provider", val);
            else if (strcmp(arg, "--api-base") == 0) override_set(ov, "api_base", val);
            else override_set(ov, "api_key_env", val);
        } else if (starts_with(arg, "--model=")) override_set(ov, "model", arg + 8);
        else if (starts_with(arg, "--effort=")) override_set(ov, "effort", arg + 9);
        else if (starts_with(arg, "--provider=")) override_set(ov, "provider", arg + 11);
        else if (starts_with(arg, "--api-base=")) override_set(ov, "api_base", arg + 11);
        else if (starts_with(arg, "--api-key-env=")) override_set(ov, "api_key_env", arg + 14);
        else if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "Unknown option %s (see `shellloom --help`).\n", arg);
            return 2;
        } else {
            pos[npos++] = argv[i];
        }
    }
    const char *prov_override = j_get_str(ov, "provider");
    if (prov_override && !provider_valid_name(prov_override)) {
        fprintf(stderr, "Unknown provider %s; choose openai-responses, anthropic or openai-chat.\n", prov_override);
        return 2;
    }
    if (worktree_flag && (has_resume || cont || fork_flag)) {
        fprintf(stderr, "--worktree creates a new session and cannot be combined with --resume, --continue or --fork.\n");
        return 2;
    }
    const char *wt_req = worktree_flag ? (worktree_branch ? worktree_branch : "") : NULL;
    const char *env_session = getenv("SHELLLOOM_SESSION");
    int container_mode = !has_print && !cont && !has_resume && !worktree_flag && npos == 0 &&
                         env_session && *env_session;
    if (json_mode && !has_print && !container_mode) {
        fprintf(stderr, "--json is only supported in headless mode (with -p, or with SHELLLOOM_SESSION).\n");
        return 2;
    }

    char cwdbuf[PATH_MAX];
    if (!getcwd(cwdbuf, sizeof(cwdbuf))) {
        fprintf(stderr, "shellloom: cannot determine the current directory\n");
        return 1;
    }
    char resolved[PATH_MAX];
    char *cwd = xstrdup(realpath(cwdbuf, resolved) ? resolved : cwdbuf);

    /* 容器式运行：SHELLLOOM_SESSION 指定目录且没有给出任务 */
    if (container_mode) {
        char *cfg_path = path_join(env_session, "config.json");
        char *task_path = path_join(env_session, "task.md");
        char *problem = NULL;
        if (!is_dir(env_session)) {
            problem = xasprintf("SHELLLOOM_SESSION is not a session directory: %s", env_session);
        } else if (!file_exists(cfg_path)) {
            problem = xasprintf("SHELLLOOM_SESSION is missing config.json: %s", cfg_path);
        } else if (!file_exists(task_path)) {
            problem = xasprintf("SHELLLOOM_SESSION is missing task.md: %s", task_path);
        }
        free(cfg_path);
        free(task_path);
        if (problem) {
            int rc = headless_fail_code(json_mode, problem, 1, "invalid_session");
            free(problem);
            free(cwd);
            return rc;
        }
        Agent *a = agent_new(env_session, 0);
        EventStream *events = json_mode ? events_attach(a) : NULL;
        char *status = NULL, *summary = NULL;
        int rc = agent_run_headless(a, &status, &summary);
        if (json_mode) {
            events_result(a, status, summary, rc);
            events_free(events);
        } else if (summary && *summary) {
            fprintf(rc == 0 ? stdout : stderr, "%s\n", summary);
        }
        free(status); free(summary);
        agent_free(a);
        free(cwd);
        return rc;
    }

    /* 无界面任务文本 */
    char *headless_task = NULL;
    if (has_print) {
        if (strcmp(print_task, "-") == 0) headless_task = read_all_stdin();
        else headless_task = xstrdup(print_task);
    } else if (npos > 0 && has_resume == 0 && !cont) {
        /* 位置参数在交互模式下作为首条消息；在无 -p 时也视作交互首条消息 */
    }

    /* 选择已有会话 */
    char *selected = NULL;
    if (has_resume) {
        if (resume_id) {
            int matches = 0;
            selected = session_resolve(resume_id, &matches);
            if (!selected) {
                char *msg = xasprintf("No single session matches '%s' (see `shellloom sessions --all`).", resume_id);
                if (has_print && json_mode) headless_fail_code(1, msg, 1, matches > 1 ? "session_not_unique" : "session_not_found");
                else fprintf(stderr, "%s\n", msg);
                free(msg);
                free(cwd); return 1;
            }
        } else {
            selected = session_for_cwd(cwd, has_print ? 0 : 1);
            if (!selected) {
                const char *msg = "No earlier session in this directory to resume.";
                if (has_print && json_mode) headless_fail_code(1, msg, 1, "session_not_found");
                else fprintf(stderr, "%s\n", msg);
                free(cwd); return 1;
            }
        }
    } else if (cont) {
        selected = session_for_cwd(cwd, has_print ? 0 : 1);
        if (!selected && !(has_print && json_mode)) {
            fprintf(stderr, "No earlier session in this directory; starting a new one.\n");
        }
    }
    if (selected && fork_flag) {
        char *copy = session_fork(selected);
        if (!copy) {
            char *msg = xasprintf("Could not fork %s", selected);
            if (has_print && json_mode) headless_fail_code(1, msg, 1, "session_fork");
            else fprintf(stderr, "%s\n", msg);
            free(msg);
            free(selected); free(cwd); return 1;
        }
        if (!(has_print && json_mode))
            fprintf(stderr, "Forked %s into %s.\n", path_basename(selected), path_basename(copy));
        free(selected);
        selected = copy;
    }

    if (has_print) {
        if (selected) {
            Agent *a = agent_new(selected, 0);
            EventStream *events = json_mode ? events_attach(a) : NULL;
            agent_start(a);
            if (apply_profile_agent(a, profile_arg) != 0) {
                if (events) events_free(events);
                agent_free(a);
                free(selected); free(headless_task); free(cwd); j_free(ov); free(pos);
                return 2;
            }
            apply_overrides_agent(a, ov);
            int trusted = settings_trust(cwd) == 1;
            Json *pi = j_get(a->cfg.raw, "project_instructions");
            if (pi && pi->type == J_BOOL) trusted = pi->u.b;
            const char *workdir = a->cfg.workdir && *a->cfg.workdir ? a->cfg.workdir : cwd;
            char *expanded = session_expand_command(workdir, headless_task, trusted);
            if (expanded) {
                free(headless_task);
                headless_task = expanded;
            }
            char *status = NULL, *summary = NULL;
            int rc = agent_run_headless_message(a, headless_task, &status, &summary);
            if (json_mode) {
                events_result(a, status, summary, rc);
                events_free(events);
            } else if (summary && *summary) {
                fprintf(rc == 0 ? stdout : stderr, "%s\n", summary);
            }
            free(status); free(summary);
            agent_free(a);
            free(selected); free(headless_task); free(cwd); j_free(ov); free(pos);
            return rc;
        }
        Json *settings = settings_read();
        if (apply_profile_settings(settings, profile_arg) != 0) {
            j_free(settings); free(headless_task); free(cwd); j_free(ov); free(pos);
            return 2;
        }
        Json *cfgjson = config_new_session_json(cwd, 0, settings, ov);
        if (!j_get_str(cfgjson, "model")) {
            const char *msg = "A chat-completions session needs a model: pass --model NAME (for example "
                              "`shellloom --provider openai-chat --api-base URL --api-key-env VAR --model MODEL -p TASK`).";
            headless_fail_code(json_mode, msg, 1, "missing_model");
            j_free(cfgjson); j_free(settings); free(headless_task); free(cwd); j_free(ov); free(pos);
            return 1;
        }
        int rc = run_headless_new(cwd, cfgjson, headless_task, json_mode, wt_req);
        j_free(cfgjson); j_free(settings);
        free(headless_task); free(cwd); j_free(ov); free(pos);
        return rc;
    }

    /* 交互模式 */
    Json *settings = settings_read();
    char *initial = npos > 0 ? join_positionals(pos, npos) : NULL;
    if (selected) {
        if (initial) {
            int rc = run_interactive(cwd, selected, NULL, ov, profile_arg, initial, 0, NULL);
            free(initial); free(selected); free(cwd); j_free(ov); j_free(settings); free(pos);
            return rc;
        }
        int rc = run_interactive(cwd, selected, NULL, ov, profile_arg, NULL, 0, NULL);
        free(selected); free(cwd); j_free(ov); j_free(settings); free(pos);
        return rc;
    }
    if (apply_profile_settings(settings, profile_arg) != 0) {
        free(initial); free(cwd); j_free(ov); j_free(settings); free(pos);
        return 2;
    }
    Json *cfgjson = config_new_session_json(cwd, 1, settings, ov);
    if (!j_get_str(cfgjson, "model")) {
        fprintf(stderr, "A chat-completions session needs a model: pass --model NAME (for example "
                        "`shellloom --provider openai-chat --api-base URL --api-key-env VAR --model MODEL`).\n");
        j_free(cfgjson); j_free(settings); free(initial); free(cwd); j_free(ov); free(pos);
        return 1;
    }
    int rc = run_interactive(cwd, NULL, cfgjson, ov, profile_arg, initial, 1, wt_req);
    j_free(cfgjson); j_free(settings);
    free(initial); free(cwd); j_free(ov); free(pos);
    return rc;
}
