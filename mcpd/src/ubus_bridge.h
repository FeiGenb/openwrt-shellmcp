/*
 * ubus_bridge.h - libubus facade / libubus 封装接口
 *
 * [Design / 设计] Every function returns 0 on success and -1 on failure, and
 * reports failures as a JSON object so the upper layer never has to know about
 * libubus error codes or blobmsg layouts.
 * 所有函数成功返回 0、失败返回 -1,失败信息以 JSON 对象给出,上层完全不需要
 * 了解 libubus 的错误码或 blobmsg 的内存布局。
 *
 * [Ownership / 所有权] On success *result is an owned reference; on failure
 * *error (if set) is an owned reference. The caller releases both.
 * 成功时 *result 为拥有引用;失败时 *error(若非空)为拥有引用。调用者负责释放。
 */
#ifndef MCPD_UBUS_BRIDGE_H
#define MCPD_UBUS_BRIDGE_H

#include <json-c/json.h>

/*
 * 连接 ubusd 并把它挂到 uloop 上。必须在 uloop_init() 之后、
 * ubus 相关调用之前执行。
 */
int ubus_bridge_init(void);
void ubus_bridge_shutdown(void);

/* 连接是否仍然有效(ubusd 重启后需要重连)。 */
int ubus_bridge_reconnect(void);

/*
 * ubus list -- enumerate every registered object.
 * Result: {"objects": ["network.interface.wan", ...]}
 * 枚举所有已注册对象。结果:{"objects": [...]}
 */
int ubus_bridge_list(json_object **result, json_object **error);

/*
 * ubus -v list <object> -- method signatures of one object.
 * Result: {"object": "...", "methods": {"name": {"args": {...}}}}
 * 获取单个对象的方法签名。
 */
int ubus_bridge_describe(const char *object, json_object **result,
			 json_object **error);

/*
 * ubus call <object> <method> <params>
 * Result is the raw JSON returned by the object.
 * params may be NULL (no arguments).
 * [Constraint / 约束] The call always carries a timeout: one blocking call
 * must never be able to freeze the whole uloop event loop forever.
 * 调用方法,结果即对象返回的原始 JSON;params 可为 NULL。调用永远带超时 ——
 * 单次阻塞调用绝不能把整个 uloop 事件循环永久冻住。
 */
int ubus_bridge_call(const char *object, const char *method,
		     json_object *params, json_object **result,
		     json_object **error);

/*
 * Register mcpd's own ubus object, providing `ubus call mcpd reload`.
 * [Intent / 意图] OpenWrt package postinst/prerm hooks call this to implement
 * "installing registers, removing unregisters" without ever restarting mcpd.
 * 注册 mcpd 自己的 ubus 对象,提供 `ubus call mcpd reload`。OpenWrt 包的
 * postinst/prerm 钩子调用它来实现"安装即注册、卸载即移除",且永不重启 mcpd。
 *
 * The callback is invoked from the ubus handler, i.e. on the uloop thread --
 * so it must not block and must not assume any locking.
 * 回调在 ubus 处理函数里、也就是 uloop 线程上执行,因此不得阻塞,也不需要任何锁。
 */
typedef void (*ubus_bridge_reload_fn)(void);

int ubus_bridge_register_mcpd(ubus_bridge_reload_fn on_reload);

#endif /* MCPD_UBUS_BRIDGE_H */
