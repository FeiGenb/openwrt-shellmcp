/*
 * test_hints.c - semantic overlay tests / 语义叠加层测试
 *
 * [Intent / 意图] Two things must hold: auto overrides core (a refinement is
 * possible), and an override of one field must not erase the others (partial
 * refinement stays partial).
 * 两件事必须成立:auto 能覆盖 core(细化是可能的);覆盖某一个字段不得抹掉其他
 * 字段(部分细化的语义要保持"部分")。
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <json-c/json.h>

#include "hints_loader.h"
#include "mcp_util.h"
#include "test_common.h"

#define CORE_DIR "tests/fixtures/hints/core"
#define AUTO_DIR "tests/fixtures/hints/auto"

static struct mcp_hint_table *load(void)
{
	char err[256];
	struct mcp_hint_table *t = mcp_hints_load(CORE_DIR, AUTO_DIR, err, sizeof(err));

	if (!t)
		fprintf(stderr, "  (hints load failed: %s)\n", err);

	return t;
}

static void test_load_and_lookup(void)
{
	struct mcp_hint_table *t = load();
	const struct mcp_hint_object *o;
	const struct mcp_hint_method *m;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	TEST_CHECK_INT_EQ(t->objects, 1);
	TEST_CHECK_INT_EQ(t->methods, 2);
	TEST_CHECK(t->generation > 0);

	o = mcp_hints_find_object(t, "network.interface.wan");
	TEST_CHECK(o != NULL);
	TEST_CHECK(o->source == MCP_SOURCE_AUTO);

	m = mcp_hints_find_method(o, "status");
	TEST_CHECK(m != NULL);
	TEST_CHECK_STR_EQ(m->summary, "获取连接状态、IP 地址、DNS 与 uptime");
	TEST_CHECK(m->has_readonly);
	TEST_CHECK(m->readonly);
	TEST_CHECK(m->ann.valid);
	TEST_CHECK(m->ann.read_only_hint);
	TEST_CHECK(!m->ann.destructive_hint);
	TEST_CHECK(m->ann.idempotent_hint);

	TEST_CHECK(mcp_hints_find_object(t, "no.such.object") == NULL);
	TEST_CHECK(mcp_hints_find_method(o, "no_such_method") == NULL);

	mcp_hints_free(t);
}

static void test_auto_overrides_core(void)
{
	struct mcp_hint_table *t = load();
	const struct mcp_hint_object *o;
	const struct mcp_hint_method *renew;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	o = mcp_hints_find_object(t, "network.interface.wan");
	TEST_CHECK(o != NULL);

	/* 对象级 summary 被 auto 覆盖 */
	TEST_CHECK_STR_EQ(o->summary, "WAN 上行(说明已由 auto hint 细化)");

	/* 方法级 summary 被覆盖,但 core 的 annotations 必须保留 ——
	 * 部分细化不得抹掉未提及的字段。 */
	renew = mcp_hints_find_method(o, "renew");
	TEST_CHECK(renew != NULL);
	TEST_CHECK_STR_EQ(renew->summary, "续租:会短暂断网,执行前请确认");
	TEST_CHECK(renew->ann.valid);
	TEST_CHECK(!renew->ann.read_only_hint);
	TEST_CHECK(renew->ann.open_world_hint);
	TEST_CHECK(renew->has_readonly);
	TEST_CHECK(!renew->readonly);

	mcp_hints_free(t);
}

static void test_core_only(void)
{
	char err[256];
	struct mcp_hint_table *t = mcp_hints_load(CORE_DIR, "/nonexistent", err,
						   sizeof(err));
	const struct mcp_hint_object *o;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	o = mcp_hints_find_object(t, "network.interface.wan");
	TEST_CHECK(o != NULL);
	TEST_CHECK(o->source == MCP_SOURCE_CORE);
	TEST_CHECK_STR_EQ(o->summary, "WAN 接口管理:查看连接状态、地址与 DNS,或触发重新拨号");

	mcp_hints_free(t);
}

static void test_map_for_objects(void)
{
	struct mcp_hint_table *t = load();
	json_object *names, *map, *entry = NULL, *v = NULL;
	json_object *none;
	bool present;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	names = json_object_new_array();
	json_object_array_add(names, json_object_new_string("network.interface.wan"));
	json_object_array_add(names, json_object_new_string("system"));
	json_object_array_add(names, json_object_new_string("unannotated.thing"));

	map = mcp_hints_map_for_objects(t, names);
	TEST_CHECK(map != NULL);

	/* 只有被标注的对象出现,未标注的不产生空条目。 */
	TEST_CHECK_INT_EQ(json_object_object_length(map), 1);
	present = json_object_object_get_ex(map, "network.interface.wan", &entry);
	TEST_CHECK(present);
	TEST_CHECK(entry != NULL);
	if (entry) {
		TEST_CHECK(json_object_object_get_ex(entry, "summary", &v));
		TEST_CHECK(v != NULL);
		TEST_CHECK(json_object_object_get_ex(entry, "source", &v));
		TEST_CHECK_STR_EQ(json_object_get_string(v), "auto");
	}

	json_object_put(map);

	/* 全都没标注 → 返回 NULL,让调用方省略整个字段。 */
	none = json_object_new_array();
	json_object_array_add(none, json_object_new_string("nothing.here"));
	TEST_CHECK(mcp_hints_map_for_objects(t, none) == NULL);
	json_object_put(none);

	/* NULL 表也必须安全。 */
	TEST_CHECK(mcp_hints_map_for_objects(NULL, names) == NULL);

	json_object_put(names);
	mcp_hints_free(t);
}

static void test_object_annotation(void)
{
	struct mcp_hint_table *t = load();
	json_object *ann, *methods = NULL, *status = NULL, *v = NULL;

	TEST_CHECK(t != NULL);
	if (!t)
		return;

	ann = mcp_hints_object_annotation(t, "network.interface.wan");
	TEST_CHECK(ann != NULL);
	if (ann) {
		TEST_CHECK(json_object_object_get_ex(ann, "summary", &v));
		TEST_CHECK(json_object_object_get_ex(ann, "methods", &methods));
		TEST_CHECK(json_object_object_get_ex(methods, "status", &status));
		TEST_CHECK(json_object_object_get_ex(status, "summary", &v));
		TEST_CHECK(json_object_object_get_ex(status, "readOnlyHint", &v));
		TEST_CHECK(json_object_get_boolean(v));
		json_object_put(ann);
	}

	TEST_CHECK(mcp_hints_object_annotation(t, "no.such.object") == NULL);

	mcp_hints_free(t);
}

static void test_malformed_files_are_skipped(void)
{
	char err[256];
	struct mcp_hint_table *t = mcp_hints_load("/nonexistent/core",
						   "/nonexistent/auto", err,
						   sizeof(err));

	/* 两个目录都不存在 → 空表,不是失败。 */
	TEST_CHECK(t != NULL);
	if (t) {
		TEST_CHECK_INT_EQ(t->objects, 0);
		TEST_CHECK_INT_EQ(t->methods, 0);
		mcp_hints_free(t);
	}
}

static void put_hint_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	if (!f) {
		perror(path);
		return;
	}
	fputs(text, f);
	fclose(f);
}

/* Hint libraries live under hints/<layer>/<library>/ (one level deep), so the
 * loader must descend into library directories while still rejecting deeper
 * nesting.  Hint 库位于 hints/<layer>/<library>/,加载器必须进入库目录一层,
 * 同时仍然拒绝无限递归。 */
static void test_hint_library_subdirectories(void)
{
	char tmpl[] = "/tmp/mcp-hints-XXXXXX";
	char *root = mkdtemp(tmpl);
	char *core, *auto_dir, *lib, *deep, *deeper, *p;
	char err[256];
	struct mcp_hint_table *t;
	const struct mcp_hint_object *o;

	TEST_CHECK(root != NULL);
	if (!root)
		return;
	core = mcp_path_join(root, "core");
	auto_dir = mcp_path_join(root, "auto");
	lib = mcp_path_join(auto_dir, "libdemo");
	deep = mcp_path_join(lib, "deeper");
	deeper = mcp_path_join(deep, "deeper2");
	TEST_CHECK(core && auto_dir && lib && deep && deeper);
	if (!core || !auto_dir || !lib || !deep || !deeper)
		return;
	TEST_CHECK_INT_EQ(mkdir(core, 0755), 0);
	TEST_CHECK_INT_EQ(mkdir(auto_dir, 0755), 0);
	TEST_CHECK_INT_EQ(mkdir(lib, 0755), 0);
	TEST_CHECK_INT_EQ(mkdir(deep, 0755), 0);
	TEST_CHECK_INT_EQ(mkdir(deeper, 0755), 0);

	p = mcp_path_join(core, "core.json");
	put_hint_file(p, "{\"ubus_object\":\"core.thing\",\"summary\":\"core thing\"}\n");
	free(p);
	p = mcp_path_join(lib, "nested.json");
	put_hint_file(p, "{\"ubus_object\":\"acme.account\",\"summary\":\"account in libdemo\"}\n");
	free(p);
	p = mcp_path_join(deeper, "too-deep.json");
	put_hint_file(p, "{\"ubus_object\":\"acme.too-deep\",\"summary\":\"depth 3\"}\n");
	free(p);

	t = mcp_hints_load(core, auto_dir, err, sizeof(err));
	TEST_CHECK(t != NULL);
	if (!t)
		return;
	o = mcp_hints_find_object(t, "acme.account");
	TEST_CHECK(o != NULL);
	TEST_CHECK(o && o->source == MCP_SOURCE_AUTO);
	TEST_CHECK(o && o->summary && strcmp(o->summary, "account in libdemo") == 0);
	TEST_CHECK(o && o->src_path && strstr(o->src_path, "libdemo") != NULL);
	/* depth 2 is the directory recursion limit: auto/lib/deeper/deeper2
	 * is depth 3, so its files are not visited. */
	TEST_CHECK(mcp_hints_find_object(t, "acme.too-deep") == NULL);
	TEST_CHECK_INT_EQ(t->parse_errors, 0);
	mcp_hints_free(t);

	p = mcp_path_join(deeper, "too-deep.json");
	unlink(p);
	free(p);
	p = mcp_path_join(lib, "nested.json");
	unlink(p);
	free(p);
	p = mcp_path_join(core, "core.json");
	unlink(p);
	free(p);
	rmdir(deeper);
	rmdir(deep);
	rmdir(lib);
	rmdir(core);
	rmdir(auto_dir);
	rmdir(root);
	free(core);
	free(auto_dir);
	free(lib);
	free(deep);
	free(deeper);
}

int main(void)
{
	test_load_and_lookup();
	test_auto_overrides_core();
	test_core_only();
	test_map_for_objects();
	test_object_annotation();
	test_malformed_files_are_skipped();
	test_hint_library_subdirectories();

	return test_summary("test_hints");
}
