/*
 * uci_bridge.h - UCI access through ubus / 经 ubus 访问 UCI
 *
 * [Ownership / 所有权] Same contract as ubus_bridge.h: success -> owned
 * *result, failure -> owned *error.
 * 所有权约定与 ubus_bridge.h 相同。
 *
 * [Dependency / 依赖] These call rpcd's `uci` ubus object, so they require rpcd
 * to be running -- the standard OpenWrt default, which LuCI also depends on.
 * 这些函数调用 rpcd 的 `uci` ubus 对象,因此要求 rpcd 在运行 —— 这是标准
 * OpenWrt 的默认状态,LuCI 同样依赖它。
 */
#ifndef MCPD_UCI_BRIDGE_H
#define MCPD_UCI_BRIDGE_H

#include <stdbool.h>

#include <json-c/json.h>

/*
 * Read one value by dotted path: "network", "network.lan",
 * "network.lan.ipaddr". Result carries "type" (config|section|option) and
 * either "value" or "values".
 * 按点分路径读取:"network"、"network.lan"、"network.lan.ipaddr"。结果带 "type"
 * (config|section|option)以及 "value" 或 "values"。
 */
int uci_bridge_get(const char *key, json_object **result, json_object **error);

/*
 * Dump one config, or every config when `config` is NULL.
 *
 * [Measured / 实测] rpcd rejects `get {}`, so the full dump lists configs first
 * and fetches them one by one (N+1 calls; config sets are small).
 * rpcd 拒绝 `get {}`,因此全量导出先列 configs 再逐个取(N+1 次调用;配置数量很少)。
 */
int uci_bridge_show(const char *config, json_object **result,
		    json_object **error);

/*
 * Write path.
 *
 * [Two-phase by construction / 天然两阶段] `set` records a delta in memory
 * only; `changes` shows it; `revert` discards it; `commit` persists it.
 * `apply {rollback, timeout}` followed by `confirm` is the OpenWrt-native
 * "confirm or roll back automatically" mechanism.
 * `set` 只在内存里记录 delta;`changes` 可查看;`revert` 丢弃;`commit` 落盘。
 * `apply {rollback, timeout}` 配合 `confirm` 就是 OpenWrt 原生的"确认,否则自动
 * 回滚"机制。
 */
int uci_bridge_set(const char *key, const char *value, json_object **result,
		   json_object **error);
/*
 * Persist staged changes to disk.
 *
 * [Window coverage / 窗口覆盖] Persisting is the first step that writes
 * /etc/config, so it opens the rollback window itself (unless rollback is
 * false). The `uci_apply` that usually follows joins that same window instead
 * of re-arming it; an unconfirmed commit is restored by the timer just like
 * an unconfirmed apply.
 * 落盘是第一步真正写 /etc/config 的操作,因此它自己开启回滚窗口(除非 rollback
 * 为假)。随后通常调用的 uci_apply 会加入同一窗口而不是重新武装;未确认的
 * commit 与未确认的 apply 一样会被定时器还原。
 */
int uci_bridge_commit(const char *config, bool rollback, int timeout,
		      json_object **result, json_object **error);

/*
 * Apply staged changes and make them live.
 *
 * [Implementation / 实现] Snapshots /etc/config into tmpfs, calls rpcd's
 * `reload_config`, and -- when rollback is true -- arms a timer that restores
 * the snapshot unless uci_bridge_confirm() follows in time. It deliberately
 * does NOT use rpcd's own apply/rollback: that path is tied to LuCI's session
 * workflow (it requires a session whose savedir already holds the delta and
 * which carries `uci apply` ACL rights), which a headless server cannot satisfy.
 * 把 /etc/config 快照到 tmpfs,调用 rpcd 的 `reload_config`,并在 rollback 为真时
 * 启动定时器 —— 除非及时 uci_bridge_confirm(),否则恢复快照。刻意**不使用** rpcd
 * 自己的 apply/rollback:那条路径绑定 LuCI 的会话工作流(要求会话的 savedir 里已有
 * delta 且持有 `uci apply` 授权),无头服务无法满足。
 */
int uci_bridge_apply(bool rollback, int timeout, json_object **result,
		     json_object **error);

/* Cancel the pending rollback: this is the "a human said yes" step. */
int uci_bridge_confirm(json_object **result, json_object **error);

/* Discard staged changes without touching what is on disk. */
int uci_bridge_revert(const char *config, json_object **result,
		      json_object **error);

#endif /* MCPD_UCI_BRIDGE_H */
