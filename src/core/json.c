#define _GNU_SOURCE
#include "json.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Json *j_new(JType t) {
    Json *j = xcalloc(1, sizeof(Json));
    j->type = t;
    return j;
}

Json *j_null(void) { return j_new(J_NULL); }

Json *j_bool(int v) {
    Json *j = j_new(J_BOOL);
    j->u.b = v ? 1 : 0;
    return j;
}

Json *j_num(double v) {
    Json *j = j_new(J_NUM);
    j->u.num = v;
    return j;
}

Json *j_strn(const char *s, size_t n) {
    Json *j = j_new(J_STR);
    j->u.str = xstrndup(s ? s : "", n);
    return j;
}

Json *j_str(const char *s) { return j_strn(s ? s : "", s ? strlen(s) : 0); }

Json *j_arr(void) { return j_new(J_ARR); }

Json *j_obj(void) { return j_new(J_OBJ); }

void j_free(Json *j) {
    if (!j) return;
    switch (j->type) {
        case J_STR:
            free(j->u.str);
            break;
        case J_ARR:
            for (size_t i = 0; i < j->u.arr.len; i++) j_free(j->u.arr.items[i]);
            free(j->u.arr.items);
            break;
        case J_OBJ:
            for (size_t i = 0; i < j->u.obj.len; i++) {
                free(j->u.obj.mem[i].key);
                j_free(j->u.obj.mem[i].val);
            }
            free(j->u.obj.mem);
            break;
        default:
            break;
    }
    free(j);
}

Json *j_dup(const Json *j) {
    if (!j) return NULL;
    switch (j->type) {
        case J_NULL: return j_null();
        case J_BOOL: return j_bool(j->u.b);
        case J_NUM: return j_num(j->u.num);
        case J_STR: return j_str(j->u.str);
        case J_ARR: {
            Json *a = j_arr();
            for (size_t i = 0; i < j->u.arr.len; i++) j_arr_push(a, j_dup(j->u.arr.items[i]));
            return a;
        }
        case J_OBJ: {
            Json *o = j_obj();
            for (size_t i = 0; i < j->u.obj.len; i++) {
                j_obj_set(o, j->u.obj.mem[i].key, j_dup(j->u.obj.mem[i].val));
            }
            return o;
        }
    }
    return j_null();
}

int j_equal(const Json *a, const Json *b) {
    if (!a || !b) return a == b;
    if (a->type != b->type) return 0;
    switch (a->type) {
        case J_NULL: return 1;
        case J_BOOL: return a->u.b == b->u.b;
        case J_NUM: return a->u.num == b->u.num;
        case J_STR: return strcmp(a->u.str, b->u.str) == 0;
        case J_ARR:
            if (a->u.arr.len != b->u.arr.len) return 0;
            for (size_t i = 0; i < a->u.arr.len; i++) {
                if (!j_equal(a->u.arr.items[i], b->u.arr.items[i])) return 0;
            }
            return 1;
        case J_OBJ:
            if (a->u.obj.len != b->u.obj.len) return 0;
            for (size_t i = 0; i < a->u.obj.len; i++) {
                Json *bv = j_get(b, a->u.obj.mem[i].key);
                if (!bv || !j_equal(a->u.obj.mem[i].val, bv)) return 0;
            }
            return 1;
    }
    return 0;
}

void j_arr_push(Json *arr, Json *val) {
    if (!arr || arr->type != J_ARR) {
        j_free(val);
        return;
    }
    if (arr->u.arr.len == arr->u.arr.cap) {
        arr->u.arr.cap = arr->u.arr.cap ? arr->u.arr.cap * 2 : 4;
        arr->u.arr.items = xrealloc(arr->u.arr.items, arr->u.arr.cap * sizeof(Json *));
    }
    arr->u.arr.items[arr->u.arr.len++] = val;
}

Json *j_arr_get(const Json *arr, size_t i) {
    if (!arr || arr->type != J_ARR || i >= arr->u.arr.len) return NULL;
    return arr->u.arr.items[i];
}

size_t j_len(const Json *j) {
    if (!j) return 0;
    if (j->type == J_ARR) return j->u.arr.len;
    if (j->type == J_OBJ) return j->u.obj.len;
    return 0;
}

void j_obj_set(Json *obj, const char *key, Json *val) {
    if (!obj || obj->type != J_OBJ) {
        j_free(val);
        return;
    }
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.mem[i].key, key) == 0) {
            j_free(obj->u.obj.mem[i].val);
            obj->u.obj.mem[i].val = val;
            return;
        }
    }
    if (obj->u.obj.len == obj->u.obj.cap) {
        obj->u.obj.cap = obj->u.obj.cap ? obj->u.obj.cap * 2 : 4;
        obj->u.obj.mem = xrealloc(obj->u.obj.mem, obj->u.obj.cap * sizeof(JMember));
    }
    obj->u.obj.mem[obj->u.obj.len].key = xstrdup(key);
    obj->u.obj.mem[obj->u.obj.len].val = val;
    obj->u.obj.len++;
}

void j_obj_set_str(Json *obj, const char *key, const char *val) { j_obj_set(obj, key, j_str(val)); }
void j_obj_set_num(Json *obj, const char *key, double val) { j_obj_set(obj, key, j_num(val)); }
void j_obj_set_bool(Json *obj, const char *key, int val) { j_obj_set(obj, key, j_bool(val)); }
void j_obj_set_null(Json *obj, const char *key) { j_obj_set(obj, key, j_null()); }

Json *j_get(const Json *obj, const char *key) {
    if (!obj || obj->type != J_OBJ || !key) return NULL;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.mem[i].key, key) == 0) return obj->u.obj.mem[i].val;
    }
    return NULL;
}

const char *j_get_str(const Json *obj, const char *key) {
    Json *v = j_get(obj, key);
    return (v && v->type == J_STR) ? v->u.str : NULL;
}

double j_get_num(const Json *obj, const char *key, double def) {
    Json *v = j_get(obj, key);
    if (!v) return def;
    if (v->type == J_NUM) return v->u.num;
    if (v->type == J_STR) {
        char *end = NULL;
        double d = strtod(v->u.str, &end);
        if (end && end != v->u.str) return d;
    }
    return def;
}

int j_get_bool(const Json *obj, const char *key, int def) {
    Json *v = j_get(obj, key);
    if (!v) return def;
    if (v->type == J_BOOL) return v->u.b;
    return def;
}

int j_is_null(const Json *j) { return !j || j->type == J_NULL; }

void j_obj_del(Json *obj, const char *key) {
    if (!obj || obj->type != J_OBJ) return;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.mem[i].key, key) == 0) {
            free(obj->u.obj.mem[i].key);
            j_free(obj->u.obj.mem[i].val);
            memmove(&obj->u.obj.mem[i], &obj->u.obj.mem[i + 1], (obj->u.obj.len - i - 1) * sizeof(JMember));
            obj->u.obj.len--;
            return;
        }
    }
}

/* ------------------------------------------------------------------ 解析 */

typedef struct {
    const char *s;
    size_t len;
    size_t pos;
    int line;
    int col;
    int depth;
    char *err;
} Parser;

static void set_err(Parser *p, const char *msg) {
    if (p->err) return;
    p->err = xasprintf("line %d column %d: %s", p->line, p->col, msg);
}

static void advance(Parser *p) {
    if (p->pos < p->len) {
        if (p->s[p->pos] == '\n') {
            p->line++;
            p->col = 1;
        } else {
            p->col++;
        }
        p->pos++;
    }
}

static void skip_ws(Parser *p) {
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') advance(p);
        else break;
    }
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void utf8_encode(StrBuf *sb, unsigned cp) {
    if (cp < 0x80) {
        sb_addch(sb, (char)cp);
    } else if (cp < 0x800) {
        sb_addch(sb, (char)(0xC0 | (cp >> 6)));
        sb_addch(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        sb_addch(sb, (char)(0xE0 | (cp >> 12)));
        sb_addch(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_addch(sb, (char)(0x80 | (cp & 0x3F)));
    } else {
        sb_addch(sb, (char)(0xF0 | (cp >> 18)));
        sb_addch(sb, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_addch(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_addch(sb, (char)(0x80 | (cp & 0x3F)));
    }
}

static int parse_hex4(Parser *p, unsigned *out) {
    if (p->pos + 4 > p->len) {
        set_err(p, "invalid \\u escape");
        return -1;
    }
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hexval(p->s[p->pos + (size_t)i]);
        if (h < 0) {
            set_err(p, "invalid \\u escape");
            return -1;
        }
        v = (v << 4) | (unsigned)h;
    }
    for (int i = 0; i < 4; i++) advance(p);
    *out = v;
    return 0;
}

static Json *parse_string(Parser *p) {
    /* 调用时当前字符为开引号 */
    advance(p);
    StrBuf sb;
    sb_init(&sb);
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos];
        if (c == '"') {
            advance(p);
            Json *j = j_strn(sb.data ? sb.data : "", sb.len);
            sb_free(&sb);
            return j;
        }
        if (c < 0x20) {
            set_err(p, "invalid control character in string");
            sb_free(&sb);
            return NULL;
        }
        if (c == '\\') {
            advance(p);
            if (p->pos >= p->len) {
                set_err(p, "unterminated string escape");
                sb_free(&sb);
                return NULL;
            }
            char e = p->s[p->pos];
            advance(p);
            switch (e) {
                case '"': sb_addch(&sb, '"'); break;
                case '\\': sb_addch(&sb, '\\'); break;
                case '/': sb_addch(&sb, '/'); break;
                case 'b': sb_addch(&sb, '\b'); break;
                case 'f': sb_addch(&sb, '\f'); break;
                case 'n': sb_addch(&sb, '\n'); break;
                case 'r': sb_addch(&sb, '\r'); break;
                case 't': sb_addch(&sb, '\t'); break;
                case 'u': {
                    unsigned cp = 0;
                    if (parse_hex4(p, &cp) != 0) {
                        sb_free(&sb);
                        return NULL;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (p->pos + 2 <= p->len && p->s[p->pos] == '\\' && p->s[p->pos + 1] == 'u') {
                            advance(p);
                            advance(p);
                            unsigned lo = 0;
                            if (parse_hex4(p, &lo) != 0) {
                                sb_free(&sb);
                                return NULL;
                            }
                            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            } else {
                                cp = 0xFFFD;
                            }
                        } else {
                            cp = 0xFFFD;
                        }
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        cp = 0xFFFD;
                    }
                    utf8_encode(&sb, cp);
                    break;
                }
                default:
                    set_err(p, "invalid escape character");
                    sb_free(&sb);
                    return NULL;
            }
            continue;
        }
        sb_addch(&sb, (char)c);
        advance(p);
    }
    set_err(p, "unterminated string");
    sb_free(&sb);
    return NULL;
}

static Json *parse_value(Parser *p);

static Json *parse_array(Parser *p) {
    if (++p->depth > 512) {
        set_err(p, "nesting too deep");
        return NULL;
    }
    advance(p); /* [ */
    Json *arr = j_arr();
    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == ']') {
        advance(p);
        p->depth--;
        return arr;
    }
    while (1) {
        skip_ws(p);
        Json *v = parse_value(p);
        if (!v) {
            j_free(arr);
            return NULL;
        }
        j_arr_push(arr, v);
        skip_ws(p);
        if (p->pos >= p->len) {
            set_err(p, "unterminated array");
            j_free(arr);
            return NULL;
        }
        char c = p->s[p->pos];
        if (c == ',') {
            advance(p);
            continue;
        }
        if (c == ']') {
            advance(p);
            p->depth--;
            return arr;
        }
        set_err(p, "expected ',' or ']'");
        j_free(arr);
        return NULL;
    }
}

static Json *parse_object(Parser *p) {
    if (++p->depth > 512) {
        set_err(p, "nesting too deep");
        return NULL;
    }
    advance(p); /* { */
    Json *obj = j_obj();
    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == '}') {
        advance(p);
        p->depth--;
        return obj;
    }
    while (1) {
        skip_ws(p);
        if (p->pos >= p->len || p->s[p->pos] != '"') {
            set_err(p, "expected string key");
            j_free(obj);
            return NULL;
        }
        Json *keyj = parse_string(p);
        if (!keyj) {
            j_free(obj);
            return NULL;
        }
        skip_ws(p);
        if (p->pos >= p->len || p->s[p->pos] != ':') {
            set_err(p, "expected ':'");
            j_free(keyj);
            j_free(obj);
            return NULL;
        }
        advance(p);
        skip_ws(p);
        Json *val = parse_value(p);
        if (!val) {
            j_free(keyj);
            j_free(obj);
            return NULL;
        }
        j_obj_set(obj, keyj->u.str, val);
        j_free(keyj);
        skip_ws(p);
        if (p->pos >= p->len) {
            set_err(p, "unterminated object");
            j_free(obj);
            return NULL;
        }
        char c = p->s[p->pos];
        if (c == ',') {
            advance(p);
            continue;
        }
        if (c == '}') {
            advance(p);
            p->depth--;
            return obj;
        }
        set_err(p, "expected ',' or '}'");
        j_free(obj);
        return NULL;
    }
}

static Json *parse_number(Parser *p) {
    size_t start = p->pos;
    if (p->pos < p->len && p->s[p->pos] == '-') advance(p);
    if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) {
        set_err(p, "invalid number");
        return NULL;
    }
    if (p->s[p->pos] == '0') {
        advance(p);
    } else {
        while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos])) advance(p);
    }
    if (p->pos < p->len && p->s[p->pos] == '.') {
        advance(p);
        if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) {
            set_err(p, "invalid number");
            return NULL;
        }
        while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos])) advance(p);
    }
    if (p->pos < p->len && (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
        advance(p);
        if (p->pos < p->len && (p->s[p->pos] == '+' || p->s[p->pos] == '-')) advance(p);
        if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) {
            set_err(p, "invalid number");
            return NULL;
        }
        while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos])) advance(p);
    }
    char *num = xstrndup(p->s + start, p->pos - start);
    errno = 0;
    double d = strtod(num, NULL);
    free(num);
    return j_num(d);
}

static int match_literal(Parser *p, const char *lit) {
    size_t n = strlen(lit);
    if (p->pos + n > p->len || strncmp(p->s + p->pos, lit, n) != 0) return 0;
    for (size_t i = 0; i < n; i++) advance(p);
    return 1;
}

static Json *parse_value(Parser *p) {
    skip_ws(p);
    if (p->pos >= p->len) {
        set_err(p, "expecting value");
        return NULL;
    }
    char c = p->s[p->pos];
    if (c == '"') return parse_string(p);
    if (c == '{') return parse_object(p);
    if (c == '[') return parse_array(p);
    if (c == '-' || isdigit((unsigned char)c)) return parse_number(p);
    if (match_literal(p, "null")) return j_null();
    if (match_literal(p, "true")) return j_bool(1);
    if (match_literal(p, "false")) return j_bool(0);
    set_err(p, "expecting value");
    return NULL;
}

Json *j_parse(const char *text, size_t len, char **err) {
    Parser p;
    memset(&p, 0, sizeof(p));
    p.s = text;
    p.len = len;
    p.line = 1;
    p.col = 1;
    if (len >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) {
        p.pos = 3; /* 容忍 UTF-8 BOM */
    }
    Json *v = parse_value(&p);
    if (v) {
        skip_ws(&p);
        if (p.pos != p.len) {
            set_err(&p, "extra data");
            j_free(v);
            v = NULL;
        }
    }
    if (!v && err) *err = p.err ? p.err : xstrdup("invalid JSON");
    else free(p.err);
    return v;
}

/* ------------------------------------------------------------------ 序列化 */

static void dump_string(StrBuf *sb, const char *s) {
    sb_addch(sb, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"': sb_add(sb, "\\\""); break;
            case '\\': sb_add(sb, "\\\\"); break;
            case '\b': sb_add(sb, "\\b"); break;
            case '\f': sb_add(sb, "\\f"); break;
            case '\n': sb_add(sb, "\\n"); break;
            case '\r': sb_add(sb, "\\r"); break;
            case '\t': sb_add(sb, "\\t"); break;
            default:
                if (*p < 0x20) sb_addf(sb, "\\u%04x", (unsigned)*p);
                else sb_addch(sb, (char)*p);
                break;
        }
    }
    sb_addch(sb, '"');
}

static void dump_number(StrBuf *sb, double d) {
    if (isnan(d) || isinf(d)) {
        sb_add(sb, "null");
        return;
    }
    if (d == 0.0) {
        sb_add(sb, "0");
        return;
    }
    if (d >= -9007199254740992.0 && d <= 9007199254740992.0 && d == (double)(long long)d) {
        sb_addf(sb, "%lld", (long long)d);
        return;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "%.15g", d);
    /* 尽量用可往返的精度重新格式化 */
    double back = strtod(buf, NULL);
    if (back != d) snprintf(buf, sizeof(buf), "%.17g", d);
    sb_add(sb, buf);
}

static void indent(StrBuf *sb, int n) {
    for (int i = 0; i < n; i++) sb_addch(sb, ' ');
}

static void dump_value(StrBuf *sb, const Json *j, int pretty, int level) {
    if (!j) {
        sb_add(sb, "null");
        return;
    }
    switch (j->type) {
        case J_NULL: sb_add(sb, "null"); break;
        case J_BOOL: sb_add(sb, j->u.b ? "true" : "false"); break;
        case J_NUM: dump_number(sb, j->u.num); break;
        case J_STR: dump_string(sb, j->u.str); break;
        case J_ARR:
            if (j->u.arr.len == 0) {
                sb_add(sb, "[]");
                break;
            }
            sb_addch(sb, '[');
            for (size_t i = 0; i < j->u.arr.len; i++) {
                if (pretty) {
                    sb_addch(sb, '\n');
                    indent(sb, level + 1);
                }
                dump_value(sb, j->u.arr.items[i], pretty, level + 1);
                if (i + 1 < j->u.arr.len) sb_addch(sb, ',');
            }
            if (pretty) {
                sb_addch(sb, '\n');
                indent(sb, level);
            }
            sb_addch(sb, ']');
            break;
        case J_OBJ:
            if (j->u.obj.len == 0) {
                sb_add(sb, "{}");
                break;
            }
            sb_addch(sb, '{');
            for (size_t i = 0; i < j->u.obj.len; i++) {
                if (pretty) {
                    sb_addch(sb, '\n');
                    indent(sb, level + 1);
                }
                dump_string(sb, j->u.obj.mem[i].key);
                sb_add(sb, pretty ? ": " : ":");
                dump_value(sb, j->u.obj.mem[i].val, pretty, level + 1);
                if (i + 1 < j->u.obj.len) sb_addch(sb, ',');
            }
            if (pretty) {
                sb_addch(sb, '\n');
                indent(sb, level);
            }
            sb_addch(sb, '}');
            break;
    }
}

char *j_stringify(const Json *j, int pretty, size_t *len_out) {
    StrBuf sb;
    sb_init(&sb);
    dump_value(&sb, j, pretty, 0);
    if (len_out) *len_out = sb.len;
    return sb_detach(&sb);
}

char *j_stringify_compact(const Json *j) { return j_stringify(j, 0, NULL); }
