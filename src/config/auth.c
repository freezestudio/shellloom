#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "auth.h"
#include "config.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

char *auth_store_path(void) {
    char *home = sl_home();
    char *p = path_join(home, "auth.json");
    free(home);
    return p;
}

static Json *auth_load(void) {
    char *path = auth_store_path();
    Json *j = config_read_json(path);
    free(path);
    if (!j || j->type != J_OBJ) {
        j_free(j);
        j = j_obj();
    }
    if (!j_get(j, "accounts") || j_get(j, "accounts")->type != J_OBJ) j_obj_set(j, "accounts", j_obj());
    if (!j_get(j, "api_keys") || j_get(j, "api_keys")->type != J_OBJ) j_obj_set(j, "api_keys", j_obj());
    return j;
}

static int auth_save(Json *j) {
    char *path = auth_store_path();
    char *text = j_stringify(j, 1, NULL);
    StrBuf sb;
    sb_init(&sb);
    sb_add(&sb, text);
    sb_addch(&sb, '\n');
    free(text);
    int rc = write_file_atomic(path, sb.data, sb.len, 0600);
    (void)chmod(path, 0600);
    sb_free(&sb);
    free(path);
    return rc;
}

char *auth_api_key(const char *env_name) {
    if (!env_name || !*env_name) return NULL;
    const char *v = getenv(env_name);
    char *raw = NULL;
    if (v && *v) {
        raw = xstrdup(v);
    } else {
        Json *j = auth_load();
        const char *saved = j_get_str(j_get(j, "api_keys"), env_name);
        if (saved && *saved) raw = xstrdup(saved);
        j_free(j);
    }
    if (!raw) return NULL;
    char *trimmed = trim_dup(raw);
    free(raw);
    if (!*trimmed) {
        free(trimmed);
        return NULL;
    }
    for (const unsigned char *p = (const unsigned char *)trimmed; *p; p++) {
        if (*p < 0x20 || *p > 0x7e) {
            free(trimmed);
            return NULL;
        }
    }
    return trimmed;
}

int auth_set_api_key(const char *env_name, const char *key) {
    Json *j = auth_load();
    Json *keys = j_get(j, "api_keys");
    j_obj_set_str(keys, env_name, key);
    int rc = auth_save(j);
    j_free(j);
    return rc;
}

int auth_remove_api_key(const char *env_name, int *removed) {
    Json *j = auth_load();
    Json *keys = j_get(j, "api_keys");
    int had = j_get(keys, env_name) != NULL;
    if (had) j_obj_del(keys, env_name);
    int rc = 0;
    if (had) rc = auth_save(j);
    if (removed) *removed = had;
    j_free(j);
    return rc;
}

Json *auth_saved_key_names(void) {
    Json *j = auth_load();
    Json *keys = j_get(j, "api_keys");
    Json *out = j_arr();
    for (size_t i = 0; i < j_len(keys); i++) {
        const char *name = keys->u.obj.mem[i].key;
        Json *v = keys->u.obj.mem[i].val;
        if (v && v->type == J_STR && v->u.str[0]) j_arr_push(out, j_str(name));
    }
    j_free(j);
    return out;
}

char *read_secret_line(const char *prompt) {
    FILE *tty = fopen("/dev/tty", "r+");
    FILE *in = tty ? tty : stdin;
    FILE *outf = tty ? tty : stderr;
    fputs(prompt, outf);
    fflush(outf);
    struct termios oldt, newt;
    int changed = 0;
    if (tcgetattr(fileno(in), &oldt) == 0) {
        newt = oldt;
        newt.c_lflag &= (tcflag_t)~ECHO;
        if (tcsetattr(fileno(in), TCSANOW, &newt) == 0) changed = 1;
    }
    StrBuf sb;
    sb_init(&sb);
    int c;
    while ((c = fgetc(in)) != EOF) {
        if (c == '\n' || c == '\r') break;
        if ((c == 127 || c == 8) && sb.len > 0) {
            sb.len--;
            sb.data[sb.len] = '\0';
            continue;
        }
        sb_addch(&sb, (char)c);
    }
    if (changed) tcsetattr(fileno(in), TCSANOW, &oldt);
    fputs("\n", outf);
    fflush(outf);
    if (tty) fclose(tty);
    if (sb.len == 0) {
        sb_free(&sb);
        return NULL;
    }
    return sb_detach(&sb);
}
