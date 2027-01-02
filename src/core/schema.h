/* shellloom — 轻量 JSON Schema 校验（支持 draft-7/2020-12 常用关键字与 JSON Pointer 错误路径）。 */
#ifndef SHELLLOOM_SCHEMA_H
#define SHELLLOOM_SCHEMA_H

#include "json.h"

typedef struct {
    char *path;
    char *keyword;
    char *message;
} SchemaError;

typedef struct {
    SchemaError *items;
    int count, cap;
} SchemaErrors;

void schema_errors_init(SchemaErrors *errors);
void schema_errors_free(SchemaErrors *errors);
void schema_errors_add(SchemaErrors *errors, const char *path, const char *keyword, const char *message);
Json *schema_errors_to_json(const SchemaErrors *errors);

/* 校验 value 是否满足 schema；返回 1 通过、0 有错误（错误累积到 errors，可为 NULL）。 */
int schema_validate(const Json *schema, const Json *value, SchemaErrors *errors);

#endif
