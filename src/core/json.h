/* shellloom — 自带的 JSON DOM、解析器与序列化器（无第三方依赖）。 */
#ifndef SHELLLOOM_JSON_H
#define SHELLLOOM_JSON_H

#include <stddef.h>

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct Json Json;
typedef struct {
    char *key;
    Json *val;
} JMember;

struct Json {
    JType type;
    union {
        int b;
        double num;
        char *str;
        struct {
            Json **items;
            size_t len;
            size_t cap;
        } arr;
        struct {
            JMember *mem;
            size_t len;
            size_t cap;
        } obj;
    } u;
};

Json *j_null(void);
Json *j_bool(int v);
Json *j_num(double v);
Json *j_str(const char *s);
Json *j_strn(const char *s, size_t n);
Json *j_arr(void);
Json *j_obj(void);
void j_free(Json *j);
Json *j_dup(const Json *j);
int j_equal(const Json *a, const Json *b);

void j_arr_push(Json *arr, Json *val);
Json *j_arr_get(const Json *arr, size_t i);
size_t j_len(const Json *j);

void j_obj_set(Json *obj, const char *key, Json *val);
void j_obj_set_str(Json *obj, const char *key, const char *val);
void j_obj_set_num(Json *obj, const char *key, double val);
void j_obj_set_bool(Json *obj, const char *key, int val);
void j_obj_set_null(Json *obj, const char *key);
Json *j_get(const Json *obj, const char *key);
const char *j_get_str(const Json *obj, const char *key);
double j_get_num(const Json *obj, const char *key, double def);
int j_get_bool(const Json *obj, const char *key, int def);
int j_is_null(const Json *j);
void j_obj_del(Json *obj, const char *key);

/* 解析：失败返回 NULL，并把 malloc 的错误说明写入 *err（可为 NULL）。 */
Json *j_parse(const char *text, size_t len, char **err);
/* pretty=1 时使用与原版一致的 indent=1 风格。返回的字符串由调用者释放。 */
char *j_stringify(const Json *j, int pretty, size_t *len_out);
char *j_stringify_compact(const Json *j);

#endif
