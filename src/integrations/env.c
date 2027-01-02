/* shellloom — 远程执行环境协议（帧：magic "SLEV" + version/type + id + json/payload 长度）。 */
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "env.h"
#include "util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ENV_MAGIC "SLEV"
#define ENV_VERSION 1
#define ENV_HELLO 1
#define ENV_REQUEST 2
#define ENV_RESPONSE 3
#define ENV_EVENT 4
#define ENV_MAX_FRAME (16u * 1024u * 1024u)

struct EnvClient {
    pid_t pid;
    int in_fd;
    int out_fd;
    uint32_t next_id;
};

static void put_u32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v;
}

static uint32_t get_u32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int write_all_fd(int fd, const void *data, size_t len, int timeout_ms) {
    const unsigned char *p = data;
    size_t off = 0;
    while (off < len) {
        struct pollfd pfd = {.fd = fd, .events = POLLOUT};
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) return -1;
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int read_all_fd(int fd, void *data, size_t len, int timeout_ms) {
    unsigned char *p = data;
    size_t off = 0;
    while (off < len) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) return -1;
        ssize_t n = read(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int frame_write(int fd, uint8_t type, uint32_t id, const char *json, size_t jlen,
                       const char *payload, size_t plen, int timeout_ms) {
    if (jlen > ENV_MAX_FRAME || plen > ENV_MAX_FRAME) return -1;
    unsigned char hdr[20];
    memcpy(hdr, ENV_MAGIC, 4);
    hdr[4] = ENV_VERSION;
    hdr[5] = type;
    hdr[6] = 0;
    hdr[7] = 0;
    put_u32(hdr + 8, id);
    put_u32(hdr + 12, (uint32_t)jlen);
    put_u32(hdr + 16, (uint32_t)plen);
    if (write_all_fd(fd, hdr, sizeof(hdr), timeout_ms) != 0) return -1;
    if (jlen && write_all_fd(fd, json, jlen, timeout_ms) != 0) return -1;
    if (plen && write_all_fd(fd, payload, plen, timeout_ms) != 0) return -1;
    return 0;
}

static int frame_read(int fd, uint8_t *type, uint32_t *id, char **json_out, size_t *jlen_out,
                      char **payload_out, size_t *plen_out, int timeout_ms) {
    unsigned char hdr[20];
    if (read_all_fd(fd, hdr, sizeof(hdr), timeout_ms) != 0) return -1;
    if (memcmp(hdr, ENV_MAGIC, 4) != 0 || hdr[4] != ENV_VERSION) return -1;
    uint32_t jl = get_u32(hdr + 12), pl = get_u32(hdr + 16);
    if (jl > ENV_MAX_FRAME || pl > ENV_MAX_FRAME) return -1;
    *type = hdr[5];
    *id = get_u32(hdr + 8);
    char *j = jl ? xmalloc(jl + 1) : NULL;
    char *p = pl ? xmalloc(pl + 1) : NULL;
    if (jl) {
        if (read_all_fd(fd, j, jl, timeout_ms) != 0) { free(j); free(p); return -1; }
        j[jl] = '\0';
    }
    if (pl) {
        if (read_all_fd(fd, p, pl, timeout_ms) != 0) { free(j); free(p); return -1; }
        p[pl] = '\0';
    }
    *json_out = j;
    *jlen_out = jl;
    *payload_out = p;
    *plen_out = pl;
    return 0;
}

EnvClient *env_client_spawn(const char *command, const char *cwd, double timeout_s, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!command || !*command) {
        if (err_out) *err_out = xstrdup("remote_env command is empty");
        return NULL;
    }
    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
        if (err_out) *err_out = xstrdup("could not create pipes for remote environment");
        return NULL;
    }
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]); close(in_pipe[1]); close(out_pipe[0]); close(out_pipe[1]);
        if (err_out) *err_out = xstrdup("could not fork remote environment");
        return NULL;
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { if (dn != STDIN_FILENO) { /* keep stdin pipe */ } close(dn); }
        close(in_pipe[0]); close(in_pipe[1]); close(out_pipe[0]); close(out_pipe[1]);
        if (cwd && *cwd && chdir(cwd) != 0) { /* remote daemon may use its own cwd */ }
        execlp("sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    EnvClient *c = xcalloc(1, sizeof(*c));
    c->pid = pid;
    c->in_fd = in_pipe[1];
    c->out_fd = out_pipe[0];
    c->next_id = 1;
    int wait_ms = timeout_s > 0 ? (int)(timeout_s * 1000.0) : 15000;
    Json *hello = j_obj();
    j_obj_set_num(hello, "protocol", ENV_VERSION);
    char *hjson = j_stringify_compact(hello);
    j_free(hello);
    int rc = frame_write(c->in_fd, ENV_HELLO, 0, hjson, strlen(hjson), NULL, 0, wait_ms);
    free(hjson);
    uint8_t type = 0;
    uint32_t rid = 0;
    char *rjson = NULL, *rpay = NULL;
    size_t rjl = 0, rpl = 0;
    if (rc == 0) rc = frame_read(c->out_fd, &type, &rid, &rjson, &rjl, &rpay, &rpl, wait_ms);
    if (rc != 0 || type != ENV_HELLO) {
        if (err_out) *err_out = xstrdup("remote environment did not complete HELLO handshake");
        free(rjson); free(rpay);
        env_client_close(c);
        return NULL;
    }
    free(rjson); free(rpay);
    return c;
}

void env_client_close(EnvClient *c) {
    if (!c) return;
    if (c->in_fd >= 0) close(c->in_fd);
    if (c->out_fd >= 0) close(c->out_fd);
    if (c->pid > 0) {
        int status = 0, done = 0;
        for (int i = 0; i < 30; i++) {
            pid_t r = waitpid(c->pid, &status, WNOHANG);
            if (r == c->pid) { done = 1; break; }
            usleep(10000);
        }
        if (!done) {
            kill(-c->pid, SIGTERM);
            kill(c->pid, SIGTERM);
            usleep(50000);
            kill(-c->pid, SIGKILL);
            kill(c->pid, SIGKILL);
            waitpid(c->pid, &status, 0);
        }
    }
    free(c);
}

int env_client_request(EnvClient *c, const Json *params, const char *payload, size_t payload_len,
                       Json **result_out, char **result_payload, size_t *result_payload_len,
                       EnvChunkFn on_chunk, void *ud, char **err_out) {
    if (err_out) *err_out = NULL;
    if (result_out) *result_out = NULL;
    if (result_payload) *result_payload = NULL;
    if (result_payload_len) *result_payload_len = 0;
    if (!c) {
        if (err_out) *err_out = xstrdup("remote environment is not connected");
        return -1;
    }
    uint32_t id = c->next_id++;
    char *jtext = j_stringify_compact(params ? params : j_obj());
    int rc = frame_write(c->in_fd, ENV_REQUEST, id, jtext, strlen(jtext), payload, payload_len, 15000);
    free(jtext);
    if (rc != 0) {
        if (err_out) *err_out = xstrdup("could not write to remote environment");
        return -1;
    }
    for (;;) {
        uint8_t type = 0;
        uint32_t rid = 0;
        char *rjson = NULL, *rpay = NULL;
        size_t rjl = 0, rpl = 0;
        if (frame_read(c->out_fd, &type, &rid, &rjson, &rjl, &rpay, &rpl, -1) != 0) {
            free(rjson); free(rpay);
            if (err_out) *err_out = xstrdup("remote environment connection closed");
            return -1;
        }
        if (rid != id) { free(rjson); free(rpay); continue; }
        if (type == ENV_EVENT) {
            if (on_chunk && rpl > 0) on_chunk(rpay ? rpay : "", rpl, ud);
            free(rjson); free(rpay);
            continue;
        }
        if (type != ENV_RESPONSE) {
            free(rjson); free(rpay);
            if (err_out) *err_out = xstrdup("remote environment protocol error");
            return -1;
        }
        Json *res = rjson ? j_parse(rjson, rjl, NULL) : NULL;
        free(rjson);
        if (!res || res->type != J_OBJ) {
            j_free(res);
            free(rpay);
            if (err_out) *err_out = xstrdup("remote environment returned invalid JSON");
            return -1;
        }
        if (j_get_str(res, "error")) {
            if (err_out) *err_out = xstrdup(j_get_str(res, "error"));
            if (result_out) *result_out = res; else j_free(res);
            free(rpay);
            return -1;
        }
        if (result_out) *result_out = res; else j_free(res);
        if (result_payload) *result_payload = rpay; else free(rpay);
        if (result_payload_len) *result_payload_len = rpl;
        return 0;
    }
}

typedef struct {
    EnvChunkFn user;
    void *ud;
    StrBuf *out;
} ExecCollectCtx;

static void exec_collect_cb(const char *data, size_t len, void *ud) {
    ExecCollectCtx *ctx = ud;
    if (ctx->out) sb_addn(ctx->out, data, len);
    if (ctx->user) ctx->user(data, len, ctx->ud);
}

int env_client_exec(EnvClient *c, const char *command, const char *cwd, long timeout_s,
                    EnvChunkFn on_chunk, void *ud, EnvExecResult *res, char **err_out) {
    if (res) memset(res, 0, sizeof(*res));
    if (err_out) *err_out = NULL;
    Json *params = j_obj();
    j_obj_set_str(params, "op", "exec");
    j_obj_set_str(params, "command", command ? command : "");
    if (cwd && *cwd) j_obj_set_str(params, "cwd", cwd);
    j_obj_set_num(params, "timeout_s", (double)(timeout_s > 0 ? timeout_s : 120));
    Json *r = NULL;
    StrBuf out;
    sb_init(&out);
    ExecCollectCtx ctx = {.user = on_chunk, .ud = ud, .out = &out};
    int rc = env_client_request(c, params, NULL, 0, &r, NULL, NULL, exec_collect_cb, &ctx, err_out);
    j_free(params);
    if (rc != 0) {
        sb_free(&out);
        return -1;
    }
    if (res) {
        res->exit_code = (int)j_get_num(r, "exit_code", -1);
        res->timed_out = j_get_bool(r, "timed_out", 0);
        res->out = sb_detach(&out);
    } else {
        sb_free(&out);
    }
    j_free(r);
    return 0;
}

/* ------------------------------------------------------------------ daemon */

static char *daemon_cwd(void) {
    char buf[PATH_MAX];
    if (getcwd(buf, sizeof(buf))) return xstrdup(buf);
    return xstrdup("/");
}

static int daemon_handle_request(const Json *req, const char *payload, size_t payload_len,
                                 int out_fd, uint32_t id) {
    const char *op = j_get_str(req, "op");
    if (!op) op = "";
    if (strcmp(op, "exec") == 0) {
        const char *command = j_get_str(req, "command");
        if (!command) command = "";
        const char *cwd = j_get_str(req, "cwd");
        long timeout = (long)j_get_num(req, "timeout_s", 120);
        if (timeout < 1) timeout = 120;
        int pfd[2];
        if (pipe(pfd) != 0) {
            Json *r = j_obj(); j_obj_set_str(r, "error", "could not create output pipe");
            char *s = j_stringify_compact(r); j_free(r);
            frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
            free(s);
            return -1;
        }
        fflush(NULL);
        pid_t pid = fork();
        if (pid < 0) {
            close(pfd[0]); close(pfd[1]);
            Json *r = j_obj(); j_obj_set_str(r, "error", "could not fork command");
            char *s = j_stringify_compact(r); j_free(r);
            frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
            free(s);
            return -1;
        }
        if (pid == 0) {
            setpgid(0, 0);
            dup2(pfd[1], STDOUT_FILENO);
            dup2(pfd[1], STDERR_FILENO);
            close(pfd[0]); close(pfd[1]);
            if (payload_len > 0 && payload) {
                int sp[2];
                if (pipe(sp) == 0) {
                    if (fork() == 0) {
                        close(sp[0]);
                        size_t off = 0;
                        while (off < payload_len) {
                            ssize_t w = write(sp[1], payload + off, payload_len - off);
                            if (w <= 0) break;
                            off += (size_t)w;
                        }
                        close(sp[1]);
                        _exit(0);
                    }
                    close(sp[1]);
                    dup2(sp[0], STDIN_FILENO);
                    close(sp[0]);
                } else {
                    int dn = open("/dev/null", O_RDONLY);
                    if (dn >= 0) { dup2(dn, STDIN_FILENO); if (dn > 2) close(dn); }
                }
            } else {
                int dn = open("/dev/null", O_RDONLY);
                if (dn >= 0) { dup2(dn, STDIN_FILENO); if (dn > 2) close(dn); }
            }
            if (cwd && *cwd && chdir(cwd) != 0) {
                dprintf(STDERR_FILENO, "chdir %s failed: %s\n", cwd, strerror(errno));
                _exit(127);
            }
            execlp("bash", "bash", "-lc", command, (char *)NULL);
            dprintf(STDERR_FILENO, "bash: %s\n", strerror(errno));
            _exit(127);
        }
        close(pfd[1]);
        setpgid(pid, pid);
        double t0 = mono_now();
        double deadline = t0 + (double)timeout;
        int status = 0, rc = -1, killed = 0;
        while (1) {
            struct pollfd p = {.fd = pfd[0], .events = POLLIN};
            int pr = poll(&p, 1, 10);
            if (pr > 0 && (p.revents & (POLLIN | POLLHUP))) {
                char buf[4096];
                ssize_t n = read(pfd[0], buf, sizeof(buf));
                if (n > 0) {
                    Json *ev = j_obj();
                    j_obj_set_str(ev, "event", "stdout");
                    char *s = j_stringify_compact(ev);
                    j_free(ev);
                    frame_write(out_fd, ENV_EVENT, id, s, strlen(s), buf, (size_t)n, 10000);
                    free(s);
                } else if (n == 0) {
                    /* EOF; wait for child */
                }
            }
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                rc = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
                break;
            }
            if (mono_now() >= deadline) {
                killed = 1;
                kill(-pid, SIGTERM);
                usleep(50000);
                kill(-pid, SIGKILL);
                kill(pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                rc = -1;
                break;
            }
        }
        /* drain remaining output */
        for (;;) {
            struct pollfd p = {.fd = pfd[0], .events = POLLIN};
            if (poll(&p, 1, 5) <= 0) break;
            char buf[4096];
            ssize_t n = read(pfd[0], buf, sizeof(buf));
            if (n > 0) {
                Json *ev = j_obj();
                j_obj_set_str(ev, "event", "stdout");
                char *s = j_stringify_compact(ev);
                j_free(ev);
                frame_write(out_fd, ENV_EVENT, id, s, strlen(s), buf, (size_t)n, 10000);
                free(s);
            } else break;
        }
        close(pfd[0]);
        Json *resp = j_obj();
        j_obj_set_num(resp, "exit_code", (double)rc);
        j_obj_set_bool(resp, "timed_out", killed);
        j_obj_set_num(resp, "duration_ms", (mono_now() - t0) * 1000.0);
        char *s = j_stringify_compact(resp);
        j_free(resp);
        frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
        free(s);
        return 0;
    }
    if (strcmp(op, "stat") == 0) {
        const char *path = j_get_str(req, "path");
        struct stat st;
        int ok = path && stat(path, &st) == 0;
        Json *r = j_obj();
        j_obj_set_bool(r, "exists", ok);
        if (ok) {
            j_obj_set_bool(r, "is_file", S_ISREG(st.st_mode));
            j_obj_set_bool(r, "is_dir", S_ISDIR(st.st_mode));
            j_obj_set_num(r, "size", (double)st.st_size);
        }
        char *s = j_stringify_compact(r); j_free(r);
        frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
        free(s);
        return 0;
    }
    if (strcmp(op, "read_file") == 0) {
        const char *path = j_get_str(req, "path");
        size_t len = 0;
        char *data = path ? read_file(path, &len) : NULL;
        Json *r = j_obj();
        if (!data) j_obj_set_str(r, "error", "could not read file");
        char *s = j_stringify_compact(r); j_free(r);
        frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), data ? data : "", data ? len : 0, 10000);
        free(s); free(data);
        return 0;
    }
    if (strcmp(op, "write_file") == 0) {
        const char *path = j_get_str(req, "path");
        int append = j_get_bool(req, "append", 0);
        int rc = -1;
        if (path) {
            FILE *f = fopen(path, append ? "ab" : "wb");
            if (f) {
                size_t n = payload_len;
                rc = (n == 0 || fwrite(payload, 1, n, f) == n) ? 0 : -1;
                fclose(f);
            }
        }
        Json *r = j_obj();
        if (rc != 0) j_obj_set_str(r, "error", "could not write file");
        char *s = j_stringify_compact(r); j_free(r);
        frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
        free(s);
        return 0;
    }
    if (strcmp(op, "mkdir") == 0) {
        const char *path = j_get_str(req, "path");
        int rc = path ? mkdir_p(path, 0755) : -1;
        Json *r = j_obj();
        if (rc != 0) j_obj_set_str(r, "error", "mkdir failed");
        char *s = j_stringify_compact(r); j_free(r);
        frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
        free(s);
        return 0;
    }
    if (strcmp(op, "remove") == 0) {
        const char *path = j_get_str(req, "path");
        int rc = path ? rm_rf(path) : -1;
        Json *r = j_obj();
        if (rc != 0) j_obj_set_str(r, "error", "remove failed");
        char *s = j_stringify_compact(r); j_free(r);
        frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
        free(s);
        return 0;
    }
    if (strcmp(op, "rename") == 0) {
        const char *from = j_get_str(req, "from");
        const char *to = j_get_str(req, "to");
        int rc = (from && to) ? rename(from, to) : -1;
        Json *r = j_obj();
        if (rc != 0) j_obj_set_str(r, "error", "rename failed");
        char *s = j_stringify_compact(r); j_free(r);
        frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
        free(s);
        return 0;
    }
    Json *r = j_obj();
    j_obj_set_str(r, "error", "unknown remote environment operation");
    char *s = j_stringify_compact(r); j_free(r);
    frame_write(out_fd, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
    free(s);
    return -1;
}

int env_daemon_main(int argc, char **argv) {
    if (argc > 0 && strcmp(argv[0], "serve") == 0) { argc--; argv++; }
    if (argc > 0) {
        fprintf(stderr, "Usage: shellloom env serve\n");
        return 2;
    }
    for (;;) {
        uint8_t type = 0;
        uint32_t id = 0;
        char *j = NULL, *p = NULL;
        size_t jl = 0, pl = 0;
        if (frame_read(STDIN_FILENO, &type, &id, &j, &jl, &p, &pl, -1) != 0) break;
        if (type == ENV_HELLO) {
            Json *r = j_obj();
            j_obj_set_num(r, "protocol", ENV_VERSION);
            j_obj_set_str(r, "cwd", "");
            char *cwd = daemon_cwd();
            j_obj_set_str(r, "cwd", cwd);
            free(cwd);
            j_obj_set_str(r, "shell", "bash");
            char *s = j_stringify_compact(r); j_free(r);
            frame_write(STDOUT_FILENO, ENV_HELLO, id, s, strlen(s), NULL, 0, 10000);
            free(s);
        } else if (type == ENV_REQUEST) {
            Json *req = j ? j_parse(j, jl, NULL) : NULL;
            if (!req || req->type != J_OBJ) {
                Json *r = j_obj(); j_obj_set_str(r, "error", "invalid request JSON");
                char *s = j_stringify_compact(r); j_free(r);
                frame_write(STDOUT_FILENO, ENV_RESPONSE, id, s, strlen(s), NULL, 0, 10000);
                free(s);
            } else {
                daemon_handle_request(req, p, pl, STDOUT_FILENO, id);
            }
            j_free(req);
        }
        free(j); free(p);
    }
    return 0;
}
