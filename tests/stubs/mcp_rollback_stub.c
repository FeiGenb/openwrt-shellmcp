/*
 * mcp_rollback_stub.c - host stand-in for the rollback module
 *
 * [Intent / 意图] mcp_rollback.c needs libubox's uloop, so it is device-only.
 * The host build still has to link uci_bridge.c, hence this minimal stand-in:
 * it records the armed state so the protocol/tool tests can assert that apply
 * arms a window and confirm cancels it -- without pretending to snapshot
 * anything.
 * mcp_rollback.c 需要 libubox 的 uloop,因此只在设备上构建。宿主构建仍要链接
 * uci_bridge.c,故有此最小替身:它记录"已武装"状态,让协议/工具测试能断言
 * apply 会开启窗口、confirm 会取消它 —— 但不假装自己真的做了快照。
 */
#include <string.h>

#include <stdio.h>

#include "mcp_rollback.h"

static int stub_armed_secs;
static int stub_snapshot_held;

void mcp_rollback_init(void)
{
	stub_armed_secs = 0;
	stub_snapshot_held = 0;
}

int mcp_rollback_snapshot(char *errbuf, unsigned int errlen)
{
	(void)errbuf;
	(void)errlen;

	stub_snapshot_held = 1;

	return 0;
}

int mcp_rollback_arm(int timeout_sec, char *errbuf, unsigned int errlen)
{
	(void)errbuf;
	(void)errlen;

	stub_snapshot_held = 1;

	/* Mirror the real module: an armed window is joined, not restarted.
	 * 与真实模块保持一致:已武装的窗口被加入,而不是重启或报错。 */
	if (stub_armed_secs)
		return 0;

	stub_armed_secs = timeout_sec > 0 ? timeout_sec : 30;

	return 0;
}

int mcp_rollback_confirm(void)
{
	if (!stub_armed_secs)
		return -1;

	stub_armed_secs = 0;
	stub_snapshot_held = 0;

	return 0;
}

bool mcp_rollback_pending(void)
{
	return stub_armed_secs != 0;
}

int mcp_rollback_remaining(void)
{
	return stub_armed_secs;
}

int mcp_rollback_now(void)
{
	if (!stub_armed_secs)
		return -1;

	stub_armed_secs = 0;

	return 0;
}
