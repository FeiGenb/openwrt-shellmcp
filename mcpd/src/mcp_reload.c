/*
 * mcp_reload.c - inotify watch, debounce, polling fallback /
 *                inotify 监听、去抖与轮询兜底
 *
 * Depends on libubox (uloop) for the event loop integration; the loading logic
 * it triggers lives in the callers (mcpd.c), which keeps this file about
 * *when* to reload and never about *what* to reload.
 * 依赖 libubox(uloop)做事件循环集成;它触发的加载逻辑在调用方(mcpd.c)里,
 * 因此本文件只关心**何时**重载,从不关心**重载什么**。
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libubox/uloop.h>

#include "mcp_log.h"
#include "mcp_reload.h"
#include "mcp_util.h"

/*
 * Editors emit several events per save (create + modify + close_write, or
 * write-temp + rename). Without a debounce a single edit costs 3-5 full
 * reloads, each re-parsing every hint file. 200 ms is below human perception
 * and above the burst window.
 * 编辑器一次保存会产生多个事件(创建 + 修改 + close_write,或写临时文件 + 改名)。
 * 不去抖的话一次编辑就要付出 3~5 次全量重载,每次都重解析所有 hint 文件。
 * 200ms 低于人的感知阈值,又高于事件突发的窗口。
 */
#define RELOAD_DEBOUNCE_MS	200

/* Polling fallback interval. Deliberately slow: it is a safety net, and every
 * tick hashes every config file. */
#define RELOAD_POLL_MS		3000

#define WATCH_MASK	(IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_TO | \
			 IN_MOVED_FROM | IN_CLOSE_WRITE | IN_DELETE_SELF | \
			 IN_MOVE_SELF)

/* Rule libraries live in subdirectories (acl/auto/<lib>/). inotify is not
 * recursive, so each existing library directory gets its own watch and the
 * set is refreshed whenever the base directories change.
 * 规则库位于子目录(acl/auto/<库名>/)里。inotify 不会递归,所以每个已存在的
 * 规则库目录都要单独监听,并在基础目录变化时刷新这个集合。 */
#define RELOAD_MAX_SUB_WATCHES	32
#define RELOAD_SUBDIR_MAX_DEPTH	2

struct mcp_reload {
	struct mcp_reload_paths paths;
	mcp_reload_fn on_change;
	void *priv;

	int inotify_fd;			/* -1 when unavailable */
	int wd_hints_core, wd_hints_auto, wd_acl_core, wd_acl_auto;
	int sub_wd[RELOAD_MAX_SUB_WATCHES];
	unsigned int sub_wd_count;

	struct uloop_fd fd;
	struct uloop_timeout debounce;	/* coalesces event bursts */
	struct uloop_timeout poll;	/* fallback when inotify is absent */
	unsigned int last_signature;

	bool inotify_active;
	bool stopped;
};

/* ------------------------------------------------------------------ */
/* Debounce / 去抖                                                     */
/* ------------------------------------------------------------------ */

static void fire(struct mcp_reload *r, const char *why)
{
	if (r->on_change) {
		MCP_DBG("reload triggered by %s", why);
		r->on_change(r->priv);
	}
}

static void debounce_cb(struct uloop_timeout *t)
{
	struct mcp_reload *r = container_of(t, struct mcp_reload, debounce);

	fire(r, "directory change");
}

static void schedule_reload(struct mcp_reload *r)
{
	/* Restarting the timer on every event pushes the deadline out, so a
	 * burst of events collapses into exactly one reload.
	 * 每个事件都重置定时器等于把截止时间往后推,于是一串事件塌缩成恰好一次重载。 */
	uloop_timeout_set(&r->debounce, RELOAD_DEBOUNCE_MS);
}

/* ------------------------------------------------------------------ */
/* inotify / 事件监听                                                  */
/* ------------------------------------------------------------------ */

static void refresh_sub_watches(struct mcp_reload *r);

static void inotify_cb(struct uloop_fd *u, unsigned int events)
{
	struct mcp_reload *r = container_of(u, struct mcp_reload, fd);
	char buf[4096];
	bool relevant = false;

	(void)events;

	for (;;) {
		ssize_t n = read(u->fd, buf, sizeof(buf));
		size_t off = 0;

		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				break;
			MCP_ERR("inotify read failed: %s", strerror(errno));
			break;
		}
		if (n == 0)
			break;

		while (off + sizeof(struct inotify_event) <= (size_t)n) {
			struct inotify_event *ev =
				(struct inotify_event *)(buf + off);

			if (ev->mask & WATCH_MASK)
				relevant = true;

			off += sizeof(struct inotify_event) + ev->len;
		}

		/* Short read means the queue is drained. */
		if ((size_t)n < sizeof(buf))
			break;
	}

	if (relevant) {
		/* A base directory event may have added a library directory; the
		 * new subdirectory has to be watched from now on.
		 * 基础目录的事件可能新增了规则库目录;新子目录从现在起也要被监听。 */
		refresh_sub_watches(r);
		schedule_reload(r);
	}
}

static int add_watch(struct mcp_reload *r, const char *dir)
{
	int wd;

	if (!dir || !mcp_dir_exists(dir)) {
		/* A missing auto directory is normal on a fresh install. */
		MCP_DBG("not watching %s (absent)", dir ? dir : "(null)");
		return -1;
	}

	wd = inotify_add_watch(r->inotify_fd, dir, WATCH_MASK);
	if (wd < 0)
		MCP_WARN("cannot watch %s: %s", dir, strerror(errno));

	return wd;
}

/*
 * [Why explicit sub-directory watches / 为何要单独监听子目录] The loader reads
 * up to two levels below each watched directory (rule libraries). inotify does
 * not recurse, so without these watches editing a file inside a library would
 * never produce an event and hot reload would silently stop applying to it.
 * 加载器会读到每个被监听目录的两层子目录(规则库)。inotify 不会递归,所以没有
 * 这些监听时,编辑规则库目录里的文件永远不会产生事件,热重载对该目录就会悄悄
 * 失效。
 */
static void refresh_sub_watches(struct mcp_reload *r)
{
	const char *dirs[4];
	int i;

	r->sub_wd_count = 0;
	if (r->inotify_fd < 0)
		return;

	dirs[0] = r->paths.hints_core;
	dirs[1] = r->paths.hints_auto;
	dirs[2] = r->paths.acl_core;
	dirs[3] = r->paths.acl_auto;

	for (i = 0; i < 4; i++) {
		struct dirent *de;
		DIR *d;

		if (!dirs[i])
			continue;
		d = opendir(dirs[i]);
		if (!d)
			continue;

		while ((de = readdir(d)) != NULL) {
			char *path;
			struct stat st;
			int wd;

			if (de->d_name[0] == '.')
				continue;
			path = mcp_path_join(dirs[i], de->d_name);
			if (!path)
				continue;
			if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
				wd = inotify_add_watch(r->inotify_fd, path,
						       WATCH_MASK);
				if (wd >= 0 &&
				    r->sub_wd_count < RELOAD_MAX_SUB_WATCHES)
					r->sub_wd[r->sub_wd_count++] = wd;
			}
			free(path);
		}
		closedir(d);
	}
}

/* ------------------------------------------------------------------ */
/* Polling fallback / 轮询兜底                                          */
/* ------------------------------------------------------------------ */

static unsigned int hash_mix(unsigned int h, const char *s, long v)
{
	while (*s)
		h = h * 33u + (unsigned char)*s++;

	h = h * 33u + (unsigned int)v;

	return h;
}

/*
 * Cheap fingerprint of everything that can affect the configuration.
 * [Intent / 意图] The polling fallback runs on a timer; without a fingerprint it
 * would re-parse every file every 3 s on a device where that actually costs
 * something. Comparing fingerprints means a reload happens only on real change.
 * 轮询兜底跑在定时器上;没有指纹的话,它会在真正有代价的设备上每 3 秒重新解析
 * 所有文件。比较指纹意味着只有真正变化时才重载。
 */
static void hash_dir_tree(unsigned int *h, const char *dir, int depth)
{
	struct stat st;
	struct dirent *de;
	DIR *d;

	*h = hash_mix(*h, dir, 0);
	if (stat(dir, &st) == 0)
		*h = hash_mix(*h, "dir", (long)st.st_mtime);

	d = opendir(dir);
	if (!d)
		return;

	while ((de = readdir(d)) != NULL) {
		struct stat fs;
		char *path;

		if (de->d_name[0] == '.')
			continue;

		path = mcp_path_join(dir, de->d_name);
		if (!path)
			continue;

		if (stat(path, &fs) == 0) {
			*h = hash_mix(*h, de->d_name,
				      (long)fs.st_mtime ^ (long)fs.st_size);
			/* Rule-library subdirectories hold files too; without
			 * descending, an edit inside one would never change the
			 * fingerprint.
			 * 规则库子目录里也有文件;不下钻的话,里面的编辑永远不会改变
			 * 指纹。 */
			if (S_ISDIR(fs.st_mode) &&
			    depth < RELOAD_SUBDIR_MAX_DEPTH)
				hash_dir_tree(h, path, depth + 1);
		}

		free(path);
	}

	closedir(d);
}

static unsigned int config_signature(const struct mcp_reload_paths *p)
{
	const char *dirs[4];
	unsigned int h = 5381u;
	int i;

	dirs[0] = p->hints_core;
	dirs[1] = p->hints_auto;
	dirs[2] = p->acl_core;
	dirs[3] = p->acl_auto;

	for (i = 0; i < 4; i++) {
		if (dirs[i])
			hash_dir_tree(&h, dirs[i], 0);
	}

	return h;
}

static void poll_cb(struct uloop_timeout *t)
{
	struct mcp_reload *r = container_of(t, struct mcp_reload, poll);
	unsigned int sig = config_signature(&r->paths);

	if (sig != r->last_signature) {
		r->last_signature = sig;
		fire(r, "polling");
	}

	uloop_timeout_set(t, RELOAD_POLL_MS);
}

/* ------------------------------------------------------------------ */
/* Lifecycle / 生命周期                                                */
/* ------------------------------------------------------------------ */

struct mcp_reload *mcp_reload_start(const struct mcp_reload_paths *paths,
				    mcp_reload_fn on_change, void *priv)
{
	struct mcp_reload *r;

	if (!paths)
		return NULL;

	r = calloc(1, sizeof(*r));
	if (!r)
		return NULL;

	r->paths = *paths;
	r->on_change = on_change;
	r->priv = priv;
	r->inotify_fd = -1;
	r->wd_hints_core = r->wd_hints_auto = -1;
	r->wd_acl_core = r->wd_acl_auto = -1;

	r->debounce.cb = debounce_cb;
	r->poll.cb = poll_cb;

	/*
	 * inotify is preferred but never required. Embedded devices can exhaust
	 * the per-user watch limit (fs.inotify.max_user_watches), and a router
	 * with many packages installed is exactly where that happens.
	 * inotify 优先但绝非必需。嵌入式设备可能耗尽每用户 watch 上限
	 * (fs.inotify.max_user_watches),而装了很多包的路由器正是会撞上它的场景。
	 */
	r->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (r->inotify_fd < 0) {
		MCP_WARN("inotify unavailable (%s); falling back to polling every %d ms",
			 strerror(errno), RELOAD_POLL_MS);
	} else {
		r->wd_hints_core = add_watch(r, paths->hints_core);
		r->wd_hints_auto = add_watch(r, paths->hints_auto);
		r->wd_acl_core = add_watch(r, paths->acl_core);
		r->wd_acl_auto = add_watch(r, paths->acl_auto);
		/* Rule-library subdirectories that already exist at start-up
		 * need their own watches right away.
		 * 启动时已存在的规则库子目录需要立即建立各自的监听。 */
		refresh_sub_watches(r);

		if (r->wd_hints_core < 0 && r->wd_hints_auto < 0 &&
		    r->wd_acl_core < 0 && r->wd_acl_auto < 0) {
			/* Not one watch could be installed; polling is the only
			 * way changes will ever be noticed. */
			MCP_WARN("no directory could be watched; using polling only");
			close(r->inotify_fd);
			r->inotify_fd = -1;
		}
	}

	if (r->inotify_fd >= 0) {
		r->fd.fd = r->inotify_fd;
		r->fd.cb = inotify_cb;
		/* Same reason as the stdin fd in mcpd.c: without ULOOP_ERROR_CB a
		 * transient error would make libubox silently delete the watch fd,
		 * and hot reload would stop working with no message at all -- the
		 * worst possible failure mode for a feature whose whole point is
		 * "it just picks up your change".
		 * 与 mcpd.c 的 stdin fd 同理:没有 ULOOP_ERROR_CB 时,一次瞬时错误会让
		 * libubox 静默删除监听 fd,热重载就此失灵且毫无日志 —— 对一个卖点就是
		 * "改完自动生效"的功能来说,这是最糟的失败方式。 */
		uloop_fd_add(&r->fd, ULOOP_READ | ULOOP_ERROR_CB);
		r->inotify_active = true;
		/* Log every watch descriptor: "inotify works" and "all four
		 * directories are actually watched" are different claims, and only
		 * the wd values tell them apart. A negative value here means that
		 * one directory silently fell back to nothing.
		 * 逐个打印 watch 描述符:"inotify 可用"与"四个目录都真的被监听"是两回事,
		 * 只有 wd 值能区分。负值意味着该目录悄悄失去了监听。 */
		MCP_NOTE("watching via inotify: hints/core=%d hints/auto=%d "
			 "acl/core=%d acl/auto=%d libraries=%u",
			 r->wd_hints_core, r->wd_hints_auto, r->wd_acl_core,
			 r->wd_acl_auto, r->sub_wd_count);
	} else {
		r->inotify_active = false;
		r->last_signature = config_signature(&r->paths);
		uloop_timeout_set(&r->poll, RELOAD_POLL_MS);
		MCP_NOTE("watching hints/ and acl/ by polling (SIGHUP still works)");
	}

	return r;
}

void mcp_reload_trigger(struct mcp_reload *r)
{
	if (!r || r->stopped)
		return;

	/* Routed through the same debounce as inotify events so that a burst of
	 * `ubus call mcpd reload` from package hooks collapses into one reload.
	 * 与 inotify 事件走同一个去抖,使包钩子连发多次 `ubus call mcpd reload`
	 * 时也塌缩成一次重载。 */
	schedule_reload(r);
}

void mcp_reload_stop(struct mcp_reload *r)
{
	if (!r)
		return;

	r->stopped = true;

	if (r->inotify_active)
		uloop_fd_delete(&r->fd);

	uloop_timeout_cancel(&r->debounce);
	uloop_timeout_cancel(&r->poll);

	if (r->inotify_fd >= 0)
		close(r->inotify_fd);

	free(r);
}

bool mcp_reload_uses_inotify(const struct mcp_reload *r)
{
	return r && r->inotify_active;
}
