#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "eval.h"
#include "config.h"
#include "json.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    char *out;
    int exit_code;
    double duration_s;
    int timed_out;
} RunResult;

static char *eval_trim_dup(const char *s) {
    return trim_dup(s ? s : "");
}

static int eval_run_child(const char *exe, const char *cwd, char *const argv[], long timeout_s,
                          RunResult *res) {
    memset(res, 0, sizeof(*res));
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    fflush(NULL);
    double t0 = mono_now();
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        setpgid(0, 0);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); if (dn > 2) close(dn); }
        dup2(pfd[1], STDOUT_FILENO);
        int err = open("/dev/null", O_WRONLY);
        if (err >= 0) { dup2(err, STDERR_FILENO); if (err > 2) close(err); }
        close(pfd[0]);
        if (pfd[1] > 2) close(pfd[1]);
        if (cwd && *cwd && chdir(cwd) != 0) _exit(127);
        execvp(exe, argv);
        _exit(127);
    }
    close(pfd[1]);
    setpgid(pid, pid);
    StrBuf sb;
    sb_init(&sb);
    double deadline = timeout_s > 0 ? t0 + (double)timeout_s : 0;
    int status = 0, rc = -1;
    while (1) {
        char buf[4096];
        /* 用非阻塞/短超时读输出 */
        struct pollfd p = {.fd = pfd[0], .events = POLLIN};
        int pr = poll(&p, 1, 20);
        if (pr > 0 && (p.revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(pfd[0], buf, sizeof(buf));
            if (n > 0) sb_addn(&sb, buf, (size_t)n);
            else if (n == 0) { /* child may still be alive; keep waiting via waitpid */ }
        }
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            rc = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
            break;
        }
        if (deadline > 0 && mono_now() >= deadline) {
            res->timed_out = 1;
            kill(-pid, SIGTERM);
            usleep(50000);
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            rc = -1;
            break;
        }
    }
    for (;;) {
        char buf[4096];
        struct pollfd p = {.fd = pfd[0], .events = POLLIN};
        if (poll(&p, 1, 10) <= 0) break;
        ssize_t n = read(pfd[0], buf, sizeof(buf));
        if (n > 0) sb_addn(&sb, buf, (size_t)n);
        else break;
    }
    close(pfd[0]);
    res->out = sb_detach(&sb);
    res->exit_code = rc;
    res->duration_s = mono_now() - t0;
    return 0;
}

static double eval_score_case(const Json *c, const char *out, int exit_code) {
    int has_rule = 0;
    int ok = 1;
    const char *expected = j_get_str(c, "expected");
    if (expected) {
        has_rule = 1;
        char *trimmed = eval_trim_dup(out);
        char *want = eval_trim_dup(expected);
        if (strcmp(trimmed, want) != 0) ok = 0;
        free(trimmed); free(want);
    }
    Json *contains = j_get(c, "expect_contains");
    if (contains) {
        has_rule = 1;
        if (contains->type == J_STR) {
            if (!out || !strstr(out, contains->u.str)) ok = 0;
        } else if (contains->type == J_ARR) {
            for (size_t i = 0; i < j_len(contains); i++) {
                Json *it = j_arr_get(contains, i);
                if (it && it->type == J_STR && (!out || !strstr(out, it->u.str))) ok = 0;
            }
        }
    }
    Json *notc = j_get(c, "expect_not_contains");
    if (notc) {
        has_rule = 1;
        if (notc->type == J_STR && out && strstr(out, notc->u.str)) ok = 0;
        if (notc->type == J_ARR) {
            for (size_t i = 0; i < j_len(notc); i++) {
                Json *it = j_arr_get(notc, i);
                if (it && it->type == J_STR && out && strstr(out, it->u.str)) ok = 0;
            }
        }
    }
    const char *re = j_get_str(c, "expect_regex");
    if (re && *re) {
        has_rule = 1;
        regex_t rx;
        if (regcomp(&rx, re, REG_EXTENDED | REG_NOSUB) != 0) ok = 0;
        else {
            if (!out || regexec(&rx, out, 0, NULL, 0) != 0) ok = 0;
            regfree(&rx);
        }
    }
    if (!has_rule) ok = exit_code == 0;
    return ok ? 1.0 : 0.0;
}

static void eval_append_opt(char **argv, int *n, const char *flag, const char *val) {
    if (!val || !*val) return;
    argv[(*n)++] = (char *)flag;
    argv[(*n)++] = (char *)val;
}

int eval_run(int argc, char **argv, const char *exe_in) {
    const char *suite_path = NULL;
    const char *out_path = NULL;
    const char *cwd_opt = NULL;
    const char *case_filter = NULL;
    int runs_cli = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--suite") == 0 && i + 1 < argc) suite_path = argv[++i];
        else if (starts_with(a, "--suite=")) suite_path = a + 8;
        else if ((strcmp(a, "--out") == 0 || strcmp(a, "-o") == 0) && i + 1 < argc) out_path = argv[++i];
        else if (starts_with(a, "--out=")) out_path = a + 6;
        else if (strcmp(a, "--runs") == 0 && i + 1 < argc) runs_cli = atoi(argv[++i]);
        else if (starts_with(a, "--runs=")) runs_cli = atoi(a + 7);
        else if (strcmp(a, "--cwd") == 0 && i + 1 < argc) cwd_opt = argv[++i];
        else if (starts_with(a, "--cwd=")) cwd_opt = a + 6;
        else if (strcmp(a, "--case") == 0 && i + 1 < argc) case_filter = argv[++i];
        else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: shellloom eval --suite FILE [--runs N] [--out FILE] [--cwd DIR] [--case NAME]\n");
            return 0;
        } else if (a[0] == '-') {
            fprintf(stderr, "eval: unknown option %s\n", a);
            return 2;
        } else if (!suite_path) suite_path = a;
        else { fprintf(stderr, "eval: unexpected argument %s\n", a); return 2; }
    }
    if (!suite_path) {
        fprintf(stderr, "eval needs a suite file: shellloom eval --suite suite.json\n");
        return 2;
    }
    size_t slen = 0;
    char *raw = read_file(suite_path, &slen);
    if (!raw) { fprintf(stderr, "eval: cannot read %s\n", suite_path); return 1; }
    char *perr = NULL;
    Json *suite = j_parse(raw, slen, &perr);
    free(raw);
    if (!suite || suite->type != J_OBJ) {
        fprintf(stderr, "eval: invalid suite JSON%s%s%s\n", perr ? ": " : "", perr ? perr : "", perr ? "" : "");
        free(perr);
        j_free(suite);
        return 1;
    }
    free(perr);
    const char *suite_name = j_get_str(suite, "name");
    if (!suite_name || !*suite_name) suite_name = path_basename((const char *)suite_path);
    int runs = runs_cli > 0 ? runs_cli : (int)j_get_num(suite, "runs", 1);
    if (runs < 1) runs = 1;
    Json *cases = j_get(suite, "cases");
    if (!cases || cases->type != J_ARR || j_len(cases) == 0) {
        fprintf(stderr, "eval: suite needs a non-empty `cases` array\n");
        j_free(suite);
        return 1;
    }
    Json *variants = j_get(suite, "variants");
    int nvariants = (variants && variants->type == J_ARR && j_len(variants) > 0) ? (int)j_len(variants) : 1;
    const char *cwd = cwd_opt;
    if (!cwd) cwd = j_get_str(suite, "cwd");
    char cwd_resolved[PATH_MAX];
    char *cwd_use = NULL;
    if (cwd && *cwd) {
        cwd_use = xstrdup(realpath(cwd, cwd_resolved) ? cwd_resolved : cwd);
    }
    char exe_buf[PATH_MAX];
    const char *exe = exe_in ? exe_in : "shellloom";
    if (strchr(exe, '/')) {
        if (realpath(exe, exe_buf)) exe = exe_buf;
    }
    Json *report_variants = j_arr();
    double all_sum = 0;
    int all_runs = 0, all_passed = 0;
    int cases_count = 0;
    for (int vi = 0; vi < nvariants; vi++) {
        const Json *vsrc = (variants && variants->type == J_ARR && j_len(variants) > 0)
                               ? j_arr_get(variants, vi) : NULL;
        if (!vsrc || vsrc->type != J_OBJ) vsrc = j_obj();
        char *vname = NULL;
        const char *vn = j_get_str(vsrc, "name");
        if (vn && *vn) vname = xstrdup(vn);
        else if (vi == 0) vname = xstrdup("default");
        else vname = xasprintf("variant-%d", vi + 1);
        Json *vreport = j_obj();
        j_obj_set_str(vreport, "name", vname);
        const char *vmodel = j_get_str(vsrc, "model");
        const char *vprovider = j_get_str(vsrc, "provider");
        if (!vmodel) vmodel = j_get_str(suite, "model");
        if (!vprovider) vprovider = j_get_str(suite, "provider");
        j_obj_set_str(vreport, "model", vmodel ? vmodel : "");
        j_obj_set_str(vreport, "provider", vprovider ? vprovider : "");
        Json *vreport_cases = j_arr();
        double v_sum = 0;
        int v_runs = 0, v_passed = 0;
        for (size_t ci = 0; ci < j_len(cases); ci++) {
            Json *craw = j_arr_get(cases, ci);
            char *ctask = NULL, *cname = NULL;
            const Json *cobj = NULL;
            if (craw && craw->type == J_STR) {
                ctask = xstrdup(craw->u.str);
                cname = xasprintf("case-%zu", ci + 1);
            } else if (craw && craw->type == J_OBJ) {
                cobj = craw;
                const char *t = j_get_str(craw, "task");
                const char *n = j_get_str(craw, "name");
                if (!t || !*t) { fprintf(stderr, "eval: case %zu is missing a task\n", ci + 1); free(vname); j_free(suite); return 1; }
                ctask = xstrdup(t);
                cname = xstrdup(n && *n ? n : (char *)"");
                if (!*cname) { free(cname); cname = xasprintf("case-%zu", ci + 1); }
            } else continue;
            if (case_filter && strcmp(case_filter, cname) != 0) {
                free(ctask); free(cname);
                continue;
            }
            cases_count++;
            Json *creport = j_obj();
            j_obj_set_str(creport, "name", cname);
            j_obj_set_str(creport, "task", ctask);
            Json *runs_arr = j_arr();
            double c_sum = 0, c_dur = 0;
            int c_passed = 0;
            for (int ri = 0; ri < runs; ri++) {
                char *child_argv[32];
                int n = 0;
                child_argv[n++] = (char *)exe;
                eval_append_opt(child_argv, &n, "--provider", j_get_str(vsrc, "provider") ? j_get_str(vsrc, "provider") : j_get_str(suite, "provider"));
                eval_append_opt(child_argv, &n, "--api-base", j_get_str(vsrc, "api_base") ? j_get_str(vsrc, "api_base") : j_get_str(suite, "api_base"));
                eval_append_opt(child_argv, &n, "--api-key-env", j_get_str(vsrc, "api_key_env") ? j_get_str(vsrc, "api_key_env") : j_get_str(suite, "api_key_env"));
                eval_append_opt(child_argv, &n, "--model", j_get_str(vsrc, "model") ? j_get_str(vsrc, "model") : j_get_str(suite, "model"));
                eval_append_opt(child_argv, &n, "--effort", j_get_str(vsrc, "effort") ? j_get_str(vsrc, "effort") : j_get_str(suite, "effort"));
                eval_append_opt(child_argv, &n, "--auth", j_get_str(vsrc, "auth") ? j_get_str(vsrc, "auth") : j_get_str(suite, "auth"));
                child_argv[n++] = (char *)"-p";
                child_argv[n++] = ctask;
                child_argv[n] = NULL;
                long timeout = (long)j_get_num(cobj ? cobj : vsrc, "timeout_s",
                                               j_get_num(vsrc, "timeout_s", j_get_num(suite, "timeout_s", 300)));
                RunResult rr;
                eval_run_child(exe, cwd_use, child_argv, timeout, &rr);
                double score = eval_score_case(cobj ? cobj : vsrc, rr.out ? rr.out : "", rr.exit_code);
                if (rr.timed_out) score = 0;
                Json *ro = j_obj();
                j_obj_set_num(ro, "score", score);
                j_obj_set_num(ro, "exit_code", (double)rr.exit_code);
                j_obj_set_num(ro, "duration_ms", rr.duration_s * 1000.0);
                if (rr.timed_out) j_obj_set_bool(ro, "timed_out", 1);
                j_obj_set_str(ro, "output", rr.out ? rr.out : "");
                j_arr_push(runs_arr, ro);
                c_sum += score;
                c_dur += rr.duration_s;
                c_passed += score >= 1.0;
                free(rr.out);
            }
            double c_avg = runs > 0 ? c_sum / runs : 0;
            j_obj_set_num(creport, "average_score", c_avg);
            j_obj_set_num(creport, "passed_runs", (double)c_passed);
            j_obj_set(creport, "runs", runs_arr);
            j_arr_push(vreport_cases, creport);
            v_sum += c_sum;
            v_runs += runs;
            v_passed += c_passed;
            all_sum += c_sum;
            all_runs += runs;
            all_passed += c_passed;
            fprintf(stdout, "%s/%s: %.2f (%d/%d) %.1fs\n", vname, cname, c_avg, c_passed, runs, c_dur);
            fflush(stdout);
            free(ctask); free(cname);
        }
        j_obj_set_num(vreport, "average_score", v_runs > 0 ? v_sum / v_runs : 0);
        j_obj_set_num(vreport, "passed_runs", (double)v_passed);
        j_obj_set(vreport, "cases", vreport_cases);
        j_arr_push(report_variants, vreport);
        free(vname);
        (void)vmodel;
    }
    Json *report = j_obj();
    j_obj_set_str(report, "name", suite_name);
    j_obj_set_num(report, "runs", (double)runs);
    j_obj_set(report, "variants", report_variants);
    Json *summary = j_obj();
    j_obj_set_num(summary, "cases", (double)cases_count);
    j_obj_set_num(summary, "total_runs", (double)all_runs);
    j_obj_set_num(summary, "passed_runs", (double)all_passed);
    j_obj_set_num(summary, "average_score", all_runs > 0 ? all_sum / all_runs : 0);
    j_obj_set(report, "summary", summary);
    char *txt = j_stringify(report, 1, NULL);
    if (out_path && *out_path) {
        if (write_file(out_path, txt ? txt : "{}\n", txt ? strlen(txt) : 3) == 0)
            fprintf(stdout, "Report written to %s\n", out_path);
        else
            fprintf(stderr, "eval: could not write %s\n", out_path);
    }
    fprintf(stdout, "average score: %.3f (%d/%d)\n", all_runs > 0 ? all_sum / all_runs : 0, all_passed, all_runs);
    free(txt);
    j_free(report);
    j_free(suite);
    free(cwd_use);
    return 0;
}
