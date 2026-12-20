/*
 * mcp_rollback.c - snapshot, timer, restore / 快照、定时器、恢复
 *
 * The three moving parts, and why each is what it is:
 *   1. snapshot  -- a plain copy of /etc/config into tmpfs. tmpfs because a
 *      power loss should leave the APPLIED configuration in place (the user
 *      asked for it), not resurrect a stale snapshot from flash.
 *   2. timer     -- libubox's uloop_timeout. This is the piece that replaces
 *      the whole "wait for a server-to-client confirmation inside a
 *      single-threaded event loop" problem: there is nothing to wait for, only
 *      a deadline to be called back at.
 *   3. restore   -- copy back, then ask rpcd to reload. `reload_config` takes
 *      no arguments and needs no session, which is precisely why this path
 *      avoids the rpcd apply/session machinery entirely.
 * 三个部件各自如此的理由:快照写进 tmpfs,因为断电时应当保留**已应用**的配置
 * (那是用户要求的结果),而不是从 flash 里把过期快照复活;定时器用 libubox 的
 * uloop_timeout —— 它替代了整个"在单线程事件循环里等待服务端到客户端的确认"的
 * 难题:根本没有东西要等,只有一个到点回调的期限;恢复则是拷回再请 rpcd 重载,
 * `reload_config` 无参且不需要会话,这正是本路径完全绕开 rpcd apply/会话机制的原因。
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libubox/uloop.h>

#include "mcp_log.h"
#include "mcp_rollback.h"
#include "mcp_util.h"
#include "ubus_bridge.h"

#define CONFIG_DIR	"/etc/config"
#define SNAP_ROOT	"/tmp/mcpd-rollback"
#define SNAP_DIR	SNAP_ROOT "/config"

static struct uloop_timeout rollback_timer;
static bool armed;
/* Set once the pre-change configuration has been captured; stays set until the
 * window is confirmed or fired. 首次变更前捕获到配置后置位,直到窗口被确认或触发。 */
static bool snapshot_held;

/* Callback used both by the timer and by mcp_rollback_now(); declared here so
 * restore_config() below can stay static and ordered naturally. */
static void rollback_fire(const char *why);

/* ---------------------------------------------------------------- */
/* Filesystem helpers / 文件系统助手                                  */
/* ---------------------------------------------------------------- */

/* Copy one regular file, preserving its mode.
 * [Intent / 意图] uci config files are not all 0644 -- dropbear's, for one, is
 * 0600. Restoring with the wrong mode can widen access to a file that held a
 * secret, so the mode is read from the source rather than assumed.
 * 逐个复制普通文件并保留其权限位。uci 配置文件并非都是 0644 —— dropbear 的就是
 * 0600。用错误的权限恢复,可能把含机密的文件放宽访问,因此权限从源文件读取而非假设。 */
static int copy_file(const char *src, const char *dst)
{
	struct stat st;
	FILE *in, *out;
	char buf[4096];
	size_t n;
	int rc = 0;

	if (stat(src, &st) < 0 || !S_ISREG(st.st_mode))
		return -1;

	in = fopen(src, "r");
	if (!in)
		return -1;

	out = fopen(dst, "w");
	if (!out) {
		fclose(in);
		return -1;
	}

	while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
		if (fwrite(buf, 1, n, out) != n) {
			rc = -1;
			break;
		}
	}

	if (ferror(in))
		rc = -1;

	fclose(in);
	if (fclose(out) != 0)
		rc = -1;

	if (rc == 0)
		chmod(dst, st.st_mode & 0777);

	return rc;
}

static void remove_dir_contents(const char *dir)
{
	struct dirent *de;
	DIR *d = opendir(dir);

	if (!d)
		return;

	while ((de = readdir(d)) != NULL) {
		char *p;

		if (de->d_name[0] == '.')
			continue;

		p = mcp_path_join(dir, de->d_name);
		if (p) {
			unlink(p);
			free(p);
		}
	}

	closedir(d);
}

/* Copy every config file from `from` into `to`, creating `to` if needed. */
static int copy_config_dir(const char *from, const char *to)
{
	struct dirent *de;
	DIR *d;
	int copied = 0;

	mkdir(SNAP_ROOT, 0700);

	if (mkdir(to, 0700) < 0 && errno != EEXIST)
		return -1;

	d = opendir(from);
	if (!d)
		return -1;

	while ((de = readdir(d)) != NULL) {
		char *src, *dst;

		if (de->d_name[0] == '.')
			continue;

		src = mcp_path_join(from, de->d_name);
		dst = mcp_path_join(to, de->d_name);

		if (src && dst && copy_file(src, dst) == 0)
			copied++;

		free(src);
		free(dst);
	}

	closedir(d);

	return copied > 0 ? 0 : -1;
}

/* ---------------------------------------------------------------- */
/* Snapshot / restore / 快照与恢复                                    */
/* ---------------------------------------------------------------- */

static int snapshot_config(void)
{
	remove_dir_contents(SNAP_DIR);
	return copy_config_dir(CONFIG_DIR, SNAP_DIR);
}

static int restore_config(void)
{
	return copy_config_dir(SNAP_DIR, CONFIG_DIR);
}

/* Ask rpcd to reload the (restored) configuration. Best effort: if the reload
 * fails the files are still correct on disk, which is the part that matters
 * after a rollback.
 * 请 rpcd 重载(已恢复的)配置。尽力而为:重载失败时磁盘上的文件仍是正确的,
 * 而那才是回滚之后真正要紧的部分。 */
static void request_reload(void)
{
	json_object *res = NULL, *err = NULL;

	if (ubus_bridge_call("uci", "reload_config", NULL, &res, &err) < 0) {
		MCP_WARN("configuration restored, but reload_config failed%s%s",
			 err ? ": " : "", err ? json_object_get_string(err) : "");
		if (err)
			json_object_put(err);
	}

	if (res)
		json_object_put(res);
}

static void rollback_fire(const char *why)
{
	MCP_WARN("%s; restoring the configuration that was in place before the "
		 "first change", why);

	if (restore_config() == 0)
		request_reload();
	else
		MCP_ERR("could not restore the snapshot; the applied configuration stays in place");

	remove_dir_contents(SNAP_DIR);
	armed = false;
	snapshot_held = false;
}

static void rollback_timer_cb(struct uloop_timeout *t)
{
	(void)t;
	rollback_fire("apply window expired without confirmation");
}

/* ---------------------------------------------------------------- */
/* Public interface / 对外接口                                        */
/* ---------------------------------------------------------------- */

void mcp_rollback_init(void)
{
	rollback_timer.cb = rollback_timer_cb;
	armed = false;
	snapshot_held = false;
}

int mcp_rollback_snapshot(char *errbuf, unsigned int errlen)
{
	/* Already holding one? Then the pre-change state is already captured, and
	 * re-snapshotting would overwrite it with the modified state -- exactly the
	 * bug this split exists to prevent.
	 * 已经持有快照?那么"变更前"的状态已被捕获,重取会用修改后的状态覆盖它 ——
	 * 正是这次拆分要防的那个 bug。 */
	if (snapshot_held)
		return 0;

	if (snapshot_config() < 0) {
		if (errbuf && errlen)
			snprintf(errbuf, errlen, "cannot snapshot %s", CONFIG_DIR);
		return -1;
	}

	snapshot_held = true;
	MCP_DBG("snapshot taken before modifying %s", CONFIG_DIR);

	return 0;
}

int mcp_rollback_arm(int timeout_sec, char *errbuf, unsigned int errlen)
{
	if (armed) {
		/*
		 * [Why reuse instead of failing / 为何复用而非报错]
		 * `commit` arms the window when it persists the configuration, so
		 * the `apply` that follows must JOIN that window instead of
		 * failing with "already pending" -- otherwise the normal
		 * set -> commit -> apply -> confirm sequence would break at
		 * apply. The deadline stays the one set by the first arm: a
		 * later call cannot silently extend how long an unconfirmed
		 * change stays applied.
		 * commit 落盘时已启动窗口,随后的 apply 必须加入同一窗口而不是报
		 * "已有待回滚" —— 否则 set → commit → apply → confirm 这条正常路径
		 * 会在 apply 处断掉。期限以第一次 arm 为准:后续调用不能悄悄延长
		 * "未确认变更多久还留在设备上"。
		 */
		MCP_NOTE("rollback window already armed; %d s left until auto-revert",
			 mcp_rollback_remaining());
		return 0;
	}

	if (!snapshot_held && mcp_rollback_snapshot(errbuf, errlen) < 0)
		return -1;

	if (timeout_sec <= 0)
		timeout_sec = 30;

	uloop_timeout_set(&rollback_timer, timeout_sec * 1000);
	armed = true;

	MCP_NOTE("rollback armed: %d s to confirm, otherwise the configuration "
		 "from before the first change is restored", timeout_sec);

	return 0;
}

int mcp_rollback_confirm(void)
{
	if (!armed)
		return -1;

	uloop_timeout_cancel(&rollback_timer);
	remove_dir_contents(SNAP_DIR);
	armed = false;
	snapshot_held = false;

	MCP_NOTE("rollback cancelled; the applied configuration is kept");

	return 0;
}

bool mcp_rollback_pending(void)
{
	return armed;
}

int mcp_rollback_remaining(void)
{
	if (!armed)
		return 0;

	return (int)(uloop_timeout_remaining64(&rollback_timer) / 1000);
}

int mcp_rollback_now(void)
{
	if (!armed)
		return -1;

	uloop_timeout_cancel(&rollback_timer);
	rollback_fire("rolling back immediately");

	return 0;
}
