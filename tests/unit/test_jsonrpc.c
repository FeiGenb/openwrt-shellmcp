/*
 * test_jsonrpc.c - JSON-RPC 2.0 envelope tests / JSON-RPC 信封层单元测试
 *
 * [Intent / 意图] These tests guard the two constraints that break real MCP
 * clients when violated: (1) the request id must keep its JSON type, and
 * (2) serialization must never emit a raw newline.
 * 本测试守护两条一旦违反就会破坏真实 MCP 客户端的约束:
 * (1) 请求 id 必须保持其 JSON 类型;(2) 序列化绝不输出裸换行。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <json-c/json.h>

#include "jsonrpc.h"
#include "test_common.h"

static enum jsonrpc_parse_result parse_str(const char *s, struct jsonrpc_msg *m)
{
	return jsonrpc_parse(s, strlen(s), m);
}

static void test_request_number_id(void)
{
	struct jsonrpc_msg m;
	enum jsonrpc_parse_result r;

	r = parse_str("{\"jsonrpc\":\"2.0\",\"id\":1,"
		      "\"method\":\"initialize\",\"params\":{}}", &m);

	TEST_CHECK_INT_EQ(r, JSONRPC_PARSE_OK);
	TEST_CHECK_INT_EQ(m.kind, JSONRPC_MSG_REQUEST);
	TEST_CHECK_STR_EQ(m.method, "initialize");
	TEST_CHECK(m.params != NULL);
	TEST_CHECK_INT_EQ(json_object_get_type(m.params), json_type_object);

	/* [核心约束] A numeric id must stay numeric. Turning it into a string
	 * breaks every client that matches responses by numeric id.
	 * 数字 id 必须保持数字类型,否则按数字匹配响应的客户端全部失效。 */
	TEST_CHECK(m.id != NULL);
	TEST_CHECK_INT_EQ(json_object_get_type(m.id), json_type_int);
	TEST_CHECK_INT_EQ(json_object_get_int(m.id), 1);

	jsonrpc_msg_release(&m);
}

static void test_request_string_id(void)
{
	struct jsonrpc_msg m;
	enum jsonrpc_parse_result r;

	r = parse_str("{\"jsonrpc\":\"2.0\",\"id\":\"req-7\",\"method\":\"ping\"}", &m);

	TEST_CHECK_INT_EQ(r, JSONRPC_PARSE_OK);
	TEST_CHECK_INT_EQ(m.kind, JSONRPC_MSG_REQUEST);
	TEST_CHECK(m.id != NULL);
	TEST_CHECK_INT_EQ(json_object_get_type(m.id), json_type_string);
	TEST_CHECK_STR_EQ(json_object_get_string(m.id), "req-7");
	TEST_CHECK(m.params == NULL);

	jsonrpc_msg_release(&m);
}

static void test_notification(void)
{
	struct jsonrpc_msg m;
	enum jsonrpc_parse_result r;

	r = parse_str("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}",
		      &m);

	TEST_CHECK_INT_EQ(r, JSONRPC_PARSE_OK);
	TEST_CHECK_INT_EQ(m.kind, JSONRPC_MSG_NOTIFICATION);
	/* [核心约束] 判断是否为通知必须看 has_id_member,不能用 id != NULL ——
	 * json-c 用 NULL 指针表示 JSON null。 */
	TEST_CHECK(!m.has_id_member);
	TEST_CHECK(m.id == NULL);
	TEST_CHECK_STR_EQ(m.method, "notifications/initialized");

	jsonrpc_msg_release(&m);
}

static void test_explicit_null_id_is_a_request(void)
{
	struct jsonrpc_msg m;
	enum jsonrpc_parse_result r;

	/* JSON-RPC 2.0: a Notification is a Request *without* the "id" member.
	 * An explicit "id": null therefore still counts as a request.
	 * JSON-RPC 2.0:通知是**没有 id 成员**的请求;显式 "id": null 仍算请求。 */
	r = parse_str("{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"ping\"}", &m);

	TEST_CHECK_INT_EQ(r, JSONRPC_PARSE_OK);
	TEST_CHECK_INT_EQ(m.kind, JSONRPC_MSG_REQUEST);
	/* [回归] json-c 用 NULL 指针表示 JSON null(json_object_new_null() 实测
	 * 返回 NULL,且 get_ex 对 null 值返回 true 但 value 为 NULL)。
	 * 因此 "id":null 必须靠 has_id_member 与"无 id 成员"区分开来。
	 * 这里曾经写成 `m.id != NULL`,在修复前是红的。 */
	TEST_CHECK(m.has_id_member);
	TEST_CHECK(m.id == NULL);

	jsonrpc_msg_release(&m);
}

static void test_error_classification(void)
{
	struct jsonrpc_msg m;

	TEST_CHECK_INT_EQ(parse_str("", &m), JSONRPC_PARSE_EMPTY);
	TEST_CHECK(m.id == NULL);

	TEST_CHECK_INT_EQ(parse_str("   \t\r\n ", &m), JSONRPC_PARSE_EMPTY);

	TEST_CHECK_INT_EQ(parse_str("{\"jsonrpc\":\"2.0\",", &m), JSONRPC_PARSE_SYNTAX);

	TEST_CHECK_INT_EQ(parse_str("[]", &m), JSONRPC_PARSE_NOT_OBJECT);
	/* [回归] 顶层裸字面量:在给定精确长度时 json-c 的 tokener 会返回
	 * json_tokener_continue,从而被误判为语法错误。首字符筛除修掉了它。
	 * 这里曾经期望 NOT_OBJECT 却拿到 SYNTAX,在修复前是红的。 */
	TEST_CHECK_INT_EQ(parse_str("null", &m), JSONRPC_PARSE_NOT_OBJECT);
	TEST_CHECK_INT_EQ(parse_str("123", &m), JSONRPC_PARSE_NOT_OBJECT);
	TEST_CHECK_INT_EQ(parse_str("true", &m), JSONRPC_PARSE_NOT_OBJECT);
	TEST_CHECK_INT_EQ(parse_str("\"str\"", &m), JSONRPC_PARSE_NOT_OBJECT);
	/* 前导空白后仍能正确识别对象 */
	TEST_CHECK_INT_EQ(parse_str("  \t{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}",
				    &m), JSONRPC_PARSE_OK);
	jsonrpc_msg_release(&m);

	/*
	 * Missing "jsonrpc" member.
	 * [契约] jsonrpc_parse() 会把 out 清零,所以复用同一个 struct 之前**必须**
	 * release 上一次的结果,否则上一次持有的 id 引用会被静默泄漏
	 * (LeakSanitizer 发现的第一处泄漏就是这里漏了 release)。
	 * jsonrpc_parse() zeroes `out`, so the previous result MUST be released
	 * before reusing the same struct, or its owned id reference leaks
	 * silently. LeakSanitizer caught exactly this omission here.
	 */
	TEST_CHECK_INT_EQ(parse_str("{\"id\":1,\"method\":\"ping\"}", &m),
			  JSONRPC_PARSE_BAD_VERSION);
	/* The id is salvaged even on protocol-version failure. */
	TEST_CHECK(m.id != NULL);
	TEST_CHECK_INT_EQ(json_object_get_int(m.id), 1);
	jsonrpc_msg_release(&m);

	/* Wrong protocol version string. */
	TEST_CHECK_INT_EQ(parse_str("{\"jsonrpc\":\"1.0\",\"id\":1,\"method\":\"ping\"}",
				    &m), JSONRPC_PARSE_BAD_VERSION);
	TEST_CHECK(m.id != NULL);
	TEST_CHECK_INT_EQ(json_object_get_int(m.id), 1);
	jsonrpc_msg_release(&m);

	/* Neither method nor result/error. */
	TEST_CHECK_INT_EQ(parse_str("{\"jsonrpc\":\"2.0\",\"id\":1}", &m),
			  JSONRPC_PARSE_NO_METHOD);
	jsonrpc_msg_release(&m);

	/* method present but not a string. */
	TEST_CHECK_INT_EQ(parse_str("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":42}", &m),
			  JSONRPC_PARSE_NO_METHOD);
	jsonrpc_msg_release(&m);
}

static void test_two_messages_on_one_line_is_rejected(void)
{
	struct jsonrpc_msg m;

	/* [意图] Silently handling only the first message would drop the second
	 * without any signal; failing loudly is the safe behaviour.
	 * 静默只处理第一条会无提示地丢弃第二条;显式报错才是安全行为。 */
	TEST_CHECK_INT_EQ(
		parse_str("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"a\"}"
			  "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"b\"}", &m),
		JSONRPC_PARSE_SYNTAX);
}

static void test_response_message(void)
{
	struct jsonrpc_msg m;

	TEST_CHECK_INT_EQ(parse_str("{\"jsonrpc\":\"2.0\",\"id\":9,\"result\":{}}", &m),
			  JSONRPC_PARSE_OK);
	TEST_CHECK_INT_EQ(m.kind, JSONRPC_MSG_RESPONSE);
	TEST_CHECK_INT_EQ(json_object_get_int(m.id), 9);
	jsonrpc_msg_release(&m);

	TEST_CHECK_INT_EQ(
		parse_str("{\"jsonrpc\":\"2.0\",\"id\":9,"
			  "\"error\":{\"code\":-32601,\"message\":\"nope\"}}", &m),
		JSONRPC_PARSE_OK);
	TEST_CHECK_INT_EQ(m.kind, JSONRPC_MSG_RESPONSE);
	jsonrpc_msg_release(&m);
}

static void test_real_mcp_initialize_payload(void)
{
	static const char *payload =
		"{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"initialize\",\"params\":{"
		"\"protocolVersion\":\"2025-06-18\","
		"\"capabilities\":{\"roots\":{\"listChanged\":true},\"elicitation\":{}},"
		"\"clientInfo\":{\"name\":\"dsh\",\"version\":\"1.0.0\"}}}";
	struct jsonrpc_msg m;
	json_object *tmp = NULL;

	TEST_CHECK_INT_EQ(parse_str(payload, &m), JSONRPC_PARSE_OK);
	TEST_CHECK_INT_EQ(m.kind, JSONRPC_MSG_REQUEST);
	TEST_CHECK_STR_EQ(m.method, "initialize");
	TEST_CHECK(m.params != NULL);

	TEST_CHECK(json_object_object_get_ex(m.params, "protocolVersion", &tmp));
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), "2025-06-18");

	TEST_CHECK(json_object_object_get_ex(m.params, "clientInfo", &tmp));
	TEST_CHECK(json_object_object_get_ex(tmp, "name", &tmp));
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), "dsh");

	jsonrpc_msg_release(&m);
}

static void test_serialize_is_single_line(void)
{
	json_object *id = json_object_new_int(3);
	json_object *result = json_object_new_object();
	json_object *resp;
	char *line;

	json_object_object_add(result, "note",
			       json_object_new_string("a\nb/c"));

	resp = jsonrpc_response_new(id, result);
	TEST_CHECK(resp != NULL);

	line = jsonrpc_serialize_line(resp);
	TEST_CHECK(line != NULL);

	/* [核心约束] No raw newline may ever appear: it would split one message
	 * into two on the wire. An embedded newline must be escaped as \n.
	 * 绝不出现裸换行:它会把一条消息在传输层劈成两条;内嵌换行必须转义为 \n。 */
	TEST_CHECK(strchr(line, '\n') == NULL);

	/* Slash must not be escaped as "\/" -- object names and uci paths must
	 * survive byte-identical.
	 * 斜杠不得被转义成 "\/",对象名与 uci 路径必须逐字节保持原样。 */
	TEST_CHECK(strstr(line, "\\/") == NULL);
	TEST_CHECK(strstr(line, "a\\nb/c") != NULL);

	/* The numeric id must still be a bare number in the output. */
	TEST_CHECK(strstr(line, "\"id\":3") != NULL);

	free(line);
	json_object_put(resp);
	json_object_put(id);
}

static void test_id_type_survives_round_trip(void)
{
	json_object *reply_id = json_object_new_string("abc");
	json_object *resp = jsonrpc_response_new(reply_id, NULL);
	char *line = jsonrpc_serialize_line(resp);

	TEST_CHECK(line != NULL);
	TEST_CHECK(strstr(line, "\"id\":\"abc\"") != NULL);
	/* A NULL result must become an empty object, never a missing member. */
	TEST_CHECK(strstr(line, "\"result\":{}") != NULL);

	free(line);
	json_object_put(resp);
	json_object_put(reply_id);
}

static void test_error_response_shape(void)
{
	json_object *id = json_object_new_int(11);
	json_object *data = json_object_new_string("detail");
	json_object *resp = jsonrpc_error_new(id, JSONRPC_ERR_INVALID_PARAMS,
					      "Invalid params", data);
	char *line = jsonrpc_serialize_line(resp);

	TEST_CHECK(line != NULL);
	TEST_CHECK(strstr(line, "\"code\":-32602") != NULL);
	TEST_CHECK(strstr(line, "\"message\":\"Invalid params\"") != NULL);
	TEST_CHECK(strstr(line, "\"data\":\"detail\"") != NULL);
	TEST_CHECK(strchr(line, '\n') == NULL);

	free(line);
	json_object_put(resp);
	json_object_put(id);
}

static void test_error_for_parse(void)
{
	struct jsonrpc_msg m;
	json_object *e, *tmp = NULL;
	char *line;

	/* A blank line must never produce a response. */
	memset(&m, 0, sizeof(m));
	TEST_CHECK(jsonrpc_error_for_parse(&m, JSONRPC_PARSE_EMPTY) == NULL);

	/* A syntax error must produce -32700 with a null id. */
	TEST_CHECK_INT_EQ(parse_str("{\"jsonrpc\":", &m), JSONRPC_PARSE_SYNTAX);
	e = jsonrpc_error_for_parse(&m, JSONRPC_PARSE_SYNTAX);
	TEST_CHECK(e != NULL);
	TEST_CHECK(json_object_object_get_ex(e, "error", &tmp));
	TEST_CHECK(json_object_object_get_ex(tmp, "code", &tmp));
	TEST_CHECK_INT_EQ(json_object_get_int(tmp), JSONRPC_ERR_PARSE);

	line = jsonrpc_serialize_line(e);
	TEST_CHECK(strstr(line, "\"id\":null") != NULL);
	free(line);
	json_object_put(e);
	jsonrpc_msg_release(&m);

	/* An invalid-request failure keeps the salvaged id. */
	TEST_CHECK_INT_EQ(parse_str("{\"jsonrpc\":\"1.0\",\"id\":\"x\"}", &m),
			  JSONRPC_PARSE_BAD_VERSION);
	e = jsonrpc_error_for_parse(&m, JSONRPC_PARSE_BAD_VERSION);
	line = jsonrpc_serialize_line(e);
	TEST_CHECK(strstr(line, "\"id\":\"x\"") != NULL);
	TEST_CHECK(strstr(line, "\"code\":-32600") != NULL);
	free(line);
	json_object_put(e);
	jsonrpc_msg_release(&m);
}

int main(void)
{
	test_request_number_id();
	test_request_string_id();
	test_notification();
	test_explicit_null_id_is_a_request();
	test_error_classification();
	test_two_messages_on_one_line_is_rejected();
	test_response_message();
	test_real_mcp_initialize_payload();
	test_serialize_is_single_line();
	test_id_type_survives_round_trip();
	test_error_response_shape();
	test_error_for_parse();

	return test_summary("test_jsonrpc");
}
