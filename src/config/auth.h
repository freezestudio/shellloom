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

/* ChatGPT OAuth 登录（PKCE + 本地回调）。token 保存在 auth.json 的 accounts 中。 */
int auth_chatgpt_login(int port, int open_browser, int new_account, char **err_out);
int auth_chatgpt_logout(char **err_out);
int auth_has_chatgpt(void);
/* 返回有效 access token（临近过期或 force_refresh 时刷新）；失败返回 NULL 并写 err_out。 */
char *auth_chatgpt_access_token(int force_refresh, char **err_out);
char *auth_chatgpt_email(void);

/* Google Cloud ADC（authorized_user）访问令牌，供 Vertex AI 使用。 */
int auth_google_available(void);
char *auth_google_problem(void);
char *auth_google_token(int force_refresh, char **err_out);
char *auth_google_adc_path(void);

#endif
