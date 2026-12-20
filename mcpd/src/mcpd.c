/*
 * mcpd.c - production entry point / 生产入口
 *
 * [Process model / 进程模型] Single-threaded uloop event loop, exactly like
 * ubusd, rpcd and netifd. stdin, inotify and the ubus socket are all just fds
 * on the same epoll set, which is why nothing in this program needs a lock.
 * 单线程 uloop 事件循环,与 ubusd、rpcd、netifd 完全一致。stdin、inotify 与
 * ubus socket 都只是同一个 epoll 上的 fd —— 这也是本程序处处不需要锁的原因。
 *
 * [Hard invariant / 硬性不变量] stdout carries JSON-RPC and nothing else. That
 * is enforced structurally by mcp_transport_stdio_new(), not by discipline.
 * stdout 只承载 JSON-RPC,别无他物。这由 mcp_transport_stdio_new() 在结构上
 * 保证,而不是靠自觉。
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <libubox/uloop.h>

#include "acl_engine.h"
#include "hints_loader.h"
#include "mcp_approval.h"
#include "mcp_log.h"
#include "mcp_protocol.h"
#include "mcp_reload.h"
#include "plugins_loader.h"
#include "mcp_rollback.h"
#include "mcp_transport.h"
#include "ubus_bridge.h"

/* Installation paths; overridable at build time for non-standard layouts. */
#ifndef MCPD_HINTS_CORE
#define MCPD_HINTS_CORE "/usr/share/mcp/hints/core"
#endif
#ifndef MCPD_HINTS_AUTO
#define MCPD_HINTS_AUTO "/usr/share/mcp/hints/auto"
#endif
#ifndef MCPD_ACL_CORE
#define MCPD_ACL_CORE "/usr/share/mcp/acl/core"
#endif
#ifndef MCPD_ACL_AUTO
#define MCPD_ACL_AUTO "/usr/share/mcp/acl/auto"
#endif
#ifndef MCPD_ACL_PENDING
#define MCPD_ACL_PENDING "/usr/share/mcp/acl/pending"
#endif

/* Plugin tool declarations (form A). A package ships these; mcpd loads them
 * on reload, so installing/removing one takes effect without a restart.
 * 插件工具声明(形态 A)。包自带这些文件;mcpd 在重载时加载,因此安装/卸载
 * 一个插件无需重启即可生效。 */
#ifndef MCPD_PLUGINS_DIR
#define MCPD_PLUGINS_DIR "/usr/share/mcp/plugins"
#endif

#define STDIN_READ_CHUNK	8192

struct mcpd_state {
	struct mcp_server srv;
	struct mcp_transport *transport;
	struct mcp_reload *reload;
	struct mcp_reload_paths paths;
	struct uloop_fd stdin_fd;
	struct uloop_signal sig_hup;
	struct uloop_signal sig_term;
	bool ubus_up;
};

static struct mcpd_state g;

static unsigned int acl_rule_count(const struct mcp_acl_table *t)
{
	unsigned int n = 0;
	int i;

	if (!t)
		return 0;

	for (i = 0; i < MCP_ACL_LAYER_COUNT; i++)
		n += t->counts[i];

	return n;
}

/*
 * Load both tables and swap them in.
 *
 * [Atomicity / 原子性] The new tables are built to completion before either
 * pointer moves, and only then are the old ones freed. Because the event loop is
 * single-threaded there is no reader mid-request, so a plain assignment is a
 * genuine atomic swap; a failure at any point leaves the previous configuration
 * fully intact and serving.
 * 两张新表都完整构造好之后才动指针,再之后才释放旧表。因为事件循环是单线程的,
 * 不存在"读到一半"的读者,所以普通赋值就是真正的原子换代;任何一步失败都让原
 * 配置完好无损地继续服务。
 */
static void config_reload(void *priv)
{
	struct mcpd_state *st = priv;
	struct mcp_acl_table *acl, *old_acl;
	struct mcp_hint_table *hints, *old_hints;
	struct mcp_plugin_table *plugins, *old_plugins;
	char err[256] = "";

	acl = mcp_acl_load(st->paths.acl_core, st->paths.acl_auto, err, sizeof(err));
	if (!acl) {
		MCP_ERR("reload aborted, ACL load failed (%s); previous configuration kept",
			err[0] ? err : "unknown error");
		return;
	}

	hints = mcp_hints_load(st->paths.hints_core, st->paths.hints_auto, err,
			       sizeof(err));
	if (!hints) {
		MCP_ERR("reload aborted, hints load failed (%s); previous configuration kept",
			err[0] ? err : "unknown error");
		mcp_acl_free(acl);
		return;
	}

	plugins = mcp_plugins_load(st->paths.plugins, err, sizeof(err));

	old_acl = st->srv.acl;
	old_hints = st->srv.hints;

	st->srv.acl = acl;
	st->srv.hints = hints;

	mcp_acl_free(old_acl);
	mcp_hints_free(old_hints);

	if (plugins) {
		old_plugins = st->srv.plugins;
		st->srv.plugins = plugins;
		mcp_plugins_free(old_plugins);
	}

	/* Tool descriptions may be decorated from hints, so their cache is stale
	 * the moment hints change. */
	mcp_tools_invalidate_cache();

	MCP_NOTE("configuration loaded: %u ACL rule(s), %u hinted object(s)",
		 acl_rule_count(acl), hints->objects);
}

static int on_line(void *priv, const char *line, size_t len)
{
	return mcp_server_handle_line(priv, line, len);
}

static void stdin_cb(struct uloop_fd *u, unsigned int events)
{
	char buf[STDIN_READ_CHUNK];
	ssize_t n;

	(void)events;

	n = read(u->fd, buf, sizeof(buf));
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return;
		MCP_ERR("stdin read failed: %s", strerror(errno));
		uloop_end();
		return;
	}

	if (n == 0) {
		/* The client closed the pipe: a clean, expected shutdown. */
		MCP_NOTE("stdin closed by the client; exiting");
		uloop_end();
		return;
	}

	if (g.transport && mcp_stdio_feed(g.transport, buf, (size_t)n) != 0)
		uloop_end();
}

static void sig_hup_cb(struct uloop_signal *s)
{
	(void)s;
	MCP_NOTE("SIGHUP received; reloading configuration");
	mcp_reload_trigger(g.reload);
}

static void sig_term_cb(struct uloop_signal *s)
{
	(void)s;
	MCP_NOTE("terminating on signal");
	uloop_end();
}

static void ubus_reload_cb(void)
{
	mcp_reload_trigger(g.reload);
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"\n"
		"An MCP server exposing OpenWrt's ubus and uci facilities over stdio.\n"
		"\n"
		"Options:\n"
		"  -f, --foreground   also log to stderr (default when not started by procd)\n"
		"  -v, --verbose      log at debug level\n"
		"      --check-acl DIR  dry-run: parse DIR as an auto rule library and\n"
		"                       print the rules it would contribute, then exit\n"
		"      --check-hints DIR  dry-run: parse DIR as hint files, print what\n"
		"                         they contribute, then exit\n"
		"      --approvals      list human-approval requests waiting in the queue\n"
		"      --approve ID     approve one request (valid for %d s, one-shot)\n"
		"      --deny ID        discard one approval request\n"
		"  -h, --help         show this help\n"
		"\n"
		"Environment overrides (mainly for testing):\n"
		"  MCPD_HINTS_CORE=%s\n"
		"  MCPD_HINTS_AUTO=%s\n"
		"  MCPD_ACL_CORE=%s\n"
		"  MCPD_ACL_AUTO=%s\n",
		argv0, MCP_APPROVAL_TTL_DEFAULT, MCPD_HINTS_CORE,
		MCPD_HINTS_AUTO, MCPD_ACL_CORE, MCPD_ACL_AUTO);
	fprintf(stderr, "  MCPD_ACL_PENDING=%s\n", MCPD_ACL_PENDING);
}

static const char *env_or(const char *name, const char *fallback)
{
	const char *v = getenv(name);

	return (v && *v) ? v : fallback;
}

static void set_nonblocking(int fd)
{
	int flags = fcntl(fd, F_GETFL, 0);

	if (flags >= 0)
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static bool rule_identical_in(const struct mcp_acl_table *t,
			      const struct mcp_acl_rule *r)
{
	int l;

	for (l = 0; l < MCP_ACL_LAYER_COUNT; l++) {
		const struct mcp_acl_rule *q;

		for (q = t->layers[l]; q; q = q->next) {
			if (q->access == r->access && q->confirm == r->confirm &&
			    !strcmp(q->object_pat, r->object_pat) &&
			    !strcmp(q->method_pat, r->method_pat))
				return true;
		}
	}

	return false;
}

/*
 * [Why a dry-run check exists / 为何要有干跑校验] Importing a rule library is a
 * human decision, and what a human cannot do by eye is parse a file the same way
 * mcpd will. This mode reuses the real loader: it prints every rule in its final
 * layer and counts malformed lines, so "what I reviewed" and "what will run"
 * cannot diverge. It touches neither stdin(stdout JSON-RPC) nor ubus.
 * 导入规则库是人的决定,而人眼最做不到的就是"像 mcpd 那样解析这个文件"。本模式
 * 直接复用真正的加载器:按最终层打印每条规则并统计格式错误行,让"我复核的"与
 * "将要生效的"不可能不是同一份。它不碰 stdout 的 JSON-RPC 通道,也不碰 ubus。
 */
static int acl_check_cmd(const char *dir)
{
	char err[256];
	struct mcp_acl_table *cand, *cur;
	unsigned int total = 0, dup = 0;
	int l, rc = 0;

	cand = mcp_acl_load(NULL, dir, err, sizeof(err));
	if (!cand) {
		fprintf(stderr, "mcpd: cannot load ACL from %s\n", dir);
		return 2;
	}

	for (l = 0; l < MCP_ACL_LAYER_COUNT; l++)
		total += cand->counts[l];

	printf("acl check (dry run, nothing applied): %s\n", dir);
	printf("  %u rule(s), %u malformed line(s)\n", total,
	       cand->parse_errors);
	mcp_acl_print(cand, stdout);

	cur = mcp_acl_load(MCPD_ACL_CORE, MCPD_ACL_AUTO, err, sizeof(err));
	if (cur) {
		for (l = 0; l < MCP_ACL_LAYER_COUNT; l++) {
			const struct mcp_acl_rule *r;

			for (r = cand->layers[l]; r; r = r->next)
				if (rule_identical_in(cur, r))
					dup++;
		}
		printf("  %u rule(s) already in the current policy, %u new\n",
		       dup, total - dup);
		mcp_acl_free(cur);
	}

	if (cand->parse_errors)
		rc = 1;
	mcp_acl_free(cand);
	return rc;
}

/*
 * [Why check-hints / 为何要 check-hints] A synced hints repository is applied by
 * a script, not by a human reading every JSON file. Reusing the real loader
 * makes "validated" mean the same parser will accept it at runtime.
 * 同步来的 hints 仓库由脚本应用,而不是由人逐个读 JSON。复用真正的加载器,
 * 让"校验通过"等价于运行时会被同一个解析器接受。
 */
static int hints_check_cmd(const char *dir)
{
	char err[256];
	struct mcp_hint_table *cand;
	int rc;

	cand = mcp_hints_load(dir, NULL, err, sizeof(err));
	if (!cand) {
		fprintf(stderr, "mcpd: cannot load hints from %s\n", dir);
		return 2;
	}
	printf("hints check (dry run, nothing applied): %s\n", dir);
	printf("  %u object(s), %u method(s), %u malformed file(s)\n",
	       cand->objects, cand->methods, cand->parse_errors);
	mcp_hints_print(cand, stdout);
	rc = cand->parse_errors ? 1 : 0;
	mcp_hints_free(cand);
	return rc;
}

int main(int argc, char **argv)
{
	bool foreground = true;
	int level = LOG_INFO;
	const char *check_acl = NULL;
	const char *check_hints = NULL;
	int approval_action = 0;	/* 1=list, 2=approve, 3=deny */
	const char *approval_id = NULL;
	int i;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *c;

		if (!strcmp(a, "--foreground")) {
			foreground = true;
			continue;
		}
		if (!strcmp(a, "--verbose")) {
			level = LOG_DEBUG;
			continue;
		}
		if (!strcmp(a, "--help")) {
			usage(argv[0]);
			return 0;
		}
		if (!strcmp(a, "--approvals")) {
			if (approval_action != 0) {
				fprintf(stderr, "%s: only one of --approvals/--approve/--deny may be given\n",
					argv[0]);
				return 2;
			}
			approval_action = 1;
			continue;
		}
		if (!strcmp(a, "--approve") || !strcmp(a, "--deny")) {
			bool is_approve = !strcmp(a, "--approve");

			if (approval_action != 0) {
				fprintf(stderr, "%s: only one of --approvals/--approve/--deny may be given\n",
					argv[0]);
				return 2;
			}
			if (i + 1 >= argc) {
				fprintf(stderr, "%s: %s needs an approval id\n",
					argv[0], a);
				return 2;
			}
			approval_action = is_approve ? 2 : 3;
			approval_id = argv[++i];
			continue;
		}
		if (!strncmp(a, "--approve=", 10)) {
			if (approval_action != 0) {
				fprintf(stderr, "%s: only one of --approvals/--approve/--deny may be given\n",
					argv[0]);
				return 2;
			}
			approval_action = 2;
			approval_id = a + 10;
			continue;
		}
		if (!strncmp(a, "--deny=", 7)) {
			if (approval_action != 0) {
				fprintf(stderr, "%s: only one of --approvals/--approve/--deny may be given\n",
					argv[0]);
				return 2;
			}
			approval_action = 3;
			approval_id = a + 7;
			continue;
		}
		if (!strcmp(a, "--check-acl")) {
			if (i + 1 >= argc) {
				fprintf(stderr, "%s: --check-acl needs a directory\n",
					argv[0]);
				return 2;
			}
			check_acl = argv[++i];
			continue;
		}
		if (!strncmp(a, "--check-acl=", 12)) {
			check_acl = a + 12;
			continue;
		}
		if (!strcmp(a, "--check-hints")) {
			if (i + 1 >= argc) {
				fprintf(stderr, "%s: --check-hints needs a directory\n",
					argv[0]);
				return 2;
			}
			check_hints = argv[++i];
			continue;
		}
		if (!strncmp(a, "--check-hints=", 14)) {
			check_hints = a + 14;
			continue;
		}

		if (a[0] != '-' || a[1] == '\0') {
			fprintf(stderr, "%s: unexpected argument '%s'\n", argv[0], a);
			usage(argv[0]);
			return 2;
		}

		/*
		 * Accept clustered short options ("-vf"). Anyone who has used a POSIX
		 * tool will type it that way, and answering with a bare
		 * "unknown option '-vf'" is a gratuitous papercut -- it cost a
		 * debugging round on the real device before this was written.
		 * 支持组合短选项("-vf")。用过 POSIX 工具的人都会这么写,而回一句
		 * "unknown option '-vf'" 是毫无必要的摩擦 —— 写这段之前,它已经在真机上
		 * 白白耗掉一轮排查。
		 */
		for (c = a + 1; *c; c++) {
			switch (*c) {
			case 'f':
				foreground = true;
				break;
			case 'v':
				level = LOG_DEBUG;
				break;
			case 'h':
				usage(argv[0]);
				return 0;
			default:
				fprintf(stderr, "%s: unknown option '-%c'\n",
					argv[0], *c);
				usage(argv[0]);
				return 2;
			}
		}
	}

	if (check_acl) {
		mcp_log_open("mcpd", true);
		{
			int rc = acl_check_cmd(check_acl);

			mcp_log_close();
			return rc;
		}
	}

	if (check_hints) {
		mcp_log_open("mcpd", true);
		{
			int rc = hints_check_cmd(check_hints);

			mcp_log_close();
			return rc;
		}
	}

	if (approval_action != 0) {
		const char *pending =
			env_or("MCPD_ACL_PENDING", MCPD_ACL_PENDING);
		int rc;

		if (approval_action == 1)
			rc = mcp_approval_list(pending, stdout);
		else if (approval_action == 2)
			rc = mcp_approval_approve(pending, approval_id,
						  MCP_APPROVAL_TTL_DEFAULT, stdout);
		else
			rc = mcp_approval_deny(pending, approval_id, stdout);

		return rc < 0 ? 1 : 0;
	}

	mcp_log_open("mcpd", foreground);
	mcp_rollback_init();
	mcp_log_set_level(level);

	if (uloop_init() < 0) {
		MCP_ERR("cannot initialise the event loop");
		return 1;
	}

	g.paths.hints_core = env_or("MCPD_HINTS_CORE", MCPD_HINTS_CORE);
	g.paths.hints_auto = env_or("MCPD_HINTS_AUTO", MCPD_HINTS_AUTO);
	g.paths.acl_core = env_or("MCPD_ACL_CORE", MCPD_ACL_CORE);
	g.paths.acl_auto = env_or("MCPD_ACL_AUTO", MCPD_ACL_AUTO);
	g.paths.plugins = env_or("MCPD_PLUGINS_DIR", MCPD_PLUGINS_DIR);

	g.transport = mcp_transport_stdio_new();
	if (!g.transport) {
		MCP_ERR("cannot set up the stdio transport");
		return 1;
	}

	mcp_server_init(&g.srv);
	g.srv.transport = g.transport;
	/* Only the auto directory is writable; hints/core is package-owned and must
	 * stay that way. 只有 auto 目录可写;hints/core 属软件包,必须保持只读。 */
	g.srv.hints_auto_dir = g.paths.hints_auto;
	/* Only the staging directory: a proposal must not be able to reach acl/auto. */
	g.srv.acl_pending_dir = env_or("MCPD_ACL_PENDING", MCPD_ACL_PENDING);

	if (g.transport->ops->start(g.transport, on_line, &g.srv) < 0) {
		MCP_ERR("cannot start the stdio transport");
		mcp_transport_free(g.transport);
		return 1;
	}

	/* Initial load. A failure here is not fatal: the server starts with an
	 * empty ACL, which means every operation is denied -- fail closed rather
	 * than refuse to run, so the operator can still fix the config and send
	 * SIGHUP. */
	config_reload(&g);

	/*
	 * ubus is optional at startup. mcpd stays useful for uci work (and for
	 * reloading its own configuration) even if ubusd is not up yet.
	 * ubus 在启动时是可选的。即使 ubusd 尚未就绪,mcpd 对 uci 相关工作(以及
	 * 重载自身配置)仍然有用。
	 */
	if (ubus_bridge_init() == 0) {
		g.ubus_up = true;
		ubus_bridge_register_mcpd(ubus_reload_cb);
	} else {
		MCP_WARN("starting without ubus; ubus_* tools will report an error "
			 "until mcpd is restarted");
	}

	g.reload = mcp_reload_start(&g.paths, config_reload, &g);
	if (!g.reload) {
		MCP_ERR("cannot set up configuration reloading; "
			"SIGHUP and ubus reload will not work");
	}

	set_nonblocking(STDIN_FILENO);
	g.stdin_fd.fd = STDIN_FILENO;
	g.stdin_fd.cb = stdin_cb;
	/*
	 * [Why ULOOP_ERROR_CB is mandatory here / 为什么这个标志是必须的]
	 * libubox's epoll backend treats EPOLLERR/EPOLLHUP as an error and, absent
	 * ULOOP_ERROR_CB, DELETES the fd instead of invoking the callback
	 * (uloop-epoll.c). A client closing stdin produces exactly EPOLLHUP -- so
	 * without this flag the read()==0 branch below is unreachable and mcpd
	 * never notices the pipe is gone: it keeps spinning as an orphan after
	 * every session. The host build hides this because it uses a plain
	 * blocking read loop, and the device e2e hid it by killing the process.
	 * libubox 的 epoll 后端把 EPOLLERR/EPOLLHUP 当错误:没有 ULOOP_ERROR_CB 时
	 * 它会**删除 fd 而不调用回调**(uloop-epoll.c)。客户端关闭 stdin 产生的正是
	 * EPOLLHUP,所以缺了这个标志,下面的 read()==0 分支根本走不到,mcpd 永远不
	 * 知道管道已断,每次会话结束后都作为孤儿空转。开发机版本用阻塞读循环掩盖了
	 * 它,真机 e2e 又靠 kill 掩盖了它。
	 */
	if (uloop_fd_add(&g.stdin_fd, ULOOP_READ | ULOOP_ERROR_CB) < 0) {
		/*
		 * epoll cannot watch a regular file, so this fails when stdin is a
		 * shell redirection ("< requests.jsonl") rather than a pipe. Real MCP
		 * clients always spawn mcpd with a pipe, but the error is worth
		 * spelling out -- it costs half an hour to rediscover otherwise.
		 * epoll 无法监听普通文件,所以当 stdin 是 shell 重定向("< file")
		 * 而不是管道时这里会失败。真实 MCP 客户端总是用管道启动 mcpd,但这个
		 * 错误值得写清楚 —— 否则下一个人要花半小时重新发现它。
		 */
		MCP_ERR("cannot watch stdin (%s); stdin must be a pipe or socket, "
			"not a regular file", strerror(errno));
		return 1;
	}

	g.sig_hup.cb = sig_hup_cb;
	g.sig_hup.signo = SIGHUP;
	uloop_signal_add(&g.sig_hup);

	g.sig_term.cb = sig_term_cb;
	g.sig_term.signo = SIGTERM;
	uloop_signal_add(&g.sig_term);

	MCP_NOTE("mcpd %s ready on stdio%s (ubus: %s)", MCPD_VERSION,
		 mcp_reload_uses_inotify(g.reload) ? ", inotify hot reload"
						   : ", polling hot reload",
		 g.ubus_up ? "connected" : "unavailable");

	uloop_run();

	MCP_NOTE("shutting down");

	/*
	 * [Fail-safe on exit / 退出时的失效安全] The rollback window lives in
	 * this process's event loop, and an MCP client normally closes the pipe
	 * when it is done -- which kills the timer. Left alone, that would turn
	 * "nobody confirmed" into "the change silently became permanent", i.e. the
	 * exact opposite of the guarantee uci_apply advertises. A new process
	 * cannot inherit the pending window either (the client would have to
	 * reconnect and confirm, which stdio sessions never do), so the only
	 * honest choice is to roll back on the way out.
	 * 回滚窗口活在本进程的事件循环里,而 MCP 客户端用完就会关掉管道 —— 定时器随之
	 * 消失。若不管它,"没人确认"就变成了"变更悄悄永久生效",恰好是 uci_apply 所
	 * 承诺的反面。新进程也无法继承待回滚窗口(客户端得重连再确认,而 stdio 会话
	 * 从不这样做),因此唯一诚实的选择是:退出时回滚。
	 */
	if (mcp_rollback_pending()) {
		MCP_WARN("exiting with an unconfirmed configuration change; "
			 "restoring the previous configuration");
		mcp_rollback_now();
	}

	mcp_reload_stop(g.reload);
	uloop_signal_delete(&g.sig_hup);
	uloop_signal_delete(&g.sig_term);
	uloop_fd_delete(&g.stdin_fd);

	if (g.ubus_up)
		ubus_bridge_shutdown();

	mcp_transport_free(g.transport);
	mcp_hints_free(g.srv.hints);
	mcp_acl_free(g.srv.acl);
	uloop_done();
	mcp_log_close();

	return 0;
}
