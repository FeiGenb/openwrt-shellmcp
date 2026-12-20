/*
 * mcp_reload.h - hot configuration reload / 配置热重载
 *
 * [Hard requirement / 硬性需求] Adding, removing or editing any file under
 * hints/ or acl/ must NEVER require restarting mcpd. Every mechanism here
 * exists to serve that: inotify for immediacy, a debounce so one editor save
 * does not cause five reloads, SIGHUP as a mechanism that always works, and a
 * polling fallback for devices where inotify watches are exhausted.
 * 增删改 hints/ 或 acl/ 下的任何文件,**绝不能**需要重启 mcpd。这里每个机制
 * 都为此服务:inotify 保证即时,去抖让一次编辑器保存不会引发五次重载,SIGHUP
 * 是永远可用的手段,轮询兜底则应对 inotify watch 耗尽的设备。
 */
#ifndef MCPD_MCP_RELOAD_H
#define MCPD_MCP_RELOAD_H

#include <stdbool.h>

struct mcp_reload;

struct mcp_reload_paths {
	const char *hints_core;
	const char *hints_auto;
	const char *acl_core;
	const char *acl_auto;
	/* Plugin tool declarations (optional; NULL means none).
	 * 插件工具声明(可选;NULL 表示没有)。 */
	const char *plugins;
};

/* Called on the uloop thread when a reload is due. Must load the new tables and
 * swap them in; returning without swapping keeps the previous configuration.
 * 重载到期时在 uloop 线程上调用。实现应加载新表并换上;不换就等于保留旧配置。 */
typedef void (*mcp_reload_fn)(void *priv);

/*
 * Start watching. Returns NULL only on a fatal allocation/setup error.
 *
 * [Degradation / 降级] If inotify cannot be set up, the object is still
 * returned and polling takes over; SIGHUP is registered separately by the
 * caller and works regardless.
 * 若 inotify 无法建立,仍然返回对象并转为轮询;SIGHUP 由调用方单独注册,任何
 * 情况下都可用。
 */
struct mcp_reload *mcp_reload_start(const struct mcp_reload_paths *paths,
				    mcp_reload_fn on_change, void *priv);

void mcp_reload_stop(struct mcp_reload *r);

/* Force a reload (SIGHUP handler, `ubus call mcpd reload`, package hooks). */
void mcp_reload_trigger(struct mcp_reload *r);

/* True when inotify is active; false means the polling fallback is in use. */
bool mcp_reload_uses_inotify(const struct mcp_reload *r);

#endif /* MCPD_MCP_RELOAD_H */
