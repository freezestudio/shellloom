/* ShellLoom 单元测试：JSON、SHA-256、价格表、配置合并、提供方辅助函数。 */
#include "auth.h"
#include "config.h"
#include "json.h"
#include "provider.h"
#include "sha256.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); g_fail++; } \
} while (0)

static void test_util(void) {
    char *s = xstrndup("abc", 100);
    CHECK(strcmp(s, "abc") == 0, "xstrndup stops at NUL when n is larger than the string");
    free(s);
    char *zh = utf8_truncate_dup("中文测试", 4);
    CHECK(strcmp(zh, "中") == 0, "utf8_truncate_dup does not cut a character (4 bytes)");
    free(zh);
    char *zh2 = utf8_truncate_dup("中文测试", 6);
    CHECK(strcmp(zh2, "中文") == 0, "utf8_truncate_dup keeps whole characters (6 bytes)");
    free(zh2);
    char partial[] = {'a', (char)0xE4, (char)0xB8, '\0'};
    CHECK(utf8_truncate_len(partial, 3) == 1, "utf8_truncate_len trims an incomplete trailing sequence");
    CHECK(utf8_trim_len(partial, 3) == 1, "utf8_trim_len trims an incomplete trailing sequence");
    char *r = str_replace_all("a{b}c{d}", "{", "[");
    CHECK(strcmp(r, "a[b}c[d}") == 0, "str_replace_all");
    free(r);
    char commas[64];
    format_commas(1234567, commas, sizeof(commas));
    CHECK(strcmp(commas, "1,234,567") == 0, "format_commas");
    format_commas(-1000, commas, sizeof(commas));
    CHECK(strcmp(commas, "-1,000") == 0, "format_commas negative");
    char hex[33];
    random_hex(hex, 16);
    CHECK(strlen(hex) == 32, "random_hex length");
    char *u = uuid_dashed_from_hex(hex);
    CHECK(strlen(u) == 36 && u[8] == '-' && u[13] == '-' && u[18] == '-' && u[23] == '-', "uuid formatting");
    free(u);
}

static void test_json(void) {
    const char *src = "{\"b\":[1,{\"c\":\"x\"}],\"a\":\"\\u4e2d\\u6587\\n\",\"t\":true,\"n\":null,\"f\":1.5}";
    char *err = NULL;
    Json *j = j_parse(src, strlen(src), &err);
    CHECK(j != NULL, "parse valid JSON");
    CHECK(err == NULL, "no parse error");
    CHECK(strcmp(j_get_str(j, "a"), "中文\n") == 0, "unicode escape decoding");
    CHECK(j_get_bool(j, "t", 0) == 1, "boolean true");
    CHECK(j_is_null(j_get(j, "n")), "null value");
    CHECK(j_get_num(j, "f", 0) == 1.5, "number value");
    Json *b = j_get(j, "b");
    CHECK(j_len(b) == 2, "array length");
    CHECK(strcmp(j_get_str(j_arr_get(b, 1), "c"), "x") == 0, "nested object");
    char *pretty = j_stringify(j, 1, NULL);
    const char *expected =
        "{\n"
        " \"b\": [\n"
        "  1,\n"
        "  {\n"
        "   \"c\": \"x\"\n"
        "  }\n"
        " ],\n"
        " \"a\": \"中文\\n\",\n"
        " \"t\": true,\n"
        " \"n\": null,\n"
        " \"f\": 1.5\n"
        "}";
    CHECK(strcmp(pretty, expected) == 0, "pretty printing matches indent=1 style");
    Json *j2 = j_parse(pretty, strlen(pretty), NULL);
    CHECK(j2 && j_equal(j, j2), "reparse pretty output equals original");
    j_free(j2);
    free(pretty);
    j_free(j);

    Json *sur = j_parse("\"\\ud83d\\ude00\"", strlen("\"\\ud83d\\ude00\""), NULL);
    CHECK(sur && strcmp(sur->u.str, "😀") == 0, "surrogate pair decodes to UTF-8");
    j_free(sur);

    Json *dup = j_parse("{\"k\":1,\"k\":2}", strlen("{\"k\":1,\"k\":2}"), NULL);
    CHECK(dup && j_get_num(dup, "k", 0) == 2 && j_len(dup) == 1, "duplicate key keeps last value");
    j_free(dup);

    char *bad_err = NULL;
    Json *bad = j_parse("{\"a\": [1, 2,]}", strlen("{\"a\": [1, 2,]}"), &bad_err);
    CHECK(bad == NULL && bad_err != NULL, "trailing comma rejected with error message");
    free(bad_err);
    j_free(bad);

    Json *empty = j_obj();
    char *s = j_stringify(empty, 1, NULL);
    CHECK(strcmp(s, "{}") == 0, "empty object prints {}");
    free(s);
    j_free(empty);

    Json *o = j_obj();
    j_obj_set_str(o, "s", "quote\" back\\ nl\n tab\t ctl\x01");
    char *esc = j_stringify_compact(o);
    Json *back = j_parse(esc, strlen(esc), NULL);
    CHECK(back && j_equal(o, back), "string escaping round trip");
    j_free(back);
    free(esc);
    j_free(o);

    Json *mini = j_parse("{\"a\": 1, \"b\": [true, false]}", strlen("{\"a\": 1, \"b\": [true, false]}"), NULL);
    char *compact = j_stringify_compact(mini);
    CHECK(compact && strcmp(compact, "{\"a\":1,\"b\":[true,false]}") == 0, "compact serialization");
    free(compact);
    j_free(mini);
}

static void test_sha256(void) {
    char hex[65];
    sha256_hex("abc", 3, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0, "SHA-256 abc");
    sha256_hex("", 0, hex);
    CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0, "SHA-256 empty");
    const char *long_input = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256_hex(long_input, strlen(long_input), hex);
    CHECK(strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0, "SHA-256 multi-block");
}

static void test_pricing(void) {
    const PriceEntry *e = pricing_lookup("gpt-6.1-sol");
    CHECK(e && fabs(e->input - 2e-6) < 1e-12 && fabs(e->output - 1e-5) < 1e-12, "gpt-6.1-sol price");
    CHECK(e && e->has_long && e->long_above == 272000, "gpt-6.1-sol long context threshold");
    e = pricing_lookup("gw-gpt-6.1-sol");
    CHECK(e && strcmp(e->name, "gpt-6.1-sol") == 0, "gateway prefix ignored for pricing");
    e = pricing_lookup("deepseek/deepseek-reasoner");
    CHECK(e && strcmp(e->name, "deepseek-reasoner") == 0, "provider prefix ignored for pricing");
    e = pricing_lookup("my-gateway-claude-opus-5-5");
    CHECK(e && strcmp(e->name, "claude-opus-5-5") == 0, "family suffix recognized without hyphen separator");
    e = pricing_lookup("deepseek-flash");
    CHECK(e && strcmp(e->name, "deepseek-v4.1-flash") == 0 && fabs(e->input - 1.5e-7) < 1e-12,
          "deepseek-flash alias maps to v4.1-flash pricing");
    e = pricing_lookup("anthropic/claude-opus-5.5");
    CHECK(e && strcmp(e->name, "claude-opus-5-5") == 0, "dotted claude version maps to hyphenated pricing");
    e = pricing_lookup("gw-deepseek-flash");
    CHECK(e && strcmp(e->name, "deepseek-v4.1-flash") == 0, "gateway-prefixed deepseek-flash alias maps to pricing");
    e = pricing_lookup("totally-unknown-model");
    CHECK(e == NULL, "unknown model has no price entry");
    CHECK(context_window_for_model("gpt-6.1-sol") == 500000, "context window gpt-6.1-sol");
    CHECK(context_window_for_model("gw-claude-opus-5-5") == 1000000, "context window base model");
    CHECK(context_window_for_model("deepseek-flash") == 1048576, "deepseek-flash alias context window");
    CHECK(context_window_for_model("anthropic/claude-opus-5.5") == 1000000, "dotted claude version context window");
    CHECK(context_window_for_model("unknown") == 0, "unknown context window is 0");

    Json *pr = j_parse("{\"input\":0.000001,\"cached_input\":0.0000001,\"output\":0.000004}", strlen("{\"input\":0.000001,\"cached_input\":0.0000001,\"output\":0.000004}"), NULL);
    Config cfg;
    memset(&cfg, 0, sizeof(cfg));
    config_init_defaults(&cfg);
    cfg.pricing_per_token = pr;
    Json *rates = j_get(cfg.pricing_per_token, "input");
    CHECK(rates && j_get_num(pr, "input", 0) == 1e-6, "pricing_per_token override readable");
    config_free(&cfg);
}

static void test_config(void) {
    const char *settings_json =
        "{\"provider\":\"anthropic\",\"model\":\"claude-opus-5-5\",\"api_base\":\"https://api.anthropic.com\","
        "\"api_key_env\":\"ANTHROPIC_API_KEY\",\"reasoning_effort\":\"low\",\"bash_timeout_s\":33,"
        "\"progress_updates\":false,\"request_max_retries\":7,\"parallel_tool_calls\":false}";
    Json *settings = j_parse(settings_json, strlen(settings_json), NULL);
    Json *ov = j_obj();
    Json *cfg = config_new_session_json("/tmp/work", 0, settings, ov);
    CHECK(strcmp(j_get_str(cfg, "provider"), "anthropic") == 0, "settings provider applied");
    CHECK(strcmp(j_get_str(cfg, "model"), "claude-opus-5-5") == 0, "settings model applied");
    CHECK(strcmp(j_get_str(cfg, "api_base"), "https://api.anthropic.com") == 0, "anthropic default api_base");
    CHECK(strcmp(j_get_str(cfg, "api_key_env"), "ANTHROPIC_API_KEY") == 0, "saved key env kept for same provider");
    CHECK(strcmp(j_get_str(cfg, "reasoning_effort"), "low") == 0, "settings effort applied");
    CHECK(j_get_num(cfg, "bash_timeout_s", 0) == 33, "settings bash_timeout_s applied");
    CHECK(j_get_bool(cfg, "progress_updates", 1) == 0, "explicit progress_updates false kept for headless");
    CHECK(j_get_num(cfg, "request_max_retries", 0) == 7, "settings retry count applied");
    CHECK(j_get_bool(cfg, "parallel_tool_calls", 1) == 0, "settings parallel_tool_calls false kept");
    CHECK(j_get_num(cfg, "max_turns", 0) == 1000, "headless keeps default max_turns");
    CHECK(j_get_num(cfg, "context_window", 0) == 1000000, "anthropic context window filled");
    CHECK(strcmp(j_get_str(cfg, "workdir"), "/tmp/work") == 0, "workdir from cwd");
    j_free(cfg);

    cfg = config_new_session_json("/tmp/work", 1, settings, ov);
    CHECK(j_is_null(j_get(cfg, "max_turns")), "interactive session has unlimited turns");
    CHECK(strcmp(j_get_str(cfg, "reasoning_summary"), "auto") == 0, "interactive session enables reasoning summary");
    j_free(cfg);

    /* 不同提供方的覆盖：不沿用 anthropic 的 model/api_base/key_env */
    Json *ov2 = j_parse("{\"provider\":\"openai-chat\",\"api_base\":\"https://openrouter.ai/api/v1\",\"api_key_env\":\"OPENROUTER_API_KEY\",\"model\":\"anthropic/claude-opus-5.5\"}", strlen("{\"provider\":\"openai-chat\",\"api_base\":\"https://openrouter.ai/api/v1\",\"api_key_env\":\"OPENROUTER_API_KEY\",\"model\":\"anthropic/claude-opus-5.5\"}"), NULL);
    cfg = config_new_session_json("/tmp/work", 0, settings, ov2);
    CHECK(strcmp(j_get_str(cfg, "provider"), "openai-chat") == 0, "provider override applied");
    CHECK(strcmp(j_get_str(cfg, "api_base"), "https://openrouter.ai/api/v1") == 0, "api_base override applied");
    CHECK(strcmp(j_get_str(cfg, "api_key_env"), "OPENROUTER_API_KEY") == 0, "api_key_env override applied");
    CHECK(strcmp(j_get_str(cfg, "model"), "anthropic/claude-opus-5.5") == 0, "model override applied");
    CHECK(j_get_num(cfg, "context_window", 0) == 1000000, "dotted claude alias fills context window");
    CHECK(j_get_bool(cfg, "parallel_tool_calls", 1) == 0, "parallel_tool_calls setting follows provider override");
    j_free(cfg);
    j_free(ov2);

    /* 自定义地址不隐式发送官方密钥；显式 api_key_env 才发送 */
    Json *empty = j_obj();
    Json *ov3 = j_parse("{\"provider\":\"openai-responses\",\"api_base\":\"http://127.0.0.1:8080/v1\"}", strlen("{\"provider\":\"openai-responses\",\"api_base\":\"http://127.0.0.1:8080/v1\"}"), NULL);
    cfg = config_new_session_json("/tmp/work", 0, empty, ov3);
    CHECK(j_is_null(j_get(cfg, "api_key_env")), "custom address has no implicit key env");
    CHECK(strcmp(j_get_str(cfg, "model"), "gpt-6.1-sol") == 0, "default responses model");
    CHECK(j_get_num(cfg, "context_window", 0) == 500000, "default model context window");
    j_free(cfg);
    j_free(ov3);
    Json *ov4 = j_parse("{\"provider\":\"openai-responses\",\"api_base\":\"http://127.0.0.1:8080/v1\",\"api_key_env\":\"MY_KEY\"}", strlen("{\"provider\":\"openai-responses\",\"api_base\":\"http://127.0.0.1:8080/v1\",\"api_key_env\":\"MY_KEY\"}"), NULL);
    cfg = config_new_session_json("/tmp/work", 0, empty, ov4);
    CHECK(strcmp(j_get_str(cfg, "api_key_env"), "MY_KEY") == 0, "explicit custom key env");
    j_free(cfg);
    j_free(ov4);
    Json *ov5 = j_parse("{\"provider\":\"openai-chat\"}", strlen("{\"provider\":\"openai-chat\"}"), NULL);
    cfg = config_new_session_json("/tmp/work", 0, empty, ov5);
    CHECK(j_is_null(j_get(cfg, "model")), "openai-chat without model stays null");
    CHECK(strcmp(j_get_str(cfg, "api_base"), "") == 0, "openai-chat default api_base empty");
    CHECK(j_get_bool(cfg, "parallel_tool_calls", 0) == 1, "parallel_tool_calls defaults to true");
    j_free(cfg);
    j_free(ov5);

    /* 网关路由：按模型名选择协议，保留网关密钥与账号；显式 --provider 禁用网关 */
    const char *gw_json =
        "{\"gateway\":{\"api_base\":\"http://127.0.0.1:4000/v1\",\"api_key_env\":\"GATEWAY_API_KEY\","
        "\"accounts\":{\"gw-\":\"team-a\"},\"model_providers\":{\"private-*\":\"openai-chat\","
        "\"private-large\":\"openai-responses\",\"team-writer\":\"anthropic\"}},\"model\":\"gw-claude-opus-5-5\"}";
    Json *gw_settings = j_parse(gw_json, strlen(gw_json), NULL);
    cfg = config_new_session_json("/tmp/work", 0, gw_settings, ov);
    CHECK(strcmp(j_get_str(cfg, "provider"), "anthropic") == 0, "gateway claude model routes to anthropic");
    CHECK(strcmp(j_get_str(cfg, "api_base"), "http://127.0.0.1:4000") == 0, "gateway anthropic base strips /v1");
    CHECK(strcmp(j_get_str(cfg, "api_key_env"), "GATEWAY_API_KEY") == 0, "gateway key env applied");
    CHECK(strcmp(j_get_str(cfg, "auth"), "api_key") == 0, "gateway sets auth api_key");
    CHECK(strcmp(j_get_str(j_get(cfg, "accounts"), "gw-"), "team-a") == 0, "gateway accounts copied");
    j_free(cfg);
    Json *gw_ov = j_parse("{\"model\":\"gw-kimi-k3.1-pro\"}", strlen("{\"model\":\"gw-kimi-k3.1-pro\"}"), NULL);
    cfg = config_new_session_json("/tmp/work", 0, gw_settings, gw_ov);
    CHECK(strcmp(j_get_str(cfg, "provider"), "openai-chat") == 0, "gateway kimi family routes to chat");
    CHECK(strcmp(j_get_str(cfg, "api_base"), "http://127.0.0.1:4000/v1") == 0, "gateway chat keeps /v1");
    j_free(cfg);
    j_free(gw_ov);
    Json *gw_override = j_parse("{\"provider\":\"openai-responses\"}", strlen("{\"provider\":\"openai-responses\"}"), NULL);
    cfg = config_new_session_json("/tmp/work", 0, gw_settings, gw_override);
    CHECK(j_is_null(j_get(cfg, "gateway")), "explicit provider override disables gateway");
    CHECK(strcmp(j_get_str(cfg, "api_base"), "https://api.openai.com/v1") == 0, "provider override uses its own base");
    j_free(cfg);
    j_free(gw_override);
    Json *gateway = j_get(gw_settings, "gateway");
    Json *route = config_gateway_route("private-large", gateway);
    CHECK(route && strcmp(j_get_str(route, "provider"), "openai-responses") == 0, "exact model_providers rule wins");
    j_free(route);
    route = config_gateway_route("private-small", gateway);
    CHECK(route && strcmp(j_get_str(route, "provider"), "openai-chat") == 0, "prefix model_providers rule matches");
    j_free(route);
    route = config_gateway_route("team-writer", gateway);
    CHECK(route && strcmp(j_get_str(route, "provider"), "anthropic") == 0, "exact anthropic model_providers rule");
    j_free(route);
    route = config_gateway_route("unknown-model", gateway);
    CHECK(route && strcmp(j_get_str(route, "provider"), "openai-responses") == 0, "gateway unknown model defaults to responses");
    j_free(route);
    Config gwcfg;
    config_init_defaults(&gwcfg);
    gwcfg.gateway = j_dup(gateway);
    CHECK(config_apply_gateway_route(&gwcfg, "gw-kimi-k3") == 1, "apply gateway route succeeds");
    CHECK(strcmp(gwcfg.provider, "openai-chat") == 0, "apply gateway route updates provider");
    CHECK(gwcfg.accounts && strcmp(j_get_str(gwcfg.accounts, "gw-"), "team-a") == 0, "apply gateway route updates accounts");
    config_free(&gwcfg);
    j_free(gw_settings);
    j_free(empty);
    j_free(ov);
    j_free(settings);
}

static void test_provider_helpers(void) {
    char *detail = provider_error_detail("{\"error\":{\"message\":\"Incorrect API key provided\",\"type\":\"authentication_error\"}}");
    CHECK(strcmp(detail, "Incorrect API key provided") == 0, "error detail from nested message");
    free(detail);
    detail = provider_error_detail("<html><head><title>502 Bad Gateway</title></head><body>oops</body></html>");
    CHECK(strstr(detail, "502 Bad Gateway") != NULL, "HTML title extracted as error detail");
    free(detail);
    detail = provider_error_detail("{\"error\":{\"message\":\"litellm.APIError: upstream said {\\\"error\\\": {\\\"message\\\": \\\"Quota exceeded\\\"}} failed\"}}");
    CHECK(strcmp(detail, "Quota exceeded") == 0, "innermost gateway error message extracted");
    free(detail);

    char *code = provider_error_code("{\"error\":{\"type\":\"invalid_request_error\",\"code\":\"context_length_exceeded\"}}");
    CHECK(code && strcmp(code, "context_length_exceeded") == 0, "error code extracted");
    free(code);
    CHECK(provider_non_retryable("invalid_api_key") == 1, "non-retryable code list");
    CHECK(provider_non_retryable("server_overloaded") == 0, "retryable code not listed");
    CHECK(provider_overflow(400, "{\"error\":{\"code\":\"context_length_exceeded\",\"message\":\"prompt is too long\"}}", "context_length_exceeded") == 1, "overflow detection");
    CHECK(provider_overflow(429, "rate limit exceeded", "rate_limit_error") == 0, "rate limit is not context overflow");
    CHECK(provider_image_input_error("{\"error\":{\"message\":\"invalid image data\"}}") == 1, "image rejection detection");
    CHECK(provider_rejects_transcript_edit(400, "{}", NULL) == 1, "any HTTP 400 counts as edit rejection candidate");
    CHECK(provider_rejects_transcript_edit(422, "{\"error\":{\"message\":\"messages.3: missing field `content`\"}}", NULL) == 1, "422 schema diagnostic for messages");
    CHECK(provider_rejects_transcript_edit(422, "{\"error\":{\"message\":\"tools.0: invalid type\"}}", NULL) == 0, "422 tool schema error is not an edit rejection");
    CHECK(provider_rejects_transcript_edit(200, "{\"error\":{\"type\":\"invalid_request_error\",\"message\":\"No tool output found for function call call_1\"}}", "invalid_request_error") == 1, "stream validation error for unpaired call");

    Json *items = j_arr();
    Json *call = j_obj();
    j_obj_set_str(call, "type", "function_call");
    j_obj_set_str(call, "call_id", "call_1");
    j_obj_set_str(call, "name", "bash");
    j_obj_set_str(call, "arguments", "{\"command\":\"true\"}");
    j_arr_push(items, call);
    Json *user = item_user_text("next");
    j_arr_push(items, user);
    CHECK(provider_pair_calls(items, "NO RESULT") == 1, "pair_calls adds one missing result");
    CHECK(j_len(items) == 3, "paired item inserted");
    Json *out = j_arr_get(items, 1);
    CHECK(out && strcmp(j_get_str(out, "type"), "function_call_output") == 0 && strcmp(j_get_str(out, "call_id"), "call_1") == 0, "result placed right after the call run");
    CHECK(provider_pair_calls(items, "NO RESULT") == 0, "pair_calls is idempotent");
    CHECK(strcmp(j_get_str(j_arr_get(items, 2), "role"), "user") == 0, "user message comes after inserted result");
    Config ds;
    memset(&ds, 0, sizeof(ds));
    ds.api_base = (char *)"https://api.deepseek.com";
    ds.model = (char *)"deepseek-flash";
    CHECK(provider_responses_deepseek_compat(&ds) == 1, "deepseek host enables Responses compatibility");
    ds.api_base = (char *)"https://sub.deepseek.com/v1";
    CHECK(provider_responses_deepseek_compat(&ds) == 1, "deepseek subdomain enables Responses compatibility");
    ds.api_base = (char *)"https://api.openai.com/v1";
    ds.model = (char *)"deepseek/deepseek-v4-pro";
    CHECK(provider_responses_deepseek_compat(&ds) == 1, "deepseek model slug enables Responses compatibility");
    ds.api_base = (char *)"https://notdeepseek.com/v1";
    ds.model = (char *)"gpt-6.1-sol";
    CHECK(provider_responses_deepseek_compat(&ds) == 0, "unrelated host and model are not DeepSeek compatible");

    Json *ids = j_arr();
    CHECK(provider_open_calls(items, ids) == 0, "no open calls after pairing");
    j_free(ids);
    j_free(items);

    Json *tools = provider_tools_spec("alice", 1, 0);
    Json *tool = j_arr_get(tools, 0);
    const char *desc = j_get_str(tool, "description");
    CHECK(desc && strstr(desc, "as alice") != NULL, "tool description names the account");
    Json *req = j_get(j_get(tool, "parameters"), "required");
    CHECK(j_len(req) == 2 && j_arr_get(req, 1)->type == J_STR && strcmp(j_arr_get(req, 1)->u.str, "description") == 0, "interactive tool requires description");
    CHECK(strcmp(j_arr_get(req, 0)->u.str, "command") == 0, "tool requires command");
    j_free(tools);
    tools = provider_tools_spec("root", 0, 1);
    CHECK(j_len(j_get(j_get(j_arr_get(tools, 0), "parameters"), "required")) == 1, "non-interactive tool requires only command");
    CHECK(j_len(tools) == 1, "non-interactive tools exclude request_user_input");
    j_free(tools);
    tools = provider_tools_spec("alice", 1, 1);
    CHECK(j_len(tools) == 2 && strcmp(j_get_str(j_arr_get(tools, 1), "name"), "request_user_input") == 0,
          "interactive question tool added when enabled");
    j_free(tools);

    Json *with_reasoning = j_parse("[{\"type\":\"reasoning\",\"encrypted_content\":\"x\"},{\"type\":\"message\",\"role\":\"assistant\",\"reasoning_content\":\"r\",\"content\":[{\"type\":\"output_text\",\"text\":\"t\"}]}]", strlen("[{\"type\":\"reasoning\",\"encrypted_content\":\"x\"},{\"type\":\"message\",\"role\":\"assistant\",\"reasoning_content\":\"r\",\"content\":[{\"type\":\"output_text\",\"text\":\"t\"}]}]"), NULL);
    CHECK(provider_strip_reasoning(with_reasoning) == 1, "strip_reasoning removes reasoning items");
    CHECK(j_len(with_reasoning) == 1 && j_get(j_arr_get(with_reasoning, 0), "reasoning_content") == NULL, "strip_reasoning also removes reasoning_content");
    j_free(with_reasoning);

    Json *with_image = j_parse("[{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\",\"text\":\"see\"},{\"type\":\"input_image\",\"image_url\":\"data:image/png;base64,AAAA\"}]}]", strlen("[{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\",\"text\":\"see\"},{\"type\":\"input_image\",\"image_url\":\"data:image/png;base64,AAAA\"}]}]"), NULL);
    CHECK(provider_strip_images(with_image) == 1, "strip_images replaces image parts");
    Json *part = j_arr_get(j_get(j_arr_get(with_image, 0), "content"), 1);
    CHECK(strcmp(j_get_str(part, "type"), "input_text") == 0 && strstr(j_get_str(part, "text"), "image removed") != NULL, "image replacement text");
    j_free(with_image);
}

int main(void) {
    test_util();
    test_json();
    test_sha256();
    test_pricing();
    test_config();
    test_provider_helpers();
    printf("%d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
