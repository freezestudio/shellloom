/* shellloom — API 密钥存储（$SHELLLOOM_HOME/auth.json，权限 0600）。 */
#ifndef SHELLLOOM_AUTH_H
#define SHELLLOOM_AUTH_H

#include "json.h"

/* 先读环境变量，再读 auth.json 中保存的同名密钥；返回 malloc 字符串或 NULL。 */
char *auth_api_key(const char *env_name);
int auth_set_api_key(const char *env_name, const char *key);
int auth_remove_api_key(const char *env_name, int *removed);
Json *auth_saved_key_names(void);
char *auth_store_path(void);
char *read_secret_line(const char *prompt);

#endif
