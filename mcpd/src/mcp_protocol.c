/*
 * mcp_protocol.c - MCP lifecycle, dispatch and validation /
 *                  MCP 生命周期、方法分发与参数校验
 *
 * [Design / 设计] The method table is the contract: a client can only reach
 * what is listed here, and every entry is a small function with one job.
 * 方法表就是契约:客户端只能触达这里列出的东西,且每一项都是一个职责单一的
 * 小函数。
 */
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "acl_engine.h"
#include "mcp_log.h"
#include "mcp_protocol.h"
#include "mcp_transport.h"
#include "mcp_util.h"
#include "plugins_loader.h"
#include "ubus_bridge.h"
#include "uci_bridge.h"

/*
 * Sent to the client once, in the initialize result. This is the only place the
 * server gets to explain itself to the model, so it states the discovery order
 * and the ACL fact up front.
 * 只在 initialize 结果里向客户端发送一次。这是服务器向模型解释自己的唯一机会,
 * 因此一开头就说明发现顺序与 ACL 的事实。
 */
#define MCPD_INSTRUCTIONS \
	"mcpd exposes this router's native ubus and uci facilities to AI clients. " \
	"Discovery order: ubus_list to enumerate objects, ubus_describe for a " \
	"method signature, then ubus_call to invoke it. Configuration lives in " \
	"uci: uci_show dumps a config or the whole tree, uci_get reads one dotted " \
	"path. Every operation is checked against an on-device ACL policy; " \
	"anything outside policy is refused, and the policy itself is never " \
	"disclosed. This build is read-only: no write tool is registered.\n" \
	"mcpd 把路由器原生的 ubus/uci 能力暴露给 AI 客户端。发现顺序:" \
	"ubus_list 枚举对象 → ubus_describe 查方法签名 → ubus_call 调用。" \
	"配置在 uci 里:uci_show 导出配置文件或整棵树,uci_get 读取单个点分路径。" \
	"所有操作都受设备上的 ACL 策略约束,越权会被拒绝,且不会泄露策略本身。" \
	"本构建为只读版本,未注册任何写工具。"

/* ------------------------------------------------------------------ */
/* Version negotiation / 版本协商                                       */
/* ------------------------------------------------------------------ */

static const char *const supported_versions[] = {
	MCP_PROTOCOL_VERSION_LATEST,
	MCP_PROTOCOL_VERSION_LEGACY,
	NULL,
};

const char *mcp_negotiate_version(const char *client_version)
{
	int i;

	if (client_version) {
		for (i = 0; supported_versions[i]; i++) {
			if (strcmp(client_version, supported_versions[i]) == 0)
				return supported_versions[i];
		}

		/* An unknown version is a normal event during protocol churn:
		 * we answer with our newest and let the client decide.
		 * 协议演进期遇到未知版本是常态:回我们最新的,由客户端决定后续。 */
		MCP_WARN("client asked for protocol %s, answering %s instead",
			 client_version, MCP_PROTOCOL_VERSION_LATEST);
	}

	return MCP_PROTOCOL_VERSION_LATEST;
}

/* ------------------------------------------------------------------ */
/* Argument validation driven by each tool's own schema / 由 schema 驱动 */
/* ------------------------------------------------------------------ */

static bool schema_type_matches(json_object *v, const char *type)
{
	if (!type)
		return true;

	if (!strcmp(type, "string"))
		return json_object_is_type(v, json_type_string);
	if (!strcmp(type, "number"))
		return json_object_is_type(v, json_type_int) ||
		       json_object_is_type(v, json_type_double);
	if (!strcmp(type, "integer"))
		return json_object_is_type(v, json_type_int);
	if (!strcmp(type, "boolean"))
		return json_object_is_type(v, json_type_boolean);
	if (!strcmp(type, "object"))
		return json_object_is_type(v, json_type_object);
	if (!strcmp(type, "array"))
		return json_object_is_type(v, json_type_array);
	if (!strcmp(type, "null"))
		return json_object_is_type(v, json_type_null);

	/* Unknown keywords must not block a legitimate call.
	 * 未知关键字不得阻断合法调用。 */
	return true;
}

/*
 * Validate arguments against the tool's schema.
 * [Intent / 意图] The schema is the single source of truth about parameters, so
 * "what the AI is told" and "what the code enforces" cannot drift apart.
 * schema 是参数的唯一真相,这样"告诉 AI 的"和"代码强制的"不会走偏。
 */
static bool schema_validate(json_object *schema, json_object *args,
			    char *errbuf, size_t errlen)
{
	json_object *required = NULL, *props = NULL;
	size_t i, n;

	if (!schema || !json_object_is_type(schema, json_type_object))
		return true;

	json_object_object_get_ex(schema, "required", &required);
	if (!json_object_is_type(required, json_type_array))
		required = NULL;

	n = required ? (size_t)json_object_array_length(required) : 0;

	if (n > 0 && !json_object_is_type(args, json_type_object)) {
		snprintf(errbuf, errlen, "missing 'arguments' object");
		return false;
	}

	json_object_object_get_ex(schema, "properties", &props);

	for (i = 0; i < n; i++) {
		json_object *name_obj = json_object_array_get_idx(required, i);
		json_object *v = NULL, *prop = NULL, *type = NULL;
		const char *name;

		if (!json_object_is_type(name_obj, json_type_string))
			continue;

		name = json_object_get_string(name_obj);

		if (!json_object_object_get_ex(args, name, &v) || !v) {
			snprintf(errbuf, errlen, "missing required argument: %s",
				 name);
			return false;
		}

		if (props && json_object_object_get_ex(props, name, &prop) && prop &&
		    json_object_object_get_ex(prop, "type", &type) && type &&
		    !schema_type_matches(v, json_object_get_string(type))) {
			snprintf(errbuf, errlen, "argument '%s' has the wrong type",
				 name);
			return false;
		}
	}

	return true;
}

/* ------------------------------------------------------------------ */
/* Method handlers / 方法处理函数                                        */
/* ------------------------------------------------------------------ */

static void session_read_client_info(struct mcp_session *s, json_object *ci)
{
	json_object *v = NULL;

	if (json_object_object_get_ex(ci, "name", &v) && v &&
	    json_object_is_type(v, json_type_string))
		mcp_strlcpy(s->client_name, json_object_get_string(v),
			    sizeof(s->client_name));

	if (json_object_object_get_ex(ci, "version", &v) && v &&
	    json_object_is_type(v, json_type_string))
		mcp_strlcpy(s->client_version, json_object_get_string(v),
			    sizeof(s->client_version));
}

static void session_read_client_caps(struct mcp_session *s, json_object *caps)
{
	json_object *v = NULL, *sub = NULL;

	if (json_object_object_get_ex(caps, "roots", &v) && v) {
		s->client_caps.roots = true;
		if (json_object_object_get_ex(v, "listChanged", &sub) && sub)
			s->client_caps.roots_list_changed =
				json_object_get_boolean(sub) != 0;
	}

	s->client_caps.sampling =
		json_object_object_get_ex(caps, "sampling", &v) && v;

	if (json_object_object_get_ex(caps, "elicitation", &v) && v) {
		s->client_caps.elicitation = true;
		if (json_object_object_get_ex(v, "form", &sub) && sub)
			s->client_caps.elicitation_form = true;
	}
}

static int method_initialize(struct mcp_server *srv, json_object *id,
			     json_object *params, json_object **reply)
{
	json_object *tmp = NULL, *client_info = NULL, *caps = NULL;
	json_object *result, *server_caps, *info;
	const char *requested = NULL, *chosen;

	if (params &&
	    json_object_object_get_ex(params, "protocolVersion", &tmp) && tmp &&
	    json_object_is_type(tmp, json_type_string))
		requested = json_object_get_string(tmp);

	chosen = mcp_negotiate_version(requested);
	mcp_strlcpy(srv->session.protocol_version, chosen,
		    sizeof(srv->session.protocol_version));

	if (params &&
	    json_object_object_get_ex(params, "clientInfo", &client_info) &&
	    client_info && json_object_is_type(client_info, json_type_object))
		session_read_client_info(&srv->session, client_info);

	if (params && json_object_object_get_ex(params, "capabilities", &caps) &&
	    caps && json_object_is_type(caps, json_type_object))
		session_read_client_caps(&srv->session, caps);

	MCP_NOTE("initialize: client=%s/%s protocol=%s",
		 srv->session.client_name[0] ? srv->session.client_name : "?",
		 srv->session.client_version[0] ? srv->session.client_version : "?",
		 chosen);

	result = json_object_new_object();
	json_object_object_add(result, "protocolVersion",
			       json_object_new_string(chosen));

	server_caps = json_object_new_object();
	json_object_object_add(server_caps, "tools", json_object_new_object());
	/* listChanged is deliberately absent: a hints reload can change a tool's
	 * description but never the set of tools, so announcing change
	 * notifications would promise something we never send.
	 * 刻意不宣告 listChanged:hints 重载只会改变工具描述、绝不会改变工具集合,
	 * 宣告变更通知等于承诺一个永远不会发出的消息。 */
	json_object_object_add(server_caps, "resources", json_object_new_object());
	json_object_object_add(server_caps, "prompts", json_object_new_object());
	json_object_object_add(result, "capabilities", server_caps);

	info = json_object_new_object();
	json_object_object_add(info, "name", json_object_new_string("mcpd"));
	json_object_object_add(info, "title",
			       json_object_new_string("OpenWrt ubus/uci MCP shell"));
	json_object_object_add(info, "version",
			       json_object_new_string(MCPD_VERSION));
	json_object_object_add(result, "serverInfo", info);

	json_object_object_add(result, "instructions",
			       json_object_new_string(MCPD_INSTRUCTIONS));

	srv->session.state = MCP_SESSION_INITIALIZING;
	*reply = jsonrpc_response_new(id, result);

	return 0;
}

static int method_ping(struct mcp_server *srv, json_object *id,
		       json_object *params, json_object **reply)
{
	(void)srv;
	(void)params;

	*reply = jsonrpc_response_new(id, json_object_new_object());

	return 0;
}

static int method_tools_list(struct mcp_server *srv, json_object *id,
			     json_object *params, json_object **reply)
{
	json_object *result = json_object_new_object();
	json_object *tools;

	(void)params;

	tools = mcp_tools_build_list();

	/* [Aggregation / 聚合] Plugin-declared tools ride alongside the generic
	 * ones; they are never a replacement (see plugins_loader.h).
	 * 插件声明的工具与通用工具并列;它们绝不替代通用工具。 */
	if (srv->plugins)
		mcp_plugins_append_list(srv->plugins, tools);

	json_object_object_add(result, "tools", tools);
	*reply = jsonrpc_response_new(id, result);

	return 0;
}

/*
 * Execute a plugin-declared tool. Form A: mcpd runs it, so it passes the same
 * ACL gate as every built-in tool. A plugin ships nothing but a declaration,
 * and a declaration it owns is not a grant.
 * 执行插件声明的工具。形态 A:mcpd 执行它,因此它与所有内置工具过同一道 ACL
 * 关。插件只交付一份声明,而自己声明的权限不是授权。
 */
static int call_plugin_tool(struct mcp_server *srv, json_object *id,
			    const struct mcp_plugin_tool *pt, json_object *args,
			    json_object **reply)
{
	json_object *schema, *result = NULL, *error = NULL;
	struct mcp_tool_ctx ctx;
	char errbuf[256];
	char acl_object[160];

	schema = json_tokener_parse(pt->schema_json);
	if (schema) {
		bool ok = schema_validate(schema, args, errbuf, sizeof(errbuf));

		json_object_put(schema);

		if (!ok) {
			*reply = jsonrpc_error_new(id, JSONRPC_ERR_INVALID_PARAMS,
						   errbuf, NULL);
			return 0;
		}
	}

	ctx.session = &srv->session;
	ctx.acl = srv->acl;
	ctx.hints = srv->hints;
	ctx.hints_auto_dir = srv->hints_auto_dir;
	ctx.acl_pending_dir = srv->acl_pending_dir;
	ctx.tool_name = pt->name;
	ctx.args = args;
	ctx.requester = srv->session.client_name[0] ? srv->session.client_name
						    : NULL;

	/* The ACL subject is the plugin identity, not the public "<plugin>.<tool>"
	 * name: ACL files list object "plugin.<plugin>" + method "<tool>", so
	 * granting one tool of a plugin does not implicitly grant the rest.
	 * ACL 主体是插件身份,而不是公开的 "<plugin>.<tool>" 名:ACL 文件写
	 * object "plugin.<plugin>" + method "<tool>",因此授权一个工具不会顺带
	 * 授权该插件的其它工具。 */
	snprintf(acl_object, sizeof(acl_object), "plugin.%s", pt->plugin);

	if (mcp_tools_acl_require(&ctx, acl_object, pt->short_name,
				  pt->readonly ? MCP_ACCESS_READ : MCP_ACCESS_WRITE,
				  &error) < 0) {
		*reply = jsonrpc_response_new(id, mcp_tools_wrap_error(error));
		return 0;
	}

	if (ubus_bridge_call(pt->ubus_object, pt->ubus_method, args, &result,
			     &error) < 0) {
		*reply = jsonrpc_response_new(id, mcp_tools_wrap_error(error));
		return 0;
	}

	if (error)
		json_object_put(error);

	*reply = jsonrpc_response_new(id, mcp_tools_wrap_result(result));

	return 0;
}

static int method_tools_call(struct mcp_server *srv, json_object *id,
			     json_object *params, json_object **reply)
{
	json_object *name_obj = NULL, *args = NULL, *result = NULL, *error = NULL;
	json_object *schema;
	char errbuf[256];
	const struct mcp_tool *tool;
	struct mcp_tool_ctx ctx;
	const char *name;

	if (!params || !json_object_object_get_ex(params, "name", &name_obj) ||
	    !name_obj || !json_object_is_type(name_obj, json_type_string)) {
		*reply = jsonrpc_error_new(id, JSONRPC_ERR_INVALID_PARAMS,
					   "Invalid params: 'name' is required",
					   NULL);
		return 0;
	}

	name = json_object_get_string(name_obj);
	tool = mcp_tool_find(name);

	if (!tool) {
		const struct mcp_plugin_tool *pt =
			mcp_plugins_find(srv->plugins, name);

		if (pt) {
			if (json_object_object_get_ex(params, "arguments", &args) &&
			    args && !json_object_is_type(args, json_type_object))
				args = NULL;

			return call_plugin_tool(srv, id, pt, args, reply);
		}

		/* An unknown tool is a protocol error, not a tool result.
		 * 未知工具是协议错误,不是工具结果。 */
		*reply = jsonrpc_error_new(id, JSONRPC_ERR_INVALID_PARAMS,
					   "Unknown tool",
					   json_object_new_string(name));
		return 0;
	}

	if (json_object_object_get_ex(params, "arguments", &args) && args &&
	    !json_object_is_type(args, json_type_object))
		args = NULL;

	schema = json_tokener_parse(tool->input_schema);
	if (schema) {
		bool ok = schema_validate(schema, args, errbuf, sizeof(errbuf));

		json_object_put(schema);

		if (!ok) {
			*reply = jsonrpc_error_new(id, JSONRPC_ERR_INVALID_PARAMS,
						   errbuf, NULL);
			return 0;
		}
	}

	ctx.session = &srv->session;
	ctx.acl = srv->acl;
	ctx.hints = srv->hints;
	ctx.hints_auto_dir = srv->hints_auto_dir;
	ctx.acl_pending_dir = srv->acl_pending_dir;
	ctx.tool_name = tool->name;
	ctx.args = args;
	ctx.requester = srv->session.client_name[0] ? srv->session.client_name
						    : NULL;

	if (tool->handler(&ctx, args, &result, &error) < 0) {
		/* [Spec / 规范] A tool that ran but failed reports isError inside
		 * the result; it does not become a JSON-RPC error. That keeps the
		 * protocol channel usable for reporting the failure itself.
		 * 工具执行了但失败,要在结果里用 isError 表达,而不是变成
		 * JSON-RPC 错误 —— 这样协议通道本身还能用来报告这次失败。 */
		if (error)
			MCP_INFO("tool %s failed", name);
		*reply = jsonrpc_response_new(id, mcp_tools_wrap_error(error));
		return 0;
	}

	if (error)
		json_object_put(error);	/* handler succeeded; ignore stray error */

	*reply = jsonrpc_response_new(id, mcp_tools_wrap_result(result));

	return 0;
}

/* ------------------------- resources ------------------------- */

struct static_resource {
	const char *uri;
	const char *name;
	const char *description;
};

static const struct static_resource static_resources[] = {
	{ "ubus://list", "ubus-objects",
	  "Every ubus object currently registered / 当前注册的全部 ubus 对象" },
	{ "uci://show", "uci-tree",
	  "Full UCI configuration tree / 完整 UCI 配置树" },
};

struct resource_template {
	const char *uri_template;
	const char *name;
	const char *description;
};

static const struct resource_template resource_templates[] = {
	{ "ubus://object/{name}", "ubus-object",
	  "Method signatures of one ubus object / 单个 ubus 对象的方法签名" },
	{ "uci://config/{name}", "uci-config",
	  "One UCI config file / 单个 UCI 配置文件" },
};

static int method_resources_list(struct mcp_server *srv, json_object *id,
				 json_object *params, json_object **reply)
{
	json_object *result = json_object_new_object();
	json_object *arr = json_object_new_array();
	size_t i;

	(void)srv;
	(void)params;

	for (i = 0; i < sizeof(static_resources) / sizeof(static_resources[0]); i++) {
		json_object *o = json_object_new_object();

		json_object_object_add(o, "uri",
				       json_object_new_string(static_resources[i].uri));
		json_object_object_add(o, "name",
				       json_object_new_string(static_resources[i].name));
		json_object_object_add(o, "description",
				       json_object_new_string(static_resources[i].description));
		json_object_object_add(o, "mimeType",
				       json_object_new_string("application/json"));
		json_object_array_add(arr, o);
	}

	json_object_object_add(result, "resources", arr);
	*reply = jsonrpc_response_new(id, result);

	return 0;
}

static int method_resources_templates(struct mcp_server *srv, json_object *id,
				      json_object *params, json_object **reply)
{
	json_object *result = json_object_new_object();
	json_object *arr = json_object_new_array();
	size_t i;

	(void)srv;
	(void)params;

	for (i = 0; i < sizeof(resource_templates) / sizeof(resource_templates[0]); i++) {
		json_object *o = json_object_new_object();

		json_object_object_add(o, "uriTemplate",
				       json_object_new_string(resource_templates[i].uri_template));
		json_object_object_add(o, "name",
				       json_object_new_string(resource_templates[i].name));
		json_object_object_add(o, "description",
				       json_object_new_string(resource_templates[i].description));
		json_object_object_add(o, "mimeType",
				       json_object_new_string("application/json"));
		json_object_array_add(arr, o);
	}

	json_object_object_add(result, "resourceTemplates", arr);
	*reply = jsonrpc_response_new(id, result);

	return 0;
}

/* Returns 0 on success, -1 with *error set, or -2 for "no such resource". */
static int resource_read(struct mcp_server *srv, const char *uri,
			 json_object **payload, json_object **error)
{
	struct mcp_tool_ctx ctx = { .session = &srv->session, .acl = srv->acl };

	if (!strcmp(uri, "ubus://list")) {
		if (mcp_tools_acl_require(&ctx, "ubus", "list",
					  MCP_ACCESS_READ, error) < 0)
			return -1;
		return ubus_bridge_list(payload, error);
	}

	if (!strncmp(uri, "ubus://object/", 14)) {
		const char *object = uri + 14;

		if (!*object) {
			*error = json_object_new_string("empty ubus object name");
			return -1;
		}
		if (mcp_tools_acl_require(&ctx, "ubus", "describe",
					  MCP_ACCESS_READ, error) < 0)
			return -1;
		return ubus_bridge_describe(object, payload, error);
	}

	if (!strcmp(uri, "uci://show")) {
		if (mcp_tools_acl_require(&ctx, "uci", "show",
					  MCP_ACCESS_READ, error) < 0)
			return -1;
		return uci_bridge_show(NULL, payload, error);
	}

	if (!strncmp(uri, "uci://config/", 13)) {
		const char *config = uri + 13;

		if (!*config) {
			*error = json_object_new_string("empty uci config name");
			return -1;
		}
		if (mcp_tools_acl_require(&ctx, "uci", "show",
					  MCP_ACCESS_READ, error) < 0)
			return -1;
		return uci_bridge_show(config, payload, error);
	}

	return -2;
}

static int method_resources_read(struct mcp_server *srv, json_object *id,
				 json_object *params, json_object **reply)
{
	json_object *uri_obj = NULL, *payload = NULL, *error = NULL;
	json_object *result, *contents, *item;
	const char *uri, *text = NULL;

	if (!params || !json_object_object_get_ex(params, "uri", &uri_obj) ||
	    !uri_obj || !json_object_is_type(uri_obj, json_type_string)) {
		*reply = jsonrpc_error_new(id, JSONRPC_ERR_INVALID_PARAMS,
					   "Invalid params: 'uri' is required", NULL);
		return 0;
	}

	uri = json_object_get_string(uri_obj);

	switch (resource_read(srv, uri, &payload, &error)) {
	case 0:
		break;
	case -2:
		/* MCP defines a dedicated code for this case, so use it rather
		 * than the generic invalid-params error.
		 * MCP 为此定义了专用错误码,不要退回通用的参数错误。 */
		*reply = jsonrpc_error_new(id, MCP_ERR_RESOURCE_NOT_FOUND,
					   "Resource not found",
					   json_object_new_string(uri));
		return 0;
	default:
		*reply = jsonrpc_response_new(id, mcp_tools_wrap_error(error));
		return 0;
	}

	text = json_object_to_json_string_ext(payload, JSON_C_TO_STRING_PLAIN);

	result = json_object_new_object();
	contents = json_object_new_array();
	item = json_object_new_object();

	json_object_object_add(item, "uri", json_object_new_string(uri));
	json_object_object_add(item, "mimeType",
			       json_object_new_string("application/json"));
	json_object_object_add(item, "text",
			       json_object_new_string(text ? text : "{}"));
	json_object_array_add(contents, item);

	json_object_object_add(result, "contents", contents);
	json_object_put(payload);

	*reply = jsonrpc_response_new(id, result);

	return 0;
}

/* -------------------------- prompts -------------------------- */

struct mcp_prompt {
	const char *name;
	const char *title;
	const char *description;
	const char *text;
};

static const struct mcp_prompt mcp_prompts[] = {
	{
		.name = "diagnose_network",
		.title = "Diagnose network connectivity / 诊断网络连通性",
		.description = "Guided WAN/LAN/DNS diagnosis using ubus and uci "
			       "/ 借助 ubus 与 uci 引导排查 WAN/LAN/DNS",
		.text =
			"Diagnose this router's network connectivity. Use ubus_describe "
			"and ubus_call on network.interface.* to check link state, "
			"addresses, routes and DNS, and uci_show network to review "
			"configuration. Report findings as: symptom, evidence (object, "
			"method, value), suspected cause, and the smallest next step. "
			"Do not propose configuration changes unless asked.\n"
			"请诊断本路由器的网络连通性。用 ubus_describe/ubus_call 查 "
			"network.interface.* 的链路状态、地址、路由与 DNS,用 uci_show "
			"network 查看配置。按「症状 → 证据(对象、方法、取值) → 怀疑原因 → "
			"最小下一步」的结构汇报。未经要求不要提出配置变更。",
	},
	{
		.name = "diagnose_wifi",
		.title = "Diagnose wireless / 排查无线问题",
		.description = "Guided wireless diagnosis via ubus hostapd and uci "
			       "wireless / 借助 ubus hostapd 与 uci wireless 排查",
		.text =
			"Diagnose the wireless setup. Enumerate ubus objects with "
			"ubus_list and describe the hostapd/iwinfo ones, then read uci "
			"wireless for the intended configuration. Compare intent against "
			"reality: band, channel, width, encryption, associated clients. "
			"Report only what the evidence supports.\n"
			"请排查无线配置。先用 ubus_list 枚举对象并描述 hostapd/iwinfo 相关对象,"
			"再读 uci wireless 获取预期配置。对比「预期」与「实际」:频段、信道、"
			"带宽、加密、关联客户端数。只报告证据支持的结论。",
	},
	{
		.name = "diagnose_firewall",
		.title = "Audit firewall configuration / 审计防火墙配置",
		.description = "Read-only firewall audit via uci and ubus / 只读方式审计",
		.text =
			"Audit this router's firewall configuration read-only. Use "
			"uci_show firewall and uci_show dhcp, plus ubus objects that "
			"expose connection tracking. Summarise: default policies, WAN "
			"exposure, port forwards, and any rule that weakens the default "
			"posture. Cite the exact uci key for every claim.\n"
			"请以只读方式审计本路由器的防火墙配置。使用 uci_show firewall 与 "
			"uci_show dhcp,以及暴露连接跟踪的 ubus 对象。总结:默认策略、WAN 暴露面、"
			"端口转发,以及任何削弱默认姿态的规则。每条结论都要给出确切的 uci 键。",
	},
};

static int method_prompts_list(struct mcp_server *srv, json_object *id,
			       json_object *params, json_object **reply)
{
	json_object *result = json_object_new_object();
	json_object *arr = json_object_new_array();
	size_t i;

	(void)srv;
	(void)params;

	for (i = 0; i < sizeof(mcp_prompts) / sizeof(mcp_prompts[0]); i++) {
		json_object *o = json_object_new_object();

		json_object_object_add(o, "name",
				       json_object_new_string(mcp_prompts[i].name));
		json_object_object_add(o, "title",
				       json_object_new_string(mcp_prompts[i].title));
		json_object_object_add(o, "description",
				       json_object_new_string(mcp_prompts[i].description));
		json_object_array_add(arr, o);
	}

	json_object_object_add(result, "prompts", arr);
	*reply = jsonrpc_response_new(id, result);

	return 0;
}

static int method_prompts_get(struct mcp_server *srv, json_object *id,
			      json_object *params, json_object **reply)
{
	json_object *name_obj = NULL;
	json_object *result, *messages, *msg, *content;
	const struct mcp_prompt *p = NULL;
	const char *name;
	size_t i;

	(void)srv;

	if (!params || !json_object_object_get_ex(params, "name", &name_obj) ||
	    !name_obj || !json_object_is_type(name_obj, json_type_string)) {
		*reply = jsonrpc_error_new(id, JSONRPC_ERR_INVALID_PARAMS,
					   "Invalid params: 'name' is required", NULL);
		return 0;
	}

	name = json_object_get_string(name_obj);

	for (i = 0; i < sizeof(mcp_prompts) / sizeof(mcp_prompts[0]); i++) {
		if (strcmp(mcp_prompts[i].name, name) == 0) {
			p = &mcp_prompts[i];
			break;
		}
	}

	if (!p) {
		*reply = jsonrpc_error_new(id, JSONRPC_ERR_INVALID_PARAMS,
					   "Unknown prompt",
					   json_object_new_string(name));
		return 0;
	}

	result = json_object_new_object();
	json_object_object_add(result, "description",
			       json_object_new_string(p->description));

	messages = json_object_new_array();
	msg = json_object_new_object();
	content = json_object_new_object();

	json_object_object_add(msg, "role", json_object_new_string("user"));
	json_object_object_add(content, "type", json_object_new_string("text"));
	json_object_object_add(content, "text", json_object_new_string(p->text));
	json_object_object_add(msg, "content", content);
	json_object_array_add(messages, msg);

	json_object_object_add(result, "messages", messages);
	*reply = jsonrpc_response_new(id, result);

	return 0;
}

/* ------------------------------------------------------------------ */
/* Dispatch / 分发                                                     */
/* ------------------------------------------------------------------ */

struct mcp_method_entry {
	const char *name;
	int (*fn)(struct mcp_server *srv, json_object *id, json_object *params,
		  json_object **reply);
};

static const struct mcp_method_entry mcp_methods[] = {
	{ "initialize",			method_initialize },
	{ "ping",			method_ping },
	{ "prompts/get",		method_prompts_get },
	{ "prompts/list",		method_prompts_list },
	{ "resources/list",		method_resources_list },
	{ "resources/read",		method_resources_read },
	{ "resources/templates/list",	method_resources_templates },
	{ "tools/call",			method_tools_call },
	{ "tools/list",			method_tools_list },
};

static const struct mcp_method_entry *method_find(const char *name)
{
	size_t i;

	for (i = 0; i < sizeof(mcp_methods) / sizeof(mcp_methods[0]); i++) {
		if (strcmp(mcp_methods[i].name, name) == 0)
			return &mcp_methods[i];
	}

	return NULL;
}

static void handle_notification(struct mcp_server *srv, const char *method)
{
	if (strcmp(method, "notifications/initialized") == 0) {
		if (srv->session.state == MCP_SESSION_INITIALIZING) {
			srv->session.state = MCP_SESSION_READY;
			MCP_NOTE("session ready");
		}
		return;
	}

	if (strcmp(method, "notifications/cancelled") == 0) {
		/* V1 answers every request synchronously, so there is never an
		 * in-flight request to cancel. */
		MCP_DBG("ignoring notifications/cancelled (no async work in V1)");
		return;
	}

	if (strcmp(method, "notifications/roots/list_changed") == 0) {
		MCP_DBG("client roots changed");
		return;
	}

	MCP_DBG("ignoring unknown notification %s", method);
}

void mcp_server_init(struct mcp_server *srv)
{
	memset(srv, 0, sizeof(*srv));
	srv->session.state = MCP_SESSION_NEW;
	mcp_strlcpy(srv->session.protocol_version, MCP_PROTOCOL_VERSION_LATEST,
		    sizeof(srv->session.protocol_version));
}

int mcp_server_handle(struct mcp_server *srv, struct jsonrpc_msg *msg,
		      json_object **reply)
{
	const struct mcp_method_entry *entry;
	bool is_notification;

	*reply = NULL;

	switch (msg->kind) {
	case JSONRPC_MSG_REQUEST:
	case JSONRPC_MSG_NOTIFICATION:
		break;

	case JSONRPC_MSG_RESPONSE:
		/* Only expected once server-initiated requests exist (V2
		 * elicitation, V3 sampling). */
		MCP_DBG("ignoring unexpected response from client");
		return 0;

	default:
		return 0;
	}

	is_notification = (msg->kind == JSONRPC_MSG_NOTIFICATION);

	/* Notifications are fire-and-forget: never answered, never an error. */
	if (strncmp(msg->method, "notifications/", 14) == 0) {
		handle_notification(srv, msg->method);
		return 0;
	}

	if (is_notification) {
		MCP_DBG("ignoring notification-style call to %s", msg->method);
		return 0;
	}

	/*
	 * [Spec / 规范] Initialization must be the first interaction. Only ping
	 * is tolerated before it, because a liveness probe that fails the
	 * handshake tells the client nothing useful.
	 * 初始化必须是第一次交互。此前只容忍 ping,因为一个会因为未握手而失败的
	 * 探活请求对客户端毫无信息量。
	 */
	if (srv->session.state == MCP_SESSION_NEW &&
	    strcmp(msg->method, "initialize") != 0 &&
	    strcmp(msg->method, "ping") != 0) {
		*reply = jsonrpc_error_new(msg->id, JSONRPC_ERR_INVALID_REQ,
					   "Server not initialized: send \"initialize\" first",
					   NULL);
		return 0;
	}

	entry = method_find(msg->method);
	if (!entry) {
		*reply = jsonrpc_error_new(msg->id, JSONRPC_ERR_METHOD_NOT_FOUND,
					   "Method not found",
					   json_object_new_string(msg->method));
		return 0;
	}

	srv->session.requests_handled++;

	if (entry->fn(srv, msg->id, msg->params, reply) < 0) {
		if (*reply)
			json_object_put(*reply);
		*reply = jsonrpc_error_new(msg->id, JSONRPC_ERR_INTERNAL,
					   "Internal error", NULL);
	}

	return 0;
}

int mcp_server_handle_line(struct mcp_server *srv, const char *line, size_t len)
{
	struct jsonrpc_msg msg;
	enum jsonrpc_parse_result pr;
	json_object *reply = NULL;
	int rc = 0;

	pr = jsonrpc_parse(line, len, &msg);

	if (pr != JSONRPC_PARSE_OK) {
		reply = jsonrpc_error_for_parse(&msg, pr);
		jsonrpc_msg_release(&msg);

		/* EMPTY and OK produce no response at all. */
		if (!reply)
			return 0;
	} else {
		if (mcp_server_handle(srv, &msg, &reply) < 0) {
			jsonrpc_msg_release(&msg);
			return -1;
		}
		jsonrpc_msg_release(&msg);

		if (!reply)
			return 0;
	}

	if (srv->transport && srv->transport->ops->send)
		rc = srv->transport->ops->send(srv->transport, reply);

	json_object_put(reply);

	return rc;
}
