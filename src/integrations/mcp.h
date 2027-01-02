/* shellloom — MCP 客户端：stdio 与 Streamable HTTP 两种传输，供 CLI 与模型通过 bash 调用。 */
#ifndef SHELLLOOM_MCP_H
#define SHELLLOOM_MCP_H

#include "json.h"
#include "util.h"

typedef struct McpClient McpClient;

/* 打开并完成 initialize 握手；spec 来自 settings 的 mcp_servers[name]。失败返回 NULL 并写 err_out。 */
McpClient *mcp_client_open(const char *name, const Json *spec, double timeout_s, char **err_out);
void mcp_client_close(McpClient *c);
/* 返回 tools 数组（Json 数组，调用者 j_free）；失败返回 NULL 并写 err_out。 */
Json *mcp_client_tools(McpClient *c, char **err_out);
/* 调用工具，返回 result 对象（调用者 j_free）；失败返回 NULL 并写 err_out。 */
Json *mcp_client_call(McpClient *c, const char *tool, const Json *arguments, char **err_out);
/* MCP 资源与提示词：返回结果对象（调用者 j_free）；失败返回 NULL 并写 err_out。 */
Json *mcp_client_resources(McpClient *c, char **err_out);
Json *mcp_client_resource_templates(McpClient *c, char **err_out);
Json *mcp_client_read_resource(McpClient *c, const char *uri, char **err_out);
Json *mcp_client_prompts(McpClient *c, char **err_out);
Json *mcp_client_get_prompt(McpClient *c, const char *name, const Json *arguments, char **err_out);

/* 把 tools/call 的 result 转成给模型/终端看的文本（malloc）。 */
char *mcp_result_text(const Json *result);

/* settings.mcp_servers 中有效服务器名（已排序）；返回 malloc 数组，用 mcp_server_names_free 释放。 */
char **mcp_server_names(const Json *settings, int *count);
void mcp_server_names_free(char **names, int count);
/* 查找服务器配置（返回 settings 内部对象，勿释放）或 NULL。 */
const Json *mcp_server_spec(const Json *settings, const char *name);
/* 服务器的一行描述（命令或 URL）；malloc。 */
char *mcp_describe_spec(const Json *spec);

#endif
