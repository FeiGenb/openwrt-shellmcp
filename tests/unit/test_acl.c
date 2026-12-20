/*
 * test_acl.c - ACL priority model tests / ACL 优先级模型测试
 *
 * [Intent / 意图] These are the tests that guard the safety claims in the
 * design document. If any of them goes red, the security model described to the
 * user is no longer true.
 * 本文件守护设计文档里的安全承诺。任何一条变红,就意味着向用户描述的安全模型
 * 已经不成立了。
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "acl_engine.h"
#include "mcp_util.h"
#include "test_common.h"

#define CORE_DIR "tests/fixtures/acl/core"
#define AUTO_DIR "tests/fixtures/acl/auto"
#define TEXT_CORE_DIR "tests/fixtures/acl_text/core"
#define TEXT_AUTO_DIR "tests/fixtures/acl_text/auto"

static void test_glob_matching(void)
{
	TEST_CHECK(mcp_glob_match("network.interface.*", "network.interface.wan"));
	TEST_CHECK(mcp_glob_match("network.interface.*", "network.interface.lan"));
	TEST_CHECK(!mcp_glob_match("network.interface.*", "network.device.eth0"));

	TEST_CHECK(mcp_glob_match("*", "anything"));
	TEST_CHECK(mcp_glob_match("*", ""));

	TEST_CHECK(mcp_glob_match("a?c", "abc"));
	TEST_CHECK(!mcp_glob_match("a?c", "ac"));
	TEST_CHECK(!mcp_glob_match("a?c", "abbc"));

	TEST_CHECK(mcp_glob_match("exact", "exact"));
	TEST_CHECK(!mcp_glob_match("exact", "exactly"));
	TEST_CHECK(!mcp_glob_match("exactly", "exact"));

	TEST_CHECK(mcp_glob_match("sys*", "system"));
	TEST_CHECK(mcp_glob_match("*tem", "system"));
	TEST_CHECK(mcp_glob_match("s*m", "system"));
	TEST_CHECK(mcp_glob_match("**", "system"));

	/* 空 pattern 只匹配空串 */
	TEST_CHECK(mcp_glob_match("", ""));
	TEST_CHECK(!mcp_glob_match("", "x"));
}

static struct mcp_acl_table *load(void)
{
	char err[256];
	struct mcp_acl_table *t = mcp_acl_load(CORE_DIR, AUTO_DIR, err, sizeof(err));

	if (!t)
		fprintf(stderr, "  (acl load failed: %s)\n", err);

	return t;
}

static void test_core_allow(void)
{
	struct mcp_acl_table *t = load();
	struct mcp_acl_decision d;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	mcp_acl_check(t, "network.interface.wan", "status", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_READ);
	TEST_CHECK(!d.confirm);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_CORE_ALLOW);
	TEST_CHECK(d.rule != NULL);

	mcp_acl_free(t);
}

static void test_default_deny(void)
{
	struct mcp_acl_table *t = load();
	struct mcp_acl_decision d;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	/* 没有任何规则命中 —— 必须默认拒绝,这是最重要的安全属性。 */
	mcp_acl_check(t, "some.unknown.object", "dangerous", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);
	TEST_CHECK(d.rule == NULL);

	/* 方法名不匹配也算未命中 */
	mcp_acl_check(t, "network.interface.wan", "delete", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);

	mcp_acl_free(t);
}

static void test_deny_beats_everything(void)
{
	struct mcp_acl_table *t = load();
	struct mcp_acl_decision d;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	/* core 的 deny 通配规则命中。 */
	mcp_acl_check(t, "system", "reboot", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_CORE_DENY);

	/* auto 文件里也有 system.reboot 的 deny,两者都进 CORE_DENY 层。 */
	mcp_acl_check(t, "system", "board", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_CORE_DENY);

	mcp_acl_free(t);
}

static void test_core_confirm_beats_auto_allow(void)
{
	struct mcp_acl_table *t = load();
	struct mcp_acl_decision d;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	/*
	 * core 里 renew 带 confirm;auto 里 renew 是不带 confirm 的 write。
	 * 若 auto 能压过 core confirm,这里就会得到 confirm=false —— 那意味着
	 * "AI 提议 + 用户批准"可以绕过"原作者要求的人工确认"。
	 * core: renew with confirm. auto: renew without. If auto could win, the
	 * result would be confirm=false, i.e. an approved auto rule could strip a
	 * confirmation requirement the core author demanded.
	 */
	mcp_acl_check(t, "network.interface.wan", "renew", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_WRITE);
	TEST_CHECK(d.confirm);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_CORE_CONFIRM);

	mcp_acl_free(t);
}

static void test_auto_allow_beats_core_allow(void)
{
	struct mcp_acl_table *t = load();
	struct mcp_acl_decision d;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	/* core 说 read,auto 说 write → auto 生效(用户显式批准的放宽)。 */
	mcp_acl_check(t, "network.interface.wan", "dump", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_WRITE);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_AUTO);

	mcp_acl_free(t);
}

static void test_missing_dirs_are_not_fatal(void)
{
	char err[256];
	struct mcp_acl_table *t;

	/* 全新安装没有 auto 目录,不应因此失败。 */
	t = mcp_acl_load(CORE_DIR, "/nonexistent/auto/dir", err, sizeof(err));
	TEST_CHECK(t != NULL);
	mcp_acl_free(t);

	/* 两个目录都缺 → 得到空表,一切默认拒绝。 */
	t = mcp_acl_load("/nonexistent/core", "/nonexistent/auto", err, sizeof(err));
	TEST_CHECK(t != NULL);
	if (t) {
		struct mcp_acl_decision d;

		mcp_acl_check(t, "anything", "anything", &d);
		TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);
		mcp_acl_free(t);
	}
}

static void test_null_table_fails_closed(void)
{
	struct mcp_acl_decision d;

	/* 没有 ACL 表时也必须返回 DENY,而不是放行。 */
	mcp_acl_check(NULL, "system", "reboot", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);
}

/*
 * [Intent / 意图] Text-format rules must express exactly the same priority
 * model as JSON, including the two promises that are easy to lose in a parser:
 * auto cannot strip core's confirm, and a deny line is deny wherever it sits.
 * 文本格式必须表达与 JSON 完全相同的优先级模型,尤其包含两条容易被解析器弄丢
 * 的承诺:auto 不能剥掉 core 的 confirm;deny 行不管放在哪个目录都是 deny。
 */
static void test_text_format(void)
{
	char err[256];
	struct mcp_acl_table *t = mcp_acl_load(TEXT_CORE_DIR, TEXT_AUTO_DIR, err,
						sizeof(err));
	struct mcp_acl_decision d;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	/* 基本读规则 + 通配 */
	mcp_acl_check(t, "ubus", "list", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_READ);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_CORE_ALLOW);
	TEST_CHECK(d.rule != NULL);
	TEST_CHECK(d.rule && d.rule->rationale &&
		   strstr(d.rule->rationale, "自省") != NULL);

	mcp_acl_check(t, "network.interface.wan", "status", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_READ);

	/* core 的 confirm 不被 auto 的免确认 write 压过 */
	mcp_acl_check(t, "network.interface.wan", "renew", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_WRITE);
	TEST_CHECK(d.confirm);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_CORE_CONFIRM);

	/* auto allow 压过 core allow */
	mcp_acl_check(t, "network.interface.wan", "dump", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_WRITE);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_AUTO);

	/* auto 文件里的 deny 也进 core-deny 层 */
	mcp_acl_check(t, "system", "board", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_CORE_DENY);

	/* 格式错误的行被整行跳过:未知 access */
	mcp_acl_check(t, "foo", "bar", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);
	TEST_CHECK(d.rule == NULL);

	/* 缺列的行不生效(只有 access + object 两个 token) */
	mcp_acl_check(t, "only-two-tokens", "anything", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);

	/* confirm 之后还有多余 token → 整行跳过 */
	mcp_acl_check(t, "x", "y", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);

	/* 旧 JSON 与新 .acl 共存于同一目录 */
	mcp_acl_check(t, "legacy.thing", "status", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_READ);

	/* 规则库子目录:auto/libdemo/extra.acl 被递归加载
	 * Rule library subdirectory: auto/libdemo/extra.acl is loaded
	 * recursively. */
	mcp_acl_check(t, "acme.device", "get", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_READ);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_AUTO);

	mcp_acl_check(t, "acme.thing", "set", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_WRITE);
	TEST_CHECK(d.confirm);
	/* auto 层规则保留在 AUTO 层,confirm 只是该规则的属性;auto 的层优先级
	 * 高于 core-allow,但低于 core-confirm 与 core-deny。
	 * An auto-layer rule stays in the AUTO layer; confirm is a rule
	 * property. AUTO outranks core-allow but not core-confirm/core-deny. */
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_AUTO);

	/* 四条非法行应当各计一次解析错误
	 * The four malformed lines each count as one parse error. */
	TEST_CHECK_INT_EQ(t->parse_errors, 4);

	mcp_acl_free(t);
}

static void put_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	if (!f) {
		perror(path);
		return;
	}
	fputs(text, f);
	fclose(f);
}

/* Manifest loading order: libraries.conf decides both *which* libraries are
 * loaded and *in what order*; unlisted libraries are ignored and a missing
 * library is a parse error rather than a silent fallthrough.
 * 清单加载顺序:libraries.conf 同时决定加载哪些库与加载顺序;未列出的库被忽略,
 * 清单指向缺失库要记为解析错误而不是静默跳过。 */
static void test_manifest_order(void)
{
	char tmpl[] = "/tmp/mcp-acl-XXXXXX";
	char *root = mkdtemp(tmpl);
	char err[256];
	struct mcp_acl_decision d;
	struct mcp_acl_table *t;
	char *core, *auto_dir, *alpha, *beta, *gamma, *manifest, *p;

	TEST_CHECK(root != NULL);
	if (!root)
		return;

	core = mcp_path_join(root, "core");
	auto_dir = mcp_path_join(root, "auto");
	alpha = mcp_path_join(auto_dir, "alpha");
	beta = mcp_path_join(auto_dir, "beta");
	gamma = mcp_path_join(auto_dir, "gamma");
	manifest = mcp_path_join(auto_dir, "libraries.conf");
	TEST_CHECK(core && auto_dir && alpha && beta && gamma && manifest);
	if (!core || !auto_dir || !alpha || !beta || !gamma || !manifest)
		return;
	TEST_CHECK_INT_EQ(mkdir(core, 0755), 0);
	TEST_CHECK_INT_EQ(mkdir(auto_dir, 0755), 0);
	TEST_CHECK_INT_EQ(mkdir(alpha, 0755), 0);
	TEST_CHECK_INT_EQ(mkdir(beta, 0755), 0);
	TEST_CHECK_INT_EQ(mkdir(gamma, 0755), 0);

	p = mcp_path_join(core, "core.acl");
	put_file(p, "read ubus list\n");
	free(p);
	p = mcp_path_join(alpha, "a.acl");
	put_file(p, "read acme.pick get\n");
	free(p);
	p = mcp_path_join(beta, "b.acl");
	put_file(p, "write acme.pick get\n");
	free(p);
	p = mcp_path_join(gamma, "g.acl");
	put_file(p, "write acme.gamma set\n");
	free(p);

	/* primary beta wins over fallback alpha; unlisted gamma is ignored;
	 * missing "nosuchlib" is a parse error. */
	put_file(manifest, "primary beta\nfallback alpha\nfallback nosuchlib\n");
	t = mcp_acl_load(core, auto_dir, err, sizeof(err));
	TEST_CHECK(t != NULL);
	if (!t)
		return;
	mcp_acl_check(t, "acme.pick", "get", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_WRITE);
	TEST_CHECK_INT_EQ(d.layer, MCP_ACL_LAYER_AUTO);
	mcp_acl_check(t, "acme.gamma", "set", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_DENY);
	TEST_CHECK(d.rule == NULL);
	TEST_CHECK_INT_EQ(t->parse_errors, 1);
	mcp_acl_free(t);

	/* Swap primary/fallback: alpha now wins. */
	put_file(manifest, "primary alpha\nfallback beta\n");
	t = mcp_acl_load(core, auto_dir, err, sizeof(err));
	TEST_CHECK(t != NULL);
	if (!t)
		return;
	mcp_acl_check(t, "acme.pick", "get", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_READ);
	TEST_CHECK_INT_EQ(t->parse_errors, 0);
	mcp_acl_free(t);

	/* Without the manifest every subdirectory loads in sorted name order
	 * (alpha before beta), so alpha's read wins and gamma becomes active. */
	TEST_CHECK_INT_EQ(unlink(manifest), 0);
	t = mcp_acl_load(core, auto_dir, err, sizeof(err));
	TEST_CHECK(t != NULL);
	if (!t)
		return;
	mcp_acl_check(t, "acme.pick", "get", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_READ);
	mcp_acl_check(t, "acme.gamma", "set", &d);
	TEST_CHECK_INT_EQ(d.access, MCP_ACCESS_WRITE);
	TEST_CHECK_INT_EQ(t->parse_errors, 0);
	mcp_acl_free(t);

	p = mcp_path_join(core, "core.acl");
	unlink(p);
	free(p);
	p = mcp_path_join(alpha, "a.acl");
	unlink(p);
	free(p);
	p = mcp_path_join(beta, "b.acl");
	unlink(p);
	free(p);
	p = mcp_path_join(gamma, "g.acl");
	unlink(p);
	free(p);
	rmdir(alpha);
	rmdir(beta);
	rmdir(gamma);
	rmdir(core);
	rmdir(auto_dir);
	rmdir(root);
	free(core);
	free(auto_dir);
	free(alpha);
	free(beta);
	free(gamma);
	free(manifest);
}

int main(void)
{
	test_glob_matching();
	test_core_allow();
	test_default_deny();
	test_deny_beats_everything();
	test_core_confirm_beats_auto_allow();
	test_auto_allow_beats_core_allow();
	test_missing_dirs_are_not_fatal();
	test_null_table_fails_closed();
	test_text_format();
	test_manifest_order();

	return test_summary("test_acl");
}
