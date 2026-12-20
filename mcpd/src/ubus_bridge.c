/*
 * ubus_bridge.c - libubus facade / libubus 封装实现
 *
 * [Design / 设计] Uses the libubus C API directly rather than shelling out to
 * the `ubus` CLI. Two reasons: forking a process costs peak memory on a device
 * where that is the scarcest resource, and the CLI's JSON output would have to
 * be re-parsed anyway. Going through libubus also preserves blobmsg type
 * information and lets mcpd register its own object.
 * 直接用 libubus C API,不走 `ubus` 命令行。两个理由:在内存最紧张的设备上 fork
 * 进程会抬高内存峰值;而且 CLI 的 JSON 输出还得再解析一遍。走 libubus 还能保留
 * blobmsg 的类型信息,并让 mcpd 注册自己的对象。
 */
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libubox/blobmsg.h>
#include <libubox/blobmsg_json.h>
#include <libubox/uloop.h>
#include <libubus.h>

#include "mcp_log.h"
#include "ubus_bridge.h"

/*
 * Every invocation carries a timeout. mcpd is single-threaded, so one
 * unanswered call would otherwise freeze the whole event loop -- including the
 * hot-reload watch. 5 s is comfortably above any legitimate router method.
 * 每次调用都带超时。mcpd 是单线程的,一个无人应答的调用否则会冻住整个事件循环,
 * 连带热重载监听一起停摆。5 秒对任何合法路由器方法都绰绰有余。
 */
#define UBUS_CALL_TIMEOUT_MS	5000

static struct ubus_context *g_ctx;
static ubus_bridge_reload_fn g_reload_fn;

/* ------------------------------------------------------------------ */
/* Connection / 连接                                                   */
/* ------------------------------------------------------------------ */

int ubus_bridge_init(void)
{
	g_ctx = ubus_connect(NULL);
	if (!g_ctx) {
		MCP_ERR("cannot connect to ubusd (is it running?)");
		return -1;
	}

	/* Hand the ubus socket to uloop so replies are serviced by the same
	 * single-threaded event loop as everything else. */
	ubus_add_uloop(g_ctx);

	MCP_NOTE("connected to ubusd");

	return 0;
}

void ubus_bridge_shutdown(void)
{
	if (g_ctx) {
		ubus_free(g_ctx);
		g_ctx = NULL;
	}
}

int ubus_bridge_reconnect(void)
{
	/* ubusd may have restarted underneath us. Dropping and reconnecting is
	 * the only supported recovery; in-flight requests are lost, which is
	 * acceptable because every call is bounded by a timeout anyway.
	 * ubusd 可能在脚下重启过。丢弃并重连是唯一受支持的恢复方式;进行中的请求
	 * 会丢失,这可以接受,因为每个调用本来就有超时兜底。 */
	if (g_ctx) {
		ubus_free(g_ctx);
		g_ctx = NULL;
	}

	return ubus_bridge_init();
}

/* ------------------------------------------------------------------ */
/* list / describe / call                                              */
/* ------------------------------------------------------------------ */

static void list_cb(struct ubus_context *ctx, struct ubus_object_data *obj,
		    void *priv)
{
	json_object *arr = priv;

	(void)ctx;

	if (obj && obj->path)
		json_object_array_add(arr, json_object_new_string(obj->path));
}

int ubus_bridge_list(json_object **result, json_object **error)
{
	json_object *arr;
	int ret;

	if (!g_ctx) {
		*error = json_object_new_string("not connected to ubusd");
		return -1;
	}

	arr = json_object_new_array();

	/* A NULL path means "every object". */
	ret = ubus_lookup(g_ctx, NULL, list_cb, arr);
	if (ret != UBUS_STATUS_OK) {
		json_object_put(arr);
		*error = json_object_new_string(ubus_strerror(ret));
		return -1;
	}

	*result = json_object_new_object();
	json_object_object_add(*result, "objects", arr);

	return 0;
}

struct describe_ctx {
	const char *object;
	json_object *signature;
	bool found;
};

static void describe_cb(struct ubus_context *ctx, struct ubus_object_data *obj,
			void *priv)
{
	struct describe_ctx *dc = priv;
	char *text;
	json_object *parsed;

	(void)ctx;

	if (!obj || !obj->path || strcmp(obj->path, dc->object) != 0)
		return;

	dc->found = true;

	if (!obj->signature)
		return;

	/* ubus itself renders signatures this way (see the ubus CLI), so the
	 * output shape matches what an administrator already expects.
	 * ubus 自己就是这么渲染签名的(见 ubus CLI),因此输出形状与管理员已有
	 * 的预期一致。 */
	text = blobmsg_format_json(obj->signature, true);
	if (!text)
		return;

	parsed = json_tokener_parse(text);
	if (parsed)
		dc->signature = parsed;
	else
		dc->signature = json_object_new_string(text);

	free(text);
}

int ubus_bridge_describe(const char *object, json_object **result,
			 json_object **error)
{
	struct describe_ctx dc = {};

	if (!g_ctx) {
		*error = json_object_new_string("not connected to ubusd");
		return -1;
	}

	if (!object || !*object) {
		*error = json_object_new_string("empty ubus object name");
		return -1;
	}

	dc.object = object;

	if (ubus_lookup(g_ctx, object, describe_cb, &dc) != UBUS_STATUS_OK ||
	    !dc.found) {
		if (dc.signature)
			json_object_put(dc.signature);
		*error = json_object_new_string("no such ubus object");
		return -1;
	}

	*result = json_object_new_object();
	json_object_object_add(*result, "object", json_object_new_string(object));

	if (dc.signature)
		json_object_object_add(*result, "signature", dc.signature);
	else
		/* An object with no methods is legitimate (a pure event source).
		 * 没有方法的对象是合法的(纯事件源)。 */
		json_object_object_add(*result, "signature",
				       json_object_new_object());

	return 0;
}

struct call_ctx {
	json_object *result;
};

static void invoke_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct call_ctx *cc = req->priv;
	char *text;
	json_object *parsed;

	(void)type;

	if (!msg) {
		/* A method that returns nothing is a success, not an error. */
		cc->result = json_object_new_object();
		return;
	}

	text = blobmsg_format_json(msg, true);
	if (!text) {
		cc->result = json_object_new_object();
		return;
	}

	parsed = json_tokener_parse(text);
	if (parsed) {
		cc->result = parsed;
	} else {
		/* Never lose the payload just because it is not valid JSON. */
		cc->result = json_object_new_object();
		json_object_object_add(cc->result, "raw",
				       json_object_new_string(text));
	}

	free(text);
}

int ubus_bridge_call(const char *object, const char *method,
		     json_object *params, json_object **result,
		     json_object **error)
{
	struct call_ctx cc = {};
	struct blob_buf b;
	uint32_t id;
	const char *params_text = NULL;
	int ret;

	if (!g_ctx) {
		*error = json_object_new_string("not connected to ubusd");
		return -1;
	}

	if (!object || !*object || !method || !*method) {
		*error = json_object_new_string("ubus call needs an object and a method");
		return -1;
	}

	ret = ubus_lookup_id(g_ctx, object, &id);
	if (ret != UBUS_STATUS_OK) {
		*error = json_object_new_string(ubus_strerror(ret));
		return -1;
	}

	memset(&b, 0, sizeof(b));
	blob_buf_init(&b, 0);

	if (params) {
		/* json_object_to_json_string() returns a pointer into the object's
		 * own buffer; blobmsg_add_json_from_string() parses it
		 * synchronously, so the lifetime is fine -- but it must NOT be
		 * freed. */
		params_text = json_object_to_json_string(params);
		if (params_text && !blobmsg_add_json_from_string(&b, params_text)) {
			blob_buf_free(&b);
			*error = json_object_new_string(
				"arguments cannot be converted to a ubus message");
			return -1;
		}
	}

	ret = ubus_invoke(g_ctx, id, method, b.head, invoke_cb, &cc,
			  UBUS_CALL_TIMEOUT_MS);
	blob_buf_free(&b);

	if (ret != UBUS_STATUS_OK) {
		if (cc.result)
			json_object_put(cc.result);
		*error = json_object_new_string(ubus_strerror(ret));
		return -1;
	}

	if (!cc.result)
		cc.result = json_object_new_object();

	*result = cc.result;

	return 0;
}

/* ------------------------------------------------------------------ */
/* Self-registration: `ubus call mcpd reload`                          */
/* ------------------------------------------------------------------ */

static int mcpd_reload_handler(struct ubus_context *ctx, struct ubus_object *obj,
			       struct ubus_request_data *req, const char *method,
			       struct blob_attr *msg)
{
	struct blob_buf b;

	(void)obj;
	(void)method;
	(void)msg;

	MCP_NOTE("reload requested over ubus");

	if (g_reload_fn)
		g_reload_fn();

	memset(&b, 0, sizeof(b));
	blob_buf_init(&b, 0);
	ubus_send_reply(ctx, req, b.head);
	blob_buf_free(&b);

	return 0;
}

static const struct ubus_method mcpd_methods[] = {
	UBUS_METHOD_NOARG("reload", mcpd_reload_handler),
};

static struct ubus_object_type mcpd_object_type =
	UBUS_OBJECT_TYPE("mcpd", mcpd_methods);

static struct ubus_object mcpd_object = {
	.name = "mcpd",
	.type = &mcpd_object_type,
	.methods = mcpd_methods,
	.n_methods = ARRAY_SIZE(mcpd_methods),
};

int ubus_bridge_register_mcpd(ubus_bridge_reload_fn on_reload)
{
	uint32_t existing = 0;
	int ret;

	if (!g_ctx) {
		MCP_ERR("cannot register the mcpd object: not connected to ubusd");
		return -1;
	}

	/*
	 * [Diagnosis / 诊断] ubusd answers "Invalid argument" when the object path
	 * is already taken -- ubusd_create_object() treats a failed avl_insert()
	 * as a hard rejection, with no hint about why. In practice the cause is
	 * almost always a previous mcpd that did not exit cleanly. Probing first
	 * turns an inscrutable error into an actionable one.
	 * ubusd 在对象路径已被占用时回 "Invalid argument" —— ubusd_create_object()
	 * 把 avl_insert() 失败当作硬拒绝,且不给任何原因。实践中原因几乎总是上一个
	 * mcpd 没有干净退出。先探测一次,能把一条无从下手的报错变成可操作的提示。
	 */
	if (ubus_lookup_id(g_ctx, mcpd_object.name, &existing) == UBUS_STATUS_OK) {
		MCP_ERR("ubus object \"%s\" is already registered (id %u): "
			"another mcpd instance is probably still running. This "
			"instance will keep serving, but \"ubus call mcpd reload\" "
			"will reach the other one.", mcpd_object.name, existing);
		return -1;
	}

	g_reload_fn = on_reload;

	ret = ubus_add_object(g_ctx, &mcpd_object);
	if (ret != UBUS_STATUS_OK) {
		MCP_ERR("cannot register the mcpd ubus object: %s",
			ubus_strerror(ret));
		return -1;
	}

	MCP_NOTE("registered ubus object \"mcpd\" with method \"reload\"");

	return 0;
}
