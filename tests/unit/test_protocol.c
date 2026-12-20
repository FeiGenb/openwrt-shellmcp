/*
 * test_protocol.c - MCP lifecycle and dispatch tests / MCP 生命周期与分发测试
 *
 * [Intent / 意图] Drives the real mcp_protocol.c against stub backends, so the
 * handshake, state machine, validation and error-classification rules are all
 * exercised end to end without an OpenWrt runtime. Backend behaviour itself is
 * NOT covered here -- see tests/e2e and the container run for that.
 * 用替身后端驱动真实的 mcp_protocol.c,因此握手、状态机、参数校验与错误分类规则
 * 都无需 OpenWrt 运行时即可端到端跑通。后端行为本身**不在**这里覆盖 —— 那部分
 * 由 tests/e2e 与容器实测负责。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "acl_engine.h"
#include "jsonrpc.h"
#include "mcp_approval.h"
#include "mcp_protocol.h"
#include "test_common.h"

static struct mcp_server srv;
static struct mcp_acl_table *acl;

static void server_reset(void)
{
	char err[256];

	if (acl) {
		mcp_acl_free(acl);
		acl = NULL;
	}

	mcp_server_init(&srv);
	acl = mcp_acl_load("tests/fixtures/acl/core", "tests/fixtures/acl/auto",
			   err, sizeof(err));
	srv.acl = acl;
}

/* Feed one line through parse + dispatch; returns the owned reply or NULL. */
static json_object *call(const char *line)
{
	struct jsonrpc_msg msg;
	json_object *reply = NULL;
	enum jsonrpc_parse_result pr;

	pr = jsonrpc_parse(line, strlen(line), &msg);
	if (pr != JSONRPC_PARSE_OK) {
		reply = jsonrpc_error_for_parse(&msg, pr);
		jsonrpc_msg_release(&msg);
		return reply;
	}

	mcp_server_handle(&srv, &msg, &reply);
	jsonrpc_msg_release(&msg);

	return reply;
}

static json_object *reply_result(json_object *reply)
{
	json_object *r = NULL;

	if (reply)
		json_object_object_get_ex(reply, "result", &r);

	return r;
}

static json_object *reply_error(json_object *reply)
{
	json_object *e = NULL;

	if (reply)
		json_object_object_get_ex(reply, "error", &e);

	return e;
}

static int reply_error_code(json_object *reply)
{
	json_object *e = reply_error(reply), *c = NULL;

	if (!e)
		return 0;
	if (!json_object_object_get_ex(e, "code", &c) || !c)
		return 0;

	return json_object_get_int(c);
}

static bool reply_is_tool_error(json_object *reply)
{
	json_object *result = reply_result(reply), *e = NULL;

	if (!result)
		return false;
	if (!json_object_object_get_ex(result, "isError", &e) || !e)
		return false;

	return json_object_get_boolean(e) != 0;
}

/* Raw text of a tool result's first content item (error or plain text). */
static const char *reply_text(json_object *reply)
{
	json_object *result = reply_result(reply), *content = NULL, *item = NULL;
	json_object *text = NULL;

	if (!result ||
	    !json_object_object_get_ex(result, "content", &content) || !content)
		return NULL;

	item = json_object_array_get_idx(content, 0);
	if (!item ||
	    !json_object_object_get_ex(item, "text", &text) || !text)
		return NULL;

	return json_object_get_string(text);
}

static void init_session(void);

/*
 * [Intent / 意图] Drives the confirm gate through the real dispatcher:
 * a confirm-marked call must be staged, not run; a retry with the id before a
 * human approves must still be refused; after approval the exact call runs
 * once; a replay is refused.
 * 通过真实分派器驱动 confirm 闸门:被标 confirm 的调用只能被暂存,不能执行;
 * 人工批准前带 id 重试仍被拒;批准后那一次具体调用只放行一次;重放被拒。
 */
static void test_confirm_approval_queue(void)
{
	const char *dir = "build/protocol-approval-tmp";
	json_object *reply;
	char id[64] = "";
	DIR *d;
	struct dirent *de;
	size_t plen = strlen("approval-"), slen = strlen(".json");

	/* clean stale files from earlier runs */
	d = opendir(dir);
	if (d) {
		while ((de = readdir(d)) != NULL) {
			char p[512];

			if (!strcmp(de->d_name, ".") ||
			    !strcmp(de->d_name, ".."))
				continue;
			snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
			unlink(p);
		}
		closedir(d);
	}
	mkdir(dir, 0700);

	server_reset();
	srv.acl_pending_dir = dir;
	init_session();

	/* 1. confirm 调用被暂存,isError=true,文本里带审批 id。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":80,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_call\",\"arguments\":{"
		     "\"object\":\"network.interface.wan\",\"method\":\"renew\"}}}");
	TEST_CHECK(reply_result(reply) != NULL);
	TEST_CHECK(reply_is_tool_error(reply));
	TEST_CHECK(reply_text(reply) && strstr(reply_text(reply), "approval"));
	TEST_CHECK(reply_text(reply) && strstr(reply_text(reply), "staged"));
	json_object_put(reply);

	/* 找到暂存记录的 id */
	d = opendir(dir);
	TEST_CHECK(d != NULL);
	if (d) {
		while ((de = readdir(d)) != NULL) {
			size_t n = strlen(de->d_name);

			if (n <= plen + slen ||
			    strncmp(de->d_name, "approval-", plen) ||
			    strcmp(de->d_name + n - slen, ".json"))
				continue;
			memcpy(id, de->d_name + plen, n - plen - slen);
			id[n - plen - slen] = '\0';
		}
		closedir(d);
	}
	TEST_CHECK(id[0] != '\0');

	/* 2. 批准前带 id 重试 → 仍拒绝 */
	{
		char line[512];

		snprintf(line, sizeof(line),
			 "{\"jsonrpc\":\"2.0\",\"id\":81,\"method\":\"tools/call\","
			 "\"params\":{\"name\":\"ubus_call\",\"arguments\":{"
			 "\"object\":\"network.interface.wan\",\"method\":\"renew\","
			 "\"approval\":\"%s\"}}}", id);
		reply = call(line);
		TEST_CHECK(reply_is_tool_error(reply));
		TEST_CHECK(reply_text(reply) &&
			   strstr(reply_text(reply), "not been approved"));
		json_object_put(reply);
	}

	/* 3. 人工批准 */
	TEST_CHECK_INT_EQ(mcp_approval_approve(dir, id, 0, stdout), 0);

	/* 4. 带 id 重试 → 放行一次 */
	{
		char line[512];

		snprintf(line, sizeof(line),
			 "{\"jsonrpc\":\"2.0\",\"id\":82,\"method\":\"tools/call\","
			 "\"params\":{\"name\":\"ubus_call\",\"arguments\":{"
			 "\"object\":\"network.interface.wan\",\"method\":\"renew\","
			 "\"approval\":\"%s\"}}}", id);
		reply = call(line);
		TEST_CHECK(reply_result(reply) != NULL);
		TEST_CHECK(!reply_is_tool_error(reply));
		json_object_put(reply);

		/* 5. 重放同一 id → 拒绝 */
		reply = call(line);
		TEST_CHECK(reply_is_tool_error(reply));
		json_object_put(reply);
	}

	srv.acl_pending_dir = NULL;
}

/* Parse the JSON payload carried in a tool result's text content item.
 * 解析工具结果文本内容项里携带的 JSON 载荷。 */
static json_object *tool_payload(json_object *reply)
{
	json_object *result = reply_result(reply), *content = NULL;
	json_object *item = NULL, *text = NULL;

	if (!result ||
	    !json_object_object_get_ex(result, "content", &content) || !content)
		return NULL;

	item = json_object_array_get_idx(content, 0);
	if (!item ||
	    !json_object_object_get_ex(item, "text", &text) || !text)
		return NULL;

	return json_tokener_parse(json_object_get_string(text));
}

static void init_session(void)
{
	json_object *r;

	r = call("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
		 "\"params\":{\"protocolVersion\":\"2025-06-18\","
		 "\"capabilities\":{},\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}}");
	json_object_put(r);

	r = call("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
	TEST_CHECK(r == NULL);
}

/* ------------------------------------------------------------------ */

static void test_initialize_handshake(void)
{
	json_object *reply, *result, *tmp, *caps, *info;

	server_reset();

	/* 未初始化就发业务请求 → Invalid Request,而不是"方法不存在"。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_INVALID_REQ);
	json_object_put(reply);

	/* ping 在握手前被容忍:探活请求不该因为没握手而失败。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}");
	TEST_CHECK(reply_result(reply) != NULL);
	json_object_put(reply);

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"initialize\",\"params\":{"
		     "\"protocolVersion\":\"2025-06-18\","
		     "\"capabilities\":{\"roots\":{\"listChanged\":true},\"elicitation\":{}},"
		     "\"clientInfo\":{\"name\":\"unit-test\",\"version\":\"9.9\"}}}");

	result = reply_result(reply);
	TEST_CHECK(result != NULL);
	TEST_CHECK_INT_EQ(srv.session.state, MCP_SESSION_INITIALIZING);
	TEST_CHECK_STR_EQ(srv.session.client_name, "unit-test");
	TEST_CHECK_STR_EQ(srv.session.client_version, "9.9");
	TEST_CHECK(srv.session.client_caps.roots);
	TEST_CHECK(srv.session.client_caps.roots_list_changed);
	TEST_CHECK(srv.session.client_caps.elicitation);

	TEST_CHECK(json_object_object_get_ex(result, "protocolVersion", &tmp));
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), "2025-06-18");

	TEST_CHECK(json_object_object_get_ex(result, "capabilities", &caps));
	TEST_CHECK(json_object_object_get_ex(caps, "tools", &tmp));
	TEST_CHECK(json_object_object_get_ex(caps, "resources", &tmp));
	TEST_CHECK(json_object_object_get_ex(caps, "prompts", &tmp));

	TEST_CHECK(json_object_object_get_ex(result, "serverInfo", &info));
	TEST_CHECK(json_object_object_get_ex(info, "name", &tmp));
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), "mcpd");
	TEST_CHECK(json_object_object_get_ex(info, "version", &tmp));

	TEST_CHECK(json_object_object_get_ex(result, "instructions", &tmp));
	TEST_CHECK(strlen(json_object_get_string(tmp)) > 50);

	json_object_put(reply);

	/* initialized 通知不产生响应,但推进状态。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
	TEST_CHECK(reply == NULL);
	TEST_CHECK_INT_EQ(srv.session.state, MCP_SESSION_READY);
}

static void test_version_negotiation(void)
{
	json_object *reply, *result, *tmp;

	/* 未知版本 → 回我们支持的最新版,而不是回显一个自己不认识的版本。 */
	server_reset();
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
		     "\"params\":{\"protocolVersion\":\"1999-01-01\"}}");
	result = reply_result(reply);
	TEST_CHECK(json_object_object_get_ex(result, "protocolVersion", &tmp));
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), MCP_PROTOCOL_VERSION_LATEST);
	json_object_put(reply);

	/* 支持的旧版本 → 原样回显。 */
	server_reset();
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"initialize\","
		     "\"params\":{\"protocolVersion\":\"2024-11-05\"}}");
	result = reply_result(reply);
	TEST_CHECK(json_object_object_get_ex(result, "protocolVersion", &tmp));
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), MCP_PROTOCOL_VERSION_LEGACY);
	json_object_put(reply);

	/* 缺 protocolVersion → 回最新版。 */
	server_reset();
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"initialize\"}");
	result = reply_result(reply);
	TEST_CHECK(json_object_object_get_ex(result, "protocolVersion", &tmp));
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), MCP_PROTOCOL_VERSION_LATEST);
	json_object_put(reply);
}

static void test_method_not_found(void)
{
	json_object *reply;

	server_reset();
	init_session();

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/nonexistent\"}");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_METHOD_NOT_FOUND);
	json_object_put(reply);
}

static void test_tools_list_shape(void)
{
	json_object *reply, *result, *tools, *item, *tmp;
	size_t i, n;

	server_reset();
	init_session();

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\"}");
	result = reply_result(reply);
	TEST_CHECK(result != NULL);
	TEST_CHECK(json_object_object_get_ex(result, "tools", &tools));
	TEST_CHECK(json_object_is_type(tools, json_type_array));

	n = (size_t)json_object_array_length(tools);
	TEST_CHECK_INT_EQ(n, 12);

	/* 每个工具的 schema 必须可解析成对象 —— 编译期常量写错时这里会红。 */
	for (i = 0; i < n; i++) {
		item = json_object_array_get_idx(tools, i);

		TEST_CHECK(json_object_object_get_ex(item, "name", &tmp));
		TEST_CHECK(json_object_is_type(tmp, json_type_string));
		TEST_CHECK(json_object_object_get_ex(item, "description", &tmp));
		TEST_CHECK(json_object_object_get_ex(item, "inputSchema", &tmp));
		TEST_CHECK_INT_EQ(json_object_get_type(tmp), json_type_object);
		TEST_CHECK(json_object_object_get_ex(item, "annotations", &tmp));
	}

	/* 名称排序:mcp_propose_hint 在字母序上先于 ubus_ 与 uci_ 前缀的工具。 */
	item = json_object_array_get_idx(tools, 0);
	json_object_object_get_ex(item, "name", &tmp);
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), "mcp_propose_hint");

	json_object_put(reply);

	/* tools/list 可重复调用,且缓存不得让两次结果互相干扰。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/list\"}");
	TEST_CHECK(reply_result(reply) != NULL);
	json_object_put(reply);
}

static void test_tools_call_protocol_errors(void)
{
	json_object *reply;

	server_reset();
	init_session();

	/* 缺 name */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
		     "\"params\":{}}");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_INVALID_PARAMS);
	json_object_put(reply);

	/* 未知工具 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"no_such_tool\"}}");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_INVALID_PARAMS);
	json_object_put(reply);

	/* 必填参数缺失 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_describe\",\"arguments\":{}}}");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_INVALID_PARAMS);
	json_object_put(reply);

	/* 参数类型错误 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":23,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_describe\","
		     "\"arguments\":{\"object\":123}}}");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_INVALID_PARAMS);
	json_object_put(reply);

	/* 无参数工具却传了 arguments:additionalProperties=false 不在 V1 强制,
	 * 但不得因此失败。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":24,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_list\",\"arguments\":{}}}");
	TEST_CHECK(reply_result(reply) != NULL);
	json_object_put(reply);
}

static void test_tools_call_acl_and_results(void)
{
	json_object *reply, *result, *content, *text, *tmp;

	server_reset();
	init_session();

	/* 策略放行:只读调用成功,isError=false。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_list\",\"arguments\":{}}}");
	result = reply_result(reply);
	TEST_CHECK(result != NULL);
	TEST_CHECK(!reply_is_tool_error(reply));
	TEST_CHECK(json_object_object_get_ex(result, "content", &content));
	TEST_CHECK(json_object_is_type(content, json_type_array));
	TEST_CHECK_INT_EQ(json_object_array_length(content), 1);

	text = json_object_array_get_idx(content, 0);
	TEST_CHECK(json_object_object_get_ex(text, "type", &tmp));
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), "text");
	TEST_CHECK(json_object_object_get_ex(text, "text", &tmp));
	TEST_CHECK(strstr(json_object_get_string(tmp),
			  "network.interface.wan") != NULL);
	json_object_put(reply);

	/* 策略放行:ubus_call 命中 network.interface.* status 的读规则。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":31,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_call\",\"arguments\":{"
		     "\"object\":\"network.interface.wan\",\"method\":\"status\"}}}");
	TEST_CHECK(reply_result(reply) != NULL);
	TEST_CHECK(!reply_is_tool_error(reply));
	json_object_put(reply);

	/*
	 * [安全核心] system.reboot 在 core deny 里。它必须表现为工具执行被拒
	 * (isError),而不是 JSON-RPC 错误 —— 同时绝不能被放行。
	 * system.reboot is a core deny. It must surface as a tool-level refusal,
	 * never as a success.
	 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":32,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_call\",\"arguments\":{"
		     "\"object\":\"system\",\"method\":\"reboot\"}}}");
	TEST_CHECK(reply_result(reply) != NULL);
	TEST_CHECK(reply_is_tool_error(reply));
	json_object_put(reply);

	/* 未在策略中的对象 → 默认拒绝。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":33,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_call\",\"arguments\":{"
		     "\"object\":\"unknown.object\",\"method\":\"anything\"}}}");
	TEST_CHECK(reply_is_tool_error(reply));
	json_object_put(reply);

	/* 命中 core confirm 的规则:V1 没有确认通道,必须拒绝而不是放行。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":34,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_call\",\"arguments\":{"
		     "\"object\":\"network.interface.wan\",\"method\":\"renew\"}}}");
	TEST_CHECK(reply_is_tool_error(reply));
	json_object_put(reply);

	/* uci 读路径 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":35,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"uci_get\",\"arguments\":{"
		     "\"key\":\"network.lan.ipaddr\"}}}");
	TEST_CHECK(!reply_is_tool_error(reply));
	json_object_put(reply);

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":36,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"uci_show\",\"arguments\":{}}}");
	TEST_CHECK(!reply_is_tool_error(reply));
	json_object_put(reply);
}

static void test_no_acl_fails_closed(void)
{
	json_object *reply;

	server_reset();
	mcp_acl_free(acl);
	acl = NULL;
	srv.acl = NULL;

	init_session();

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":40,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"ubus_list\",\"arguments\":{}}}");
	TEST_CHECK(reply_is_tool_error(reply));
	json_object_put(reply);
}

/*
 * [Intent / 意图] A commit persists to disk, so it must open the rollback
 * window by default -- an AI that stops after `commit` would otherwise leave a
 * durable change with no way back. rollback=false opts out explicitly; the
 * timeout is clamped so a client cannot keep the device in limbo forever.
 * commit 会落盘,因此默认必须开启回滚窗口 —— 否则 AI 在 commit 之后一停,就留下
 * 一个无从撤销的持久变更。rollback=false 显式退出;timeout 被夹取,客户端不能
 * 把设备无限期悬着。
 */
static void test_uci_commit_arms_window(void)
{
	json_object *reply, *payload, *tmp;

	server_reset();
	init_session();

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":70,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"uci_commit\",\"arguments\":{}}}");
	TEST_CHECK(!reply_is_tool_error(reply));
	payload = tool_payload(reply);
	TEST_CHECK(payload != NULL);
	TEST_CHECK(json_object_object_get_ex(payload, "rollback_armed", &tmp));
	TEST_CHECK(json_object_get_boolean(tmp));
	TEST_CHECK(json_object_object_get_ex(payload, "timeout_seconds", &tmp));
	TEST_CHECK_INT_EQ(json_object_get_int(tmp), 30);
	json_object_put(payload);
	json_object_put(reply);

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":71,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"uci_commit\",\"arguments\":{"
		     "\"rollback\":false}}}");
	payload = tool_payload(reply);
	TEST_CHECK(payload != NULL);
	TEST_CHECK(!json_object_object_get_ex(payload, "rollback_armed", &tmp));
	json_object_put(payload);
	json_object_put(reply);

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":72,\"method\":\"tools/call\","
		     "\"params\":{\"name\":\"uci_commit\",\"arguments\":{"
		     "\"timeout\":9999}}}");
	payload = tool_payload(reply);
	TEST_CHECK(payload != NULL);
	TEST_CHECK(json_object_object_get_ex(payload, "timeout_seconds", &tmp));
	TEST_CHECK_INT_EQ(json_object_get_int(tmp), 600);
	json_object_put(payload);
	json_object_put(reply);
}

static void test_resources(void)
{
	json_object *reply, *result, *arr, *uri;
	json_object *contents, *item, *text;

	server_reset();
	init_session();

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":50,\"method\":\"resources/list\"}");
	result = reply_result(reply);
	TEST_CHECK(json_object_object_get_ex(result, "resources", &arr));
	TEST_CHECK_INT_EQ(json_object_array_length(arr), 2);
	json_object_put(reply);

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":51,"
		     "\"method\":\"resources/templates/list\"}");
	result = reply_result(reply);
	TEST_CHECK(json_object_object_get_ex(result, "resourceTemplates", &arr));
	TEST_CHECK_INT_EQ(json_object_array_length(arr), 2);
	json_object_put(reply);

	/* 已知资源 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":52,\"method\":\"resources/read\","
		     "\"params\":{\"uri\":\"ubus://list\"}}");
	result = reply_result(reply);
	TEST_CHECK(result != NULL);
	TEST_CHECK(json_object_object_get_ex(result, "contents", &contents));
	item = json_object_array_get_idx(contents, 0);
	TEST_CHECK(json_object_object_get_ex(item, "uri", &uri));
	TEST_CHECK_STR_EQ(json_object_get_string(uri), "ubus://list");
	TEST_CHECK(json_object_object_get_ex(item, "text", &text));
	TEST_CHECK(strstr(json_object_get_string(text), "objects") != NULL);
	json_object_put(reply);

	/* 模板展开 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":53,\"method\":\"resources/read\","
		     "\"params\":{\"uri\":\"ubus://object/network.interface.wan\"}}");
	TEST_CHECK(reply_result(reply) != NULL);
	TEST_CHECK(!reply_is_tool_error(reply));
	json_object_put(reply);

	/* 未知 URI → MCP 专用错误码 -32002,而不是通用参数错误。 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":54,\"method\":\"resources/read\","
		     "\"params\":{\"uri\":\"ubus://nope\"}}");
	TEST_CHECK_INT_EQ(reply_error_code(reply), MCP_ERR_RESOURCE_NOT_FOUND);
	json_object_put(reply);

	/* 缺 uri */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":55,\"method\":\"resources/read\","
		     "\"params\":{}}");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_INVALID_PARAMS);
	json_object_put(reply);
}

static void test_prompts(void)
{
	json_object *reply, *result, *arr, *messages, *msg, *content, *tmp;

	server_reset();
	init_session();

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":60,\"method\":\"prompts/list\"}");
	result = reply_result(reply);
	TEST_CHECK(json_object_object_get_ex(result, "prompts", &arr));
	TEST_CHECK_INT_EQ(json_object_array_length(arr), 3);
	json_object_put(reply);

	reply = call("{\"jsonrpc\":\"2.0\",\"id\":61,\"method\":\"prompts/get\","
		     "\"params\":{\"name\":\"diagnose_network\"}}");
	result = reply_result(reply);
	TEST_CHECK(result != NULL);
	TEST_CHECK(json_object_object_get_ex(result, "messages", &messages));
	msg = json_object_array_get_idx(messages, 0);
	TEST_CHECK(json_object_object_get_ex(msg, "role", &tmp));
	TEST_CHECK_STR_EQ(json_object_get_string(tmp), "user");
	TEST_CHECK(json_object_object_get_ex(msg, "content", &content));
	TEST_CHECK(json_object_object_get_ex(content, "text", &tmp));
	TEST_CHECK(strlen(json_object_get_string(tmp)) > 50);
	json_object_put(reply);

	/* 未知提示 */
	reply = call("{\"jsonrpc\":\"2.0\",\"id\":62,\"method\":\"prompts/get\","
		     "\"params\":{\"name\":\"nope\"}}");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_INVALID_PARAMS);
	json_object_put(reply);
}

static void test_parse_errors_still_answer(void)
{
	json_object *reply;

	server_reset();

	/* 语法错误 → -32700,id 为 null,且会话状态不受影响。 */
	reply = call("{\"jsonrpc\":\"2.0\",");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_PARSE);
	json_object_put(reply);

	/* 空行 → 完全无响应。 */
	reply = call("   ");
	TEST_CHECK(reply == NULL);

	/* 非对象 → -32600 */
	reply = call("[]");
	TEST_CHECK_INT_EQ(reply_error_code(reply), JSONRPC_ERR_INVALID_REQ);
	json_object_put(reply);
}

int main(void)
{
	test_initialize_handshake();
	test_version_negotiation();
	test_method_not_found();
	test_tools_list_shape();
	test_tools_call_protocol_errors();
	test_tools_call_acl_and_results();
	test_no_acl_fails_closed();
	test_uci_commit_arms_window();
	test_confirm_approval_queue();
	test_resources();
	test_prompts();
	test_parse_errors_still_answer();

	if (acl)
		mcp_acl_free(acl);

	/* 释放 tools/list 缓存,让 LeakSanitizer 的报告只反映真实泄漏。 */
	mcp_tools_invalidate_cache();

	return test_summary("test_protocol");
}
