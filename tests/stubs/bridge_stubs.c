/*
 * bridge_stubs.c - development-machine stand-ins for the OpenWrt bridges
 *                  开发机上的 OpenWrt bridge 替身
 *
 * [Intent / 意图] These are NOT a ubus simulator. They return fixed, known
 * values so the protocol layer, ACL wiring and argument validation can be
 * asserted deterministically on a machine that has no ubusd and no libubus.
 * Real backend behaviour is verified only on the OpenWrt test container -- that
 * distinction is deliberately kept sharp, because a stub passing tells you
 * nothing about ubus.
 * 这些**不是** ubus 模拟器。它们返回固定已知值,好让协议层、ACL 接线与参数校验
 * 在没有 ubusd/libubus 的机器上被确定性地断言。真实后端行为只在 OpenWrt 测试
 * 容器上验证 —— 这条界线刻意划清:替身通过并不能说明 ubus 能不能用。
 */
#include <string.h>

#include <json-c/json.h>

#include "ubus_bridge.h"
#include "uci_bridge.h"

int ubus_bridge_init(void)
{
	return 0;
}

void ubus_bridge_shutdown(void)
{
}

int ubus_bridge_reconnect(void)
{
	return 0;
}

int ubus_bridge_register_mcpd(ubus_bridge_reload_fn on_reload)
{
	(void)on_reload;

	return 0;
}

int ubus_bridge_list(json_object **result, json_object **error)
{
	json_object *arr = json_object_new_array();

	(void)error;

	json_object_array_add(arr, json_object_new_string("network.interface.wan"));
	json_object_array_add(arr, json_object_new_string("network.interface.lan"));
	json_object_array_add(arr, json_object_new_string("system"));

	*result = json_object_new_object();
	json_object_object_add(*result, "objects", arr);

	return 0;
}

int ubus_bridge_describe(const char *object, json_object **result,
			 json_object **error)
{
	json_object *methods = json_object_new_object();
	json_object *status = json_object_new_object();

	(void)error;

	if (!object || !*object) {
		*error = json_object_new_string("empty object");
		return -1;
	}

	/* A single fixed object; anything else is "not found" so the error path
	 * is reachable from tests. */
	if (strcmp(object, "network.interface.wan") != 0) {
		*error = json_object_new_string("object not found");
		return -1;
	}

	json_object_object_add(status, "args", json_object_new_object());
	json_object_object_add(methods, "status", status);

	*result = json_object_new_object();
	json_object_object_add(*result, "object", json_object_new_string(object));
	/* Field name must match the real ubus_bridge_describe(): the stub exists
	 * to exercise the protocol layer, and a drifted field name would make the
	 * e2e assertions pass locally while the device behaves differently.
	 * 字段名必须与真实 ubus_bridge_describe() 一致:替身是用来驱动协议层的,
	 * 字段名漂移会让 e2e 断言在本地通过而设备上行为不同。 */
	json_object_object_add(*result, "signature", methods);

	return 0;
}

int ubus_bridge_call(const char *object, const char *method,
		     json_object *params, json_object **result,
		     json_object **error)
{
	(void)params;
	(void)error;

	if (!object || !method) {
		*error = json_object_new_string("missing object or method");
		return -1;
	}

	*result = json_object_new_object();
	json_object_object_add(*result, "object", json_object_new_string(object));
	json_object_object_add(*result, "method", json_object_new_string(method));
	json_object_object_add(*result, "up", json_object_new_boolean(1));

	return 0;
}

int uci_bridge_get(const char *key, json_object **result, json_object **error)
{
	(void)error;

	if (!key || !*key) {
		*error = json_object_new_string("empty key");
		return -1;
	}

	*result = json_object_new_object();
	json_object_object_add(*result, "key", json_object_new_string(key));
	json_object_object_add(*result, "value",
			       json_object_new_string("192.0.2.1"));
	json_object_object_add(*result, "type", json_object_new_string("option"));

	return 0;
}

int uci_bridge_show(const char *config, json_object **result,
		    json_object **error)
{
	json_object *tree = json_object_new_object();
	json_object *section = json_object_new_object();

	(void)error;

	json_object_object_add(section, "ipaddr",
			       json_object_new_string("192.0.2.1"));
	json_object_object_add(tree, "lan", section);

	*result = json_object_new_object();
	json_object_object_add(*result, "config",
			       json_object_new_string(config ? config : "(all)"));
	json_object_object_add(*result, "tree", tree);

	return 0;
}

int uci_bridge_set(const char *key, const char *value, json_object **result,
		   json_object **error)
{
	(void)value;

	*result = json_object_new_object();
	json_object_object_add(*result, "key", json_object_new_string(key));
	json_object_object_add(*result, "staged", json_object_new_boolean(1));

	return 0;
}

int uci_bridge_commit(const char *config, bool rollback, int timeout,
		      json_object **result, json_object **error)
{
	(void)error;

	*result = json_object_new_object();
	json_object_object_add(*result, "committed",
			       json_object_new_string(config ? config : "(all)"));
	if (rollback) {
		json_object_object_add(*result, "rollback_armed",
				       json_object_new_boolean(1));
		json_object_object_add(*result, "timeout_seconds",
				       json_object_new_int(timeout > 0 ? timeout : 30));
	}

	return 0;
}

int uci_bridge_apply(bool rollback, int timeout, json_object **result,
		     json_object **error)
{
	(void)error;

	*result = json_object_new_object();
	json_object_object_add(*result, "applied", json_object_new_boolean(1));
	json_object_object_add(*result, "rollback_armed",
			       json_object_new_boolean(rollback));
	json_object_object_add(*result, "timeout_seconds",
			       json_object_new_int(timeout > 0 ? timeout : 30));

	return 0;
}

int uci_bridge_confirm(json_object **result, json_object **error)
{
	(void)error;

	*result = json_object_new_object();
	json_object_object_add(*result, "confirmed", json_object_new_boolean(1));

	return 0;
}

int uci_bridge_revert(const char *config, json_object **result,
		      json_object **error)
{
	(void)error;

	*result = json_object_new_object();
	json_object_object_add(*result, "reverted",
			       json_object_new_string(config ? config : "(all)"));

	return 0;
}
