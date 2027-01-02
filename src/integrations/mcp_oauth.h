/* shellloom — MCP HTTP 服务器的 OAuth（RFC 9728 / 8414 / 7591，授权码 + PKCE，loopback 回调）。 */
#ifndef SHELLLOOM_MCP_OAUTH_H
#define SHELLLOOM_MCP_OAUTH_H

#include "json.h"

/* 执行一次交互式 OAuth 登录并保存令牌；成功返回 0。 */
int mcp_oauth_login(const char *server_name, const char *url, const Json *spec,
                    int no_browser, double timeout_s, char **err_out);
/* 删除某服务器的 OAuth 令牌（返回是否删除）。 */
int mcp_oauth_logout(const char *server_name);
/* 取当前可用 access token（必要时自动刷新）；没有令牌/失败返回 NULL 并写 err_out。 */
char *mcp_oauth_token(const char *server_name, const char *url, int force_refresh, char **err_out);
/* 是否启用了自动登录（SHELLLOOM_MCP_AUTOLOGIN=0 可关闭）。 */
int mcp_oauth_autologin_enabled(void);
/* 令牌存储文件路径（malloc）。 */
char *mcp_oauth_store_path(void);

#endif
