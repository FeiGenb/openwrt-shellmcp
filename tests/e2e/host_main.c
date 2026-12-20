/*
 * host_main.c - development-machine server entry point
 *               开发机上的服务器入口
 *
 * [Difference from mcpd.c / 与生产入口的区别] The event loop here is a plain
 * blocking read loop: no uloop, no ubus, no inotify. Its only job is to let
 * tests/e2e/mcp_stdio_test.py drive a real stdio MCP server on a machine that
 * has no OpenWrt runtime.
 * 这里的事件循环是普通阻塞 read 循环:没有 uloop、没有 ubus、没有 inotify。
 * 它唯一的用途是让 tests/e2e/mcp_stdio_test.py 在没有 OpenWrt 运行时的机器上
 * 驱动一个真实的 stdio MCP 服务器。
 *
 * [What this does NOT prove / 它不能证明什么] The bridge backends are stubs, so
 * a green run here says nothing about ubus or uci. That verification happens
 * only on the OpenWrt test container.
 * 后端是替身,所以这里跑绿完全不能说明 ubus 或 uci 可用;那部分验证只在
 * OpenWrt 测试容器上进行。
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "acl_engine.h"
#include "hints_loader.h"
#include "mcp_log.h"
#include "mcp_protocol.h"
#include "mcp_transport.h"
#include "plugins_loader.h"

#define DEFAULT_ACL_CORE "tests/fixtures/acl/core"
#define DEFAULT_ACL_AUTO "tests/fixtures/acl/auto"
#define DEFAULT_HINTS_CORE "tests/fixtures/hints/core"
#define DEFAULT_HINTS_AUTO "tests/fixtures/hints/auto"

static int on_line(void *priv, const char *line, size_t len)
{
	return mcp_server_handle_line(priv, line, len);
}

int main(void)
{
	struct mcp_server srv;
	struct mcp_transport *t;
	struct mcp_acl_table *acl;
	struct mcp_hint_table *hints;
	struct mcp_plugin_table *plugins = NULL;
	const char *plugins_dir = getenv("MCPD_PLUGINS_DIR");
	const char *core = getenv("MCPD_ACL_CORE");
	const char *auto_dir = getenv("MCPD_ACL_AUTO");
	const char *hints_core = getenv("MCPD_HINTS_CORE");
	const char *hints_auto = getenv("MCPD_HINTS_AUTO");
	const char *level = getenv("MCPD_LOG_LEVEL");
	char err[256];

	mcp_log_open("mcpd-host", true);
	mcp_log_set_level(level ? atoi(level) : LOG_WARNING);

	acl = mcp_acl_load(core ? core : DEFAULT_ACL_CORE,
			   auto_dir ? auto_dir : DEFAULT_ACL_AUTO,
			   err, sizeof(err));
	if (!acl) {
		fprintf(stderr, "mcpd-host: ACL load failed: %s\n", err);
		return 1;
	}

	hints = mcp_hints_load(hints_core ? hints_core : DEFAULT_HINTS_CORE,
			       hints_auto ? hints_auto : DEFAULT_HINTS_AUTO,
			       err, sizeof(err));
	if (!hints) {
		fprintf(stderr, "mcpd-host: hints load failed: %s\n", err);
		mcp_acl_free(acl);
		return 1;
	}

	/* Plugin tools are opt-in here: an unset MCPD_PLUGINS_DIR means none, so
	 * the default test run sees exactly the built-in tool set.
	 * 插件工具在这里是可选的:未设 MCPD_PLUGINS_DIR 就没有,因此默认测试跑的
	 * 正是内置工具集。 */
	if (plugins_dir && *plugins_dir)
		plugins = mcp_plugins_load(plugins_dir, err, sizeof(err));

	t = mcp_transport_stdio_new();
	if (!t) {
		fprintf(stderr, "mcpd-host: cannot set up stdio transport\n");
		mcp_hints_free(hints);
		mcp_acl_free(acl);
		return 1;
	}

	mcp_server_init(&srv);
	srv.acl = acl;
	srv.hints = hints;
	srv.plugins = plugins;
	srv.transport = t;
	srv.hints_auto_dir = getenv("MCPD_HINTS_AUTO") ? hints_auto : DEFAULT_HINTS_AUTO;
	srv.acl_pending_dir = getenv("MCPD_ACL_PENDING") ? getenv("MCPD_ACL_PENDING")
							: "tests/fixtures/acl/pending";

	if (t->ops->start(t, on_line, &srv) < 0) {
		mcp_transport_free(t);
		mcp_plugins_free(plugins);
		mcp_hints_free(hints);
		mcp_acl_free(acl);
		return 1;
	}

	for (;;) {
		char buf[8192];
		ssize_t n = read(mcp_stdio_input_fd(t), buf, sizeof(buf));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;	/* client closed stdin: normal shutdown */

		if (mcp_stdio_feed(t, buf, (size_t)n) != 0)
			break;
	}

	mcp_transport_free(t);
	mcp_hints_free(hints);
	mcp_acl_free(acl);
	mcp_log_close();

	return 0;
}
