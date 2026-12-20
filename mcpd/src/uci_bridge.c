/*
 * uci_bridge.c - UCI access THROUGH ubus / 经 ubus 访问 UCI
 *
 * [Why not libuci / 为什么不用 libuci] OpenWrt's rpcd already exposes uci as a
 * ubus object, with a richer surface than a direct libuci call would give us:
 *
 *   get/state/configs  add/set/delete/rename/order
 *   changes/revert     commit
 *   apply {rollback,timeout}   confirm   rollback
 *
 * The write path is therefore natively two-phase: `set` only stages a delta in
 * memory, `changes` shows it, `revert` discards it, `commit` persists it -- and
 * `apply {rollback:true, timeout:N}` followed by `confirm` is exactly the
 * "human confirms, otherwise it rolls back by itself" mechanism. That is the
 * OpenWrt mechanism the design asks us to reuse, instead of inventing one (and
 * instead of implementing MCP elicitation, which no OpenWrt MCP project uses).
 * OpenWrt 的 rpcd 已经把 uci 作为 ubus 对象暴露出来,能力比直接调 libuci 更全:
 * 写路径天然是两阶段的 —— set 只在内存里暂存 delta,changes 可查看,revert 可丢弃,
 * commit 才落盘;而 apply{rollback:true,timeout:N} 配合 confirm 正是"人来确认,
 * 否则自己回滚"的机制。这就是设计要求的"复用 OpenWrt 机制",不必自造,更不必去
 * 实现没有哪个 OpenWrt MCP 项目在用的 MCP elicitation。
 *
 * [Cost / 代价] This depends on rpcd running. That is the standard OpenWrt
 * default -- LuCI depends on it too.
 * 代价:依赖 rpcd 运行。这是标准 OpenWrt 的默认状态,LuCI 同样依赖它。
 */
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp_log.h"
#include "mcp_rollback.h"
#include "mcp_util.h"
#include "ubus_bridge.h"
#include "uci_bridge.h"

/* The rpcd object that fronts uci. */
#define UCI_UBUS_OBJECT	"uci"

/* Longest config/section/option name we accept. UCI names are short; a longer
 * one is a malformed key, not a legitimate request.
 * 接受的 config/section/option 名长度上限。UCI 名字很短,超长即为畸形键。 */
#define UCI_NAME_MAX	128

/*
 * Split "config.section.option" into its parts. Any suffix may be absent.
 * 把 "config.section.option" 拆成三段,任一段都可以缺省。
 */
static void split_key(const char *key, char *cfg, size_t cn,
		      char *sec, size_t sn, char *opt, size_t on)
{
	const char *p1, *p2;
	size_t n;

	cfg[0] = sec[0] = opt[0] = '\0';
	if (!key || !*key)
		return;

	p1 = strchr(key, '.');
	if (!p1) {
		mcp_strlcpy(cfg, key, cn);
		return;
	}

	n = (size_t)(p1 - key);
	if (n >= cn)
		n = cn - 1;
	memcpy(cfg, key, n);
	cfg[n] = '\0';

	if (!p1[1])
		return;

	p2 = strchr(p1 + 1, '.');
	if (!p2) {
		mcp_strlcpy(sec, p1 + 1, sn);
		return;
	}

	n = (size_t)(p2 - p1 - 1);
	if (n >= sn)
		n = sn - 1;
	memcpy(sec, p1 + 1, n);
	sec[n] = '\0';

	mcp_strlcpy(opt, p2 + 1, on);
}

/* Call a method on the rpcd uci object. `params` ownership is consumed. */
static int uci_call(const char *method, json_object *params,
		    json_object **result, json_object **error)
{
	return ubus_bridge_call(UCI_UBUS_OBJECT, method, params, result, error);
}

/* ---------------------------------------------------------------- */
/* Read path / 读路径                                                */
/* ---------------------------------------------------------------- */

int uci_bridge_get(const char *key, json_object **result, json_object **error)
{
	char cfg[UCI_NAME_MAX] = "", sec[UCI_NAME_MAX] = "", opt[UCI_NAME_MAX] = "";
	json_object *params, *raw = NULL, *v = NULL;

	if (!key || !*key) {
		*error = json_object_new_string("empty uci key");
		return -1;
	}

	split_key(key, cfg, sizeof(cfg), sec, sizeof(sec), opt, sizeof(opt));

	if (!cfg[0]) {
		*error = json_object_new_string("uci key has no config part");
		return -1;
	}

	params = json_object_new_object();
	json_object_object_add(params, "config", json_object_new_string(cfg));
	if (sec[0])
		json_object_object_add(params, "section", json_object_new_string(sec));
	if (opt[0])
		json_object_object_add(params, "option", json_object_new_string(opt));

	if (uci_call("get", params, &raw, error) < 0)
		return -1;

	*result = json_object_new_object();
	json_object_object_add(*result, "key", json_object_new_string(key));

	if (opt[0]) {
		/* rpcd answers an option as {"value": X}.
		 * rpcd 对 option 的回答是 {"value": X}。 */
		json_object_object_add(*result, "type",
				       json_object_new_string("option"));

		if (raw && json_object_object_get_ex(raw, "value", &v) && v)
			json_object_object_add(*result, "value", json_object_get(v));
		else
			json_object_object_add(*result, "value",
					       json_object_new_string(""));
	} else {
		/* A section or a whole config comes back as {"values": {...}}.
		 * section 或整个 config 以 {"values": {...}} 返回。 */
		json_object_object_add(*result, "type",
				       json_object_new_string(sec[0] ? "section"
								      : "config"));
		if (raw && json_object_object_get_ex(raw, "values", &v) && v)
			json_object_object_add(*result, "values", json_object_get(v));
	}

	if (raw)
		json_object_put(raw);

	return 0;
}

int uci_bridge_show(const char *config, json_object **result,
		    json_object **error)
{
	json_object *out = json_object_new_object();

	if (config && *config) {
		json_object *params = json_object_new_object();
		json_object *raw = NULL;

		json_object_object_add(params, "config", json_object_new_string(config));

		if (uci_call("get", params, &raw, error) < 0) {
			json_object_put(out);
			return -1;
		}

		json_object_object_add(out, config, raw);
	} else {
		/*
		 * [Measured / 实测] `uci get {}` is REJECTED by rpcd (Invalid
		 * argument), so the full dump must list configs first and fetch
		 * them one by one. That is N+1 calls, but a config set is small and
		 * an operator asking for "everything" is rare.
		 * 实测:rpcd **拒绝** `uci get {}`(Invalid argument),因此全量导出必须
		 * 先列 configs 再逐个取。这是 N+1 次调用,但配置文件数量很少,且"要全部"
		 * 的请求不常见。
		 */
		json_object *list = NULL, *arr = NULL;
		size_t i, n;

		if (uci_call("configs", NULL, &list, error) < 0) {
			json_object_put(out);
			return -1;
		}

		if (list && json_object_object_get_ex(list, "configs", &arr) &&
		    json_object_is_type(arr, json_type_array)) {
			n = (size_t)json_object_array_length(arr);

			for (i = 0; i < n; i++) {
				json_object *name_obj = json_object_array_get_idx(arr, i);
				json_object *params, *raw = NULL, *err = NULL;
				const char *name;

				if (!json_object_is_type(name_obj, json_type_string))
					continue;

				name = json_object_get_string(name_obj);
				params = json_object_new_object();
				json_object_object_add(params, "config",
						       json_object_new_string(name));

				if (uci_call("get", params, &raw, &err) == 0)
					json_object_object_add(out, name, raw);
				else
					/* One unreadable config must not sink the
					 * whole dump. 单个读不到的配置不该拖垮整次导出。 */
					MCP_DBG("uci_show: skipping %s", name);

				if (err)
					json_object_put(err);
			}
		}

		if (list)
			json_object_put(list);
	}

	*result = json_object_new_object();
	json_object_object_add(*result, "configs", out);

	return 0;
}

/* ---------------------------------------------------------------- */
/* Write path / 写路径                                               */
/* ---------------------------------------------------------------- */

int uci_bridge_set(const char *key, const char *value, json_object **result,
		   json_object **error)
{
	char cfg[UCI_NAME_MAX] = "", sec[UCI_NAME_MAX] = "", opt[UCI_NAME_MAX] = "";
	json_object *params, *values, *raw = NULL;

	if (!key || !*key || !value) {
		*error = json_object_new_string("uci_set requires a key and a value");
		return -1;
	}

	split_key(key, cfg, sizeof(cfg), sec, sizeof(sec), opt, sizeof(opt));

	/* rpcd's set addresses a section by name; an anonymous section would need
	 * `type` instead. Requiring the full three-part key keeps the tool honest
	 * about which case it can serve rather than guessing.
	 * rpcd 的 set 按名字寻址节;匿名节需要改用 `type`。要求完整三段键,让工具如实
	 * 说明它能处理的情形,而不是去猜。 */
	if (!cfg[0] || !sec[0] || !opt[0]) {
		*error = json_object_new_string(
			"uci_set needs a full config.section.option key pointing at a named section");
		return -1;
	}

	/* Take the pre-change snapshot HERE, before anything is written.
	 * Idempotent, so the first write in a series is the one that counts.
	 * 在这里、在写入任何东西之前取"变更前"快照。幂等,因此一个系列里只有第一次
	 * 写入会真正取快照。 */
	if (mcp_rollback_snapshot(NULL, 0) < 0) {
		*error = json_object_new_string("cannot snapshot the configuration before modifying it");
		return -1;
	}

	values = json_object_new_object();
	json_object_object_add(values, opt, json_object_new_string(value));

	params = json_object_new_object();
	json_object_object_add(params, "config", json_object_new_string(cfg));
	json_object_object_add(params, "section", json_object_new_string(sec));
	json_object_object_add(params, "values", values);

	if (uci_call("set", params, &raw, error) < 0)
		return -1;

	if (raw)
		json_object_put(raw);

	*result = json_object_new_object();
	json_object_object_add(*result, "key", json_object_new_string(key));
	json_object_object_add(*result, "value", json_object_new_string(value));
	json_object_object_add(*result, "staged", json_object_new_boolean(true));
	json_object_object_add(*result, "note",
			       json_object_new_string("staged in memory only; "
						      "review with uci_show, then uci_commit to persist "
						      "or uci_rollback_safe to discard"));

	return 0;
}

int uci_bridge_commit(const char *config, bool rollback, int timeout,
		      json_object **result, json_object **error)
{
	json_object *params = json_object_new_object(), *raw = NULL;
	char errbuf[160] = "";
	bool armed_before = mcp_rollback_pending();
	int remaining;

	/*
	 * [Why commit arms the window / 为何 commit 也开窗口]
	 * Persisting is the first step that touches flash. Without a window an
	 * AI that stops right after `commit` leaves a durable change that is
	 * live on the next boot, with nothing to undo it. Snapshot BEFORE the
	 * commit call, because that call is what overwrites /etc/config.
	 * 落盘是第一步真正碰 flash 的操作。没有窗口时,AI 在 commit 之后一停,就留下
	 * 一个重启即生效、且没有任何机制可撤销的持久变更。快照必须在 commit 调用
	 * **之前**取,因为正是那次调用覆盖 /etc/config。
	 */
	if (rollback) {
		if (mcp_rollback_snapshot(errbuf, sizeof(errbuf)) < 0) {
			*error = json_object_new_string(errbuf[0] ? errbuf
								  : "cannot snapshot the configuration before committing");
			json_object_put(params);
			return -1;
		}
		if (mcp_rollback_arm(timeout > 0 ? timeout : 30, errbuf,
				     sizeof(errbuf)) < 0) {
			*error = json_object_new_string(errbuf[0] ? errbuf
								  : "cannot arm the rollback");
			json_object_put(params);
			return -1;
		}
	}

	if (config && *config)
		json_object_object_add(params, "config", json_object_new_string(config));

	if (uci_call("commit", params, &raw, error) < 0) {
		/*
		 * Nothing was persisted, so a window opened just now has
		 * nothing to protect: cancel it rather than letting it fire a
		 * pointless restore + reload later. A window that already
		 * existed is left alone.
		 * 什么都没落盘,所以本次刚开的窗口没有要保护的对象:取消它,免得稍后
		 * 白做一次恢复+重载。本来就存在的窗口保持不动。
		 */
		if (rollback && !armed_before)
			mcp_rollback_confirm();
		return -1;
	}

	if (raw)
		json_object_put(raw);

	*result = json_object_new_object();
	json_object_object_add(*result, "committed",
			       json_object_new_string(config && *config ? config : "(all)"));

	if (rollback) {
		remaining = mcp_rollback_remaining();
		json_object_object_add(*result, "rollback_armed",
				       json_object_new_boolean(true));
		json_object_object_add(*result, "timeout_seconds",
				       json_object_new_int(remaining > 0 ? remaining : timeout));
		json_object_object_add(*result, "note",
				       json_object_new_string("persisted, and a rollback window is armed: "
							      "if uci_confirm is not called before it expires, "
							      "mcpd restores the configuration from before the first "
							      "change and reloads it"));
	}

	return 0;
}

int uci_bridge_apply(bool rollback, int timeout, json_object **result,
		     json_object **error)
{
	json_object *raw = NULL;
	char errbuf[160] = "";

	/*
	 * [Order matters / 顺序很重要] Snapshot BEFORE making anything live. If
	 * the reload then fails we can undo it immediately rather than leaving the
	 * device half-applied with no way back.
	 * 先快照,再让任何东西生效。这样一旦重载失败,可以立刻撤销,而不是把设备留在
	 * 一个回不去的半应用状态。
	 */
	if (rollback) {
		if (mcp_rollback_arm(timeout > 0 ? timeout : 30, errbuf,
				     sizeof(errbuf)) < 0) {
			*error = json_object_new_string(errbuf[0] ? errbuf
								  : "cannot arm the rollback");
			return -1;
		}
	}

	/* `reload_config` takes no arguments and needs no session -- that is the
	 * whole reason this path sidesteps rpcd's apply/session machinery.
	 * `reload_config` 无参且不需要会话 —— 这正是本路径绕开 rpcd apply/会话机制的
	 * 全部原因。 */
	if (uci_call("reload_config", NULL, &raw, error) < 0) {
		if (rollback)
			mcp_rollback_now();	/* undo at once */
		return -1;
	}

	if (raw)
		json_object_put(raw);

	*result = json_object_new_object();
	json_object_object_add(*result, "applied", json_object_new_boolean(true));

	if (rollback) {
		*result = *result ? *result : json_object_new_object();
		json_object_object_add(*result, "rollback_armed",
				       json_object_new_boolean(true));
		json_object_object_add(*result, "timeout_seconds",
				       json_object_new_int(timeout > 0 ? timeout : 30));
		json_object_object_add(*result, "note",
				       json_object_new_string("if uci_confirm is not called before the "
							      "timeout, mcpd restores the configuration that was in "
							      "place before this call and reloads it"));
	}

	return 0;
}

int uci_bridge_confirm(json_object **result, json_object **error)
{
	if (mcp_rollback_confirm() < 0) {
		*error = json_object_new_string("nothing to confirm: no rollback is pending");
		return -1;
	}

	*result = json_object_new_object();
	json_object_object_add(*result, "confirmed", json_object_new_boolean(true));
	json_object_object_add(*result, "note",
			       json_object_new_string("the pending rollback was cancelled; the applied "
						      "configuration is kept"));

	return 0;
}

int uci_bridge_revert(const char *config, json_object **result,
		      json_object **error)
{
	json_object *params = json_object_new_object(), *raw = NULL;

	if (config && *config)
		json_object_object_add(params, "config", json_object_new_string(config));

	if (uci_call("revert", params, &raw, error) < 0)
		return -1;

	/* A reverted change cannot be rolled back to: drop the pending window so
	 * it does not fire later and restore something the operator just
	 * discarded.
	 * 已撤销的变更没有可回滚的对象:丢弃待回滚窗口,免得更晚触发并把运维刚丢弃的
	 * 东西又恢复回来。 */
	if (mcp_rollback_pending())
		mcp_rollback_confirm();

	if (raw)
		json_object_put(raw);

	*result = json_object_new_object();
	json_object_object_add(*result, "reverted",
			       json_object_new_string(config && *config ? config : "(all)"));

	return 0;
}
