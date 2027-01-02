#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#include "schema.h"
#include "util.h"

#include <ctype.h>
#include <math.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void schema_errors_init(SchemaErrors *errors) {
    if (!errors) return;
    memset(errors, 0, sizeof(*errors));
}

void schema_errors_free(SchemaErrors *errors) {
    if (!errors) return;
    for (int i = 0; i < errors->count; i++) {
        free(errors->items[i].path);
        free(errors->items[i].keyword);
        free(errors->items[i].message);
    }
    free(errors->items);
    memset(errors, 0, sizeof(*errors));
}

void schema_errors_add(SchemaErrors *errors, const char *path, const char *keyword, const char *message) {
    if (!errors) return;
    if (errors->count == errors->cap) {
        errors->cap = errors->cap ? errors->cap * 2 : 8;
        errors->items = xrealloc(errors->items, (size_t)errors->cap * sizeof(SchemaError));
    }
    SchemaError *e = &errors->items[errors->count++];
    e->path = xstrdup(path ? path : "");
    e->keyword = xstrdup(keyword ? keyword : "");
    e->message = xstrdup(message ? message : "");
}

Json *schema_errors_to_json(const SchemaErrors *errors) {
    Json *arr = j_arr();
    for (int i = 0; errors && i < errors->count; i++) {
        Json *o = j_obj();
        j_obj_set_str(o, "path", errors->items[i].path);
        j_obj_set_str(o, "keyword", errors->items[i].keyword);
        j_obj_set_str(o, "message", errors->items[i].message);
        j_arr_push(arr, o);
    }
    return arr;
}

static char *path_escape(const char *s) {
    StrBuf sb;
    sb_init(&sb);
    for (const char *p = s ? s : ""; *p; p++) {
        if (*p == '~') sb_add(&sb, "~0");
        else if (*p == '/') sb_add(&sb, "~1");
        else sb_addch(&sb, *p);
    }
    return sb_detach(&sb);
}

static char *path_child(const char *path, const char *key) {
    char *esc = path_escape(key);
    char *out = xasprintf("%s/%s", path ? path : "", esc);
    free(esc);
    return out;
}

static char *path_index(const char *path, size_t idx) {
    return xasprintf("%s/%zu", path ? path : "", idx);
}

static char *decode_pointer_token(const char *s, size_t n) {
    StrBuf sb;
    sb_init(&sb);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '~' && i + 1 < n && s[i + 1] == '1') { sb_addch(&sb, '/'); i++; }
        else if (s[i] == '~' && i + 1 < n && s[i + 1] == '0') { sb_addch(&sb, '~'); i++; }
        else sb_addch(&sb, s[i]);
    }
    return sb_detach(&sb);
}

static const Json *resolve_ref(const Json *root, const char *ref) {
    if (!root || !ref) return NULL;
    if (strcmp(ref, "#") == 0) return root;
    if (ref[0] != '#') return NULL;
    const char *p = ref + 1;
    const Json *cur = root;
    while (*p) {
        if (*p != '/') return NULL;
        p++;
        const char *start = p;
        while (*p && *p != '/') p++;
        char *tok = decode_pointer_token(start, (size_t)(p - start));
        int ok = 1;
        if (cur->type == J_OBJ) cur = j_get(cur, tok);
        else if (cur->type == J_ARR) {
            char *end = NULL;
            unsigned long idx = strtoul(tok, &end, 10);
            if (end == tok || *end || idx >= j_len(cur)) ok = 0;
            else cur = j_arr_get(cur, idx);
        } else ok = 0;
        free(tok);
        if (!ok || !cur) return NULL;
    }
    return cur;
}

static int is_number_json(const Json *v) { return v && v->type == J_NUM; }
static double num_value(const Json *v) { return v && v->type == J_NUM ? v->u.num : 0.0; }
static int is_integer_json(const Json *v) {
    return v && v->type == J_NUM && isfinite(v->u.num) && floor(v->u.num) == v->u.num;
}

static size_t utf8_count(const char *s) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) if ((*p & 0xC0) != 0x80) n++;
    return n;
}

static int check_type(const char *type, const Json *v) {
    if (!type) return 1;
    if (strcmp(type, "null") == 0) return !v || v->type == J_NULL;
    if (strcmp(type, "boolean") == 0) return v && v->type == J_BOOL;
    if (strcmp(type, "object") == 0) return v && v->type == J_OBJ;
    if (strcmp(type, "array") == 0) return v && v->type == J_ARR;
    if (strcmp(type, "string") == 0) return v && v->type == J_STR;
    if (strcmp(type, "number") == 0) return is_number_json(v);
    if (strcmp(type, "integer") == 0) return is_integer_json(v);
    return 1;
}

static int valid_date(const char *s, size_t n) {
    if (n != 10 || s[4] != '-' || s[7] != '-') return 0;
    for (size_t i = 0; i < n; i++) if (i != 4 && i != 7 && !isdigit((unsigned char)s[i])) return 0;
    int y = (s[0]-'0')*1000 + (s[1]-'0')*100 + (s[2]-'0')*10 + (s[3]-'0');
    int m = (s[5]-'0')*10 + (s[6]-'0');
    int d = (s[8]-'0')*10 + (s[9]-'0');
    if (m < 1 || m > 12 || d < 1) return 0;
    static const int md[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int max = md[m - 1];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) max = 29;
    return d <= max;
}

static int valid_time(const char *s, size_t n) {
    if (n < 8 || s[2] != ':' || s[5] != ':') return 0;
    for (size_t i = 0; i < 8; i++) if (i != 2 && i != 5 && !isdigit((unsigned char)s[i])) return 0;
    int h = (s[0]-'0')*10 + (s[1]-'0');
    int mi = (s[3]-'0')*10 + (s[4]-'0');
    int se = (s[6]-'0')*10 + (s[7]-'0');
    return h <= 23 && mi <= 59 && se <= 60;
}

static int check_format(const char *fmt, const char *s) {
    if (!fmt || !s) return 1;
    size_t n = strlen(s);
    if (strcmp(fmt, "email") == 0) {
        const char *at = strchr(s, '@');
        return at && at != s && at[1] && strchr(at + 1, '.');
    }
    if (strcmp(fmt, "uri") == 0) return strchr(s, ':') != NULL;
    if (strcmp(fmt, "uri-reference") == 0) return 1;
    if (strcmp(fmt, "date") == 0) return valid_date(s, n);
    if (strcmp(fmt, "time") == 0) return valid_time(s, n);
    if (strcmp(fmt, "date-time") == 0) {
        const char *t = strchr(s, 'T');
        if (!t) t = strchr(s, 't');
        return t && valid_date(s, (size_t)(t - s)) && valid_time(t + 1, n - (size_t)(t - s) - 1);
    }
    if (strcmp(fmt, "uuid") == 0) {
        if (n != 36) return 0;
        for (size_t i = 0; i < n; i++) {
            if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return 0; }
            else if (!isxdigit((unsigned char)s[i])) return 0;
        }
        return 1;
    }
    if (strcmp(fmt, "ipv4") == 0) {
        int parts = 0; const char *p = s;
        while (*p) {
            int val = 0, digits = 0;
            while (isdigit((unsigned char)*p)) { val = val * 10 + (*p - '0'); if (++digits > 3) return 0; p++; }
            if (!digits || val > 255) return 0;
            parts++;
            if (*p == '.') { p++; if (!*p) return 0; }
            else if (*p) return 0;
        }
        return parts == 4;
    }
    if (strcmp(fmt, "hostname") == 0) {
        if (n == 0 || n > 253) return 0;
        return 1;
    }
    return 1;
}

static int pattern_matches(const char *pat, const char *text) {
    regex_t re;
    if (regcomp(&re, pat, REG_EXTENDED | REG_NOSUB) != 0) return 1;
    int rc = regexec(&re, text, 0, NULL, 0);
    regfree(&re);
    return rc == 0;
}

static void validate_node(const Json *schema, const Json *value, const Json *root,
                          const char *path, SchemaErrors *errors, int depth);

static int branch_valid(const Json *schema, const Json *value, const Json *root, int depth) {
    SchemaErrors tmp;
    schema_errors_init(&tmp);
    validate_node(schema, value, root, "", &tmp, depth + 1);
    int ok = tmp.count == 0;
    schema_errors_free(&tmp);
    return ok;
}

static void validate_object(const Json *schema, const Json *value, const Json *root,
                            const char *path, SchemaErrors *errors, int depth) {
    Json *required = j_get(schema, "required");
    if (required && required->type == J_ARR) {
        for (size_t i = 0; i < j_len(required); i++) {
            const char *name = j_get_str(j_arr_get(required, i), NULL);
            Json *rv = j_arr_get(required, i);
            if (!rv || rv->type != J_STR) continue;
            name = rv->u.str;
            if (!j_get(value, name)) {
                char *child = path_child(path, name);
                schema_errors_add(errors, child, "required", "missing required property");
                free(child);
            }
        }
    }
    Json *props = j_get(schema, "properties");
    Json *pats = j_get(schema, "patternProperties");
    Json *additional = j_get(schema, "additionalProperties");
    for (size_t i = 0; i < value->u.obj.len; i++) {
        const char *key = value->u.obj.mem[i].key;
        Json *val = value->u.obj.mem[i].val;
        int matched = 0;
        if (props && props->type == J_OBJ) {
            Json *sub = j_get(props, key);
            if (sub) {
                matched = 1;
                char *child = path_child(path, key);
                validate_node(sub, val, root, child, errors, depth + 1);
                free(child);
            }
        }
        if (pats && pats->type == J_OBJ) {
            for (size_t j = 0; j < pats->u.obj.len; j++) {
                if (pattern_matches(pats->u.obj.mem[j].key, key)) {
                    matched = 1;
                    char *child = path_child(path, key);
                    validate_node(pats->u.obj.mem[j].val, val, root, child, errors, depth + 1);
                    free(child);
                }
            }
        }
        if (!matched && additional) {
            if (additional->type == J_BOOL && !additional->u.b) {
                char *child = path_child(path, key);
                schema_errors_add(errors, child, "additionalProperties", "unknown property");
                free(child);
            } else if (additional->type == J_OBJ) {
                char *child = path_child(path, key);
                validate_node(additional, val, root, child, errors, depth + 1);
                free(child);
            }
        }
    }
    Json *minp = j_get(schema, "minProperties"), *maxp = j_get(schema, "maxProperties");
    if (minp && is_number_json(minp) && (double)value->u.obj.len < num_value(minp))
        schema_errors_add(errors, path, "minProperties", "too few properties");
    if (maxp && is_number_json(maxp) && (double)value->u.obj.len > num_value(maxp))
        schema_errors_add(errors, path, "maxProperties", "too many properties");
    Json *dep = j_get(schema, "dependentRequired");
    if (dep && dep->type == J_OBJ) {
        for (size_t i = 0; i < dep->u.obj.len; i++) {
            if (!j_get(value, dep->u.obj.mem[i].key)) continue;
            Json *list = dep->u.obj.mem[i].val;
            if (list && list->type == J_ARR) {
                for (size_t j = 0; j < j_len(list); j++) {
                    Json *need = j_arr_get(list, j);
                    if (!need || need->type != J_STR) continue;
                    if (!j_get(value, need->u.str)) {
                        char *child = path_child(path, need->u.str);
                        schema_errors_add(errors, child, "dependentRequired", "missing dependency");
                        free(child);
                    }
                }
            }
        }
    }
}

static void validate_array(const Json *schema, const Json *value, const Json *root,
                           const char *path, SchemaErrors *errors, int depth) {
    size_t n = j_len(value);
    Json *items = j_get(schema, "items");
    Json *prefix = j_get(schema, "prefixItems");
    if (items && items->type == J_ARR) {
        for (size_t i = 0; i < j_len(items) && i < n; i++) {
            char *child = path_index(path, i);
            validate_node(j_arr_get(items, i), j_arr_get(value, i), root, child, errors, depth + 1);
            free(child);
        }
    } else if (items) {
        for (size_t i = 0; i < n; i++) {
            if (items->type == J_BOOL) {
                if (!items->u.b && n > 0) { schema_errors_add(errors, path, "items", "items not allowed"); break; }
            } else if (items->type == J_OBJ) {
                char *child = path_index(path, i);
                validate_node(items, j_arr_get(value, i), root, child, errors, depth + 1);
                free(child);
            }
        }
    }
    if (prefix && prefix->type == J_ARR) {
        for (size_t i = 0; i < j_len(prefix) && i < n; i++) {
            char *child = path_index(path, i);
            validate_node(j_arr_get(prefix, i), j_arr_get(value, i), root, child, errors, depth + 1);
            free(child);
        }
    }
    Json *mini = j_get(schema, "minItems"), *maxi = j_get(schema, "maxItems");
    if (mini && is_number_json(mini) && (double)n < num_value(mini))
        schema_errors_add(errors, path, "minItems", "too few items");
    if (maxi && is_number_json(maxi) && (double)n > num_value(maxi))
        schema_errors_add(errors, path, "maxItems", "too many items");
    Json *uniq = j_get(schema, "uniqueItems");
    if (uniq && uniq->type == J_BOOL && uniq->u.b) {
        for (size_t i = 0; i < n; i++)
            for (size_t j = i + 1; j < n; j++)
                if (j_equal(j_arr_get(value, i), j_arr_get(value, j))) {
                    char *child = path_index(path, j);
                    schema_errors_add(errors, child, "uniqueItems", "duplicate item");
                    free(child);
                    return;
                }
    }
}

static void validate_string(const Json *schema, const Json *value, const char *path, SchemaErrors *errors) {
    const char *s = value->u.str ? value->u.str : "";
    size_t chars = utf8_count(s);
    Json *minl = j_get(schema, "minLength"), *maxl = j_get(schema, "maxLength");
    if (minl && is_number_json(minl) && (double)chars < num_value(minl))
        schema_errors_add(errors, path, "minLength", "string too short");
    if (maxl && is_number_json(maxl) && (double)chars > num_value(maxl))
        schema_errors_add(errors, path, "maxLength", "string too long");
    Json *pat = j_get(schema, "pattern");
    if (pat && pat->type == J_STR && !pattern_matches(pat->u.str, s))
        schema_errors_add(errors, path, "pattern", "pattern mismatch");
    Json *fmt = j_get(schema, "format");
    if (fmt && fmt->type == J_STR && !check_format(fmt->u.str, s)) {
        char *msg = xasprintf("invalid %s", fmt->u.str);
        schema_errors_add(errors, path, "format", msg);
        free(msg);
    }
}

static void validate_number(const Json *schema, const Json *value, const char *path, SchemaErrors *errors) {
    double v = value->u.num;
    Json *lo = j_get(schema, "minimum"), *hi = j_get(schema, "maximum");
    Json *elo = j_get(schema, "exclusiveMinimum"), *ehi = j_get(schema, "exclusiveMaximum");
    if (lo && is_number_json(lo) && v < num_value(lo)) schema_errors_add(errors, path, "minimum", "below minimum");
    if (hi && is_number_json(hi) && v > num_value(hi)) schema_errors_add(errors, path, "maximum", "above maximum");
    if (elo && is_number_json(elo) && v <= num_value(elo)) schema_errors_add(errors, path, "exclusiveMinimum", "not above minimum");
    if (ehi && is_number_json(ehi) && v >= num_value(ehi)) schema_errors_add(errors, path, "exclusiveMaximum", "not below maximum");
    Json *mult = j_get(schema, "multipleOf");
    if (mult && is_number_json(mult) && num_value(mult) > 0) {
        double q = v / num_value(mult);
        if (fabs(q - floor(q + 0.5)) > 1e-9) schema_errors_add(errors, path, "multipleOf", "not a multiple");
    }
}

static void validate_node(const Json *schema, const Json *value, const Json *root,
                          const char *path, SchemaErrors *errors, int depth) {
    if (depth > 256) { schema_errors_add(errors, path, "recursion", "schema recursion limit exceeded"); return; }
    if (!schema) return;
    if (schema->type == J_BOOL) {
        if (!schema->u.b) schema_errors_add(errors, path, "false", "value not allowed");
        return;
    }
    if (schema->type != J_OBJ) return;
    Json *ref = j_get(schema, "$ref");
    if (ref && ref->type == J_STR) {
        const Json *target = resolve_ref(root, ref->u.str);
        if (!target) schema_errors_add(errors, path, "$ref", "unresolved reference");
        else validate_node(target, value, root, path, errors, depth + 1);
        if (schema->u.obj.len == 1) return;
    }
    Json *type = j_get(schema, "type");
    if (type) {
        int ok = 1;
        if (type->type == J_STR) ok = check_type(type->u.str, value);
        else if (type->type == J_ARR) {
            ok = 0;
            for (size_t i = 0; i < j_len(type); i++) {
                Json *t = j_arr_get(type, i);
                if (t && t->type == J_STR && check_type(t->u.str, value)) { ok = 1; break; }
            }
        }
        if (!ok) {
            char *expected = type->type == J_STR ? xstrdup(type->u.str) : xstrdup("allowed types");
            if (type->type == J_ARR) {
                StrBuf sb; sb_init(&sb);
                for (size_t i = 0; i < j_len(type); i++) {
                    Json *t = j_arr_get(type, i);
                    if (t && t->type == J_STR) { if (sb.len) sb_addch(&sb, '|'); sb_add(&sb, t->u.str); }
                }
                free(expected); expected = sb_detach(&sb);
            }
            char *msg = xasprintf("expected %s", expected);
            schema_errors_add(errors, path, "type", msg);
            free(msg); free(expected);
        }
    }
    Json *constv = j_get(schema, "const");
    if (constv && !j_equal(constv, value)) schema_errors_add(errors, path, "const", "does not match const");
    Json *en = j_get(schema, "enum");
    if (en && en->type == J_ARR) {
        int found = 0;
        for (size_t i = 0; i < j_len(en); i++) if (j_equal(j_arr_get(en, i), value)) { found = 1; break; }
        if (!found) schema_errors_add(errors, path, "enum", "not one of the allowed values");
    }
    if (value) {
        if (value->type == J_OBJ) validate_object(schema, value, root, path, errors, depth);
        else if (value->type == J_ARR) validate_array(schema, value, root, path, errors, depth);
        else if (value->type == J_STR) validate_string(schema, value, path, errors);
        else if (value->type == J_NUM) validate_number(schema, value, path, errors);
    }
    Json *all = j_get(schema, "allOf");
    if (all && all->type == J_ARR) {
        for (size_t i = 0; i < j_len(all); i++) validate_node(j_arr_get(all, i), value, root, path, errors, depth + 1);
    }
    Json *any = j_get(schema, "anyOf");
    if (any && any->type == J_ARR) {
        int found = 0;
        for (size_t i = 0; i < j_len(any); i++) if (branch_valid(j_arr_get(any, i), value, root, depth)) { found = 1; break; }
        if (!found) schema_errors_add(errors, path, "anyOf", "does not match any schema");
    }
    Json *one = j_get(schema, "oneOf");
    if (one && one->type == J_ARR) {
        int matches = 0;
        for (size_t i = 0; i < j_len(one); i++) if (branch_valid(j_arr_get(one, i), value, root, depth)) matches++;
        if (matches != 1) schema_errors_add(errors, path, "oneOf", "must match exactly one schema");
    }
    Json *nots = j_get(schema, "not");
    if (nots && branch_valid(nots, value, root, depth)) schema_errors_add(errors, path, "not", "matches forbidden schema");
    Json *if_s = j_get(schema, "if");
    if (if_s) {
        int cond = branch_valid(if_s, value, root, depth);
        Json *then_s = j_get(schema, "then"), *else_s = j_get(schema, "else");
        if (cond && then_s) validate_node(then_s, value, root, path, errors, depth + 1);
        if (!cond && else_s) validate_node(else_s, value, root, path, errors, depth + 1);
    }
}

int schema_validate(const Json *schema, const Json *value, SchemaErrors *errors) {
    if (errors) schema_errors_init(errors);
    validate_node(schema, value, schema, "", errors, 0);
    return errors ? errors->count == 0 : 1;
}
