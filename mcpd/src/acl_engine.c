/*
 * acl_engine.c - ACL loading and priority matching / ACL 加载与优先级匹配
 *
 * Depends only on libc + json-c, so the whole authorization model is testable
 * on the development machine without any OpenWrt runtime.
 * 只依赖 libc + json-c,因此整个授权模型可以在开发机上脱离 OpenWrt 运行时测试。
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <json-c/json.h>

#include "acl_engine.h"
#include "mcp_log.h"
#include "mcp_util.h"

/* Rule libraries live one or two directories below acl/auto (auto/<lib>/).
 * The cap stops a symlink loop from turning a load into an endless walk.
 * 规则库位于 acl/auto 下的一到两层子目录(auto/<库名>/)。上限防止符号链接
 * 成环时把一次加载变成无限遍历。 */
#define ACL_DIR_MAX_DEPTH 2

const char *mcp_acl_layer_name(enum mcp_acl_layer l)
{
	switch (l) {
	case MCP_ACL_LAYER_CORE_DENY:	return "core-deny";
	case MCP_ACL_LAYER_CORE_CONFIRM:return "core-confirm";
	case MCP_ACL_LAYER_AUTO:	return "auto";
	case MCP_ACL_LAYER_CORE_ALLOW:	return "core-allow";
	default:			return "?";
	}
}

const char *mcp_access_name(enum mcp_access a)
{
	switch (a) {
	case MCP_ACCESS_READ:	return "read";
	case MCP_ACCESS_WRITE:	return "write";
	default:		return "deny";
	}
}

static void rule_append(struct mcp_acl_table *t, enum mcp_acl_layer layer,
			struct mcp_acl_rule *r)
{
	struct mcp_acl_rule **pp = &t->layers[layer];

	/* Tail-insert preserves file order, which keeps logs and manual review
	 * aligned with what the administrator wrote.
	 * 尾插保持文件内顺序,便于日志与人工核对和运维所写的内容一致。 */
	while (*pp)
		pp = &(*pp)->next;

	*pp = r;
	t->counts[layer]++;
}

static void rule_free(struct mcp_acl_rule *r)
{
	free(r->object_pat);
	free(r->method_pat);
	free(r->rationale);
	free(r->src_path);
	free(r);
}

void mcp_acl_free(struct mcp_acl_table *t)
{
	int i;

	if (!t)
		return;

	for (i = 0; i < MCP_ACL_LAYER_COUNT; i++) {
		struct mcp_acl_rule *r = t->layers[i];

		while (r) {
			struct mcp_acl_rule *next = r->next;

			rule_free(r);
			r = next;
		}
	}

	free(t);
}

/*
 * Layer assignment. This is the whole security model in five lines.
 * 层分配。整个安全模型就在这五行里。
 */
static enum mcp_acl_layer layer_for(enum mcp_source src,
				    enum mcp_access access, bool confirm,
				    bool from_deny_list)
{
	if (from_deny_list || access == MCP_ACCESS_DENY)
		/* A deny is a deny regardless of who wrote it: an "auto" file can
		 * tighten but must never be able to loosen a deny.
		 * deny 就是 deny,不论出自谁:auto 只能收紧,绝不能松开 deny。 */
		return MCP_ACL_LAYER_CORE_DENY;
	if (src == MCP_SOURCE_CORE && confirm)
		/* Confirmation-gated core rules outrank auto allows, so a
		 * dangerous-but-legitimate operation cannot be silently approved
		 * by an auto rule. */
		return MCP_ACL_LAYER_CORE_CONFIRM;
	if (src == MCP_SOURCE_AUTO)
		return MCP_ACL_LAYER_AUTO;
	return MCP_ACL_LAYER_CORE_ALLOW;
}

/* Build one rule node, or NULL when allocation fails. Shared by the JSON and
 * the one-line-per-rule text readers so the two cannot drift apart.
 * 构造一个规则节点,分配失败返回 NULL。JSON 解析器与"一行一条"文本解析器共用,
 * 两者因此不会各写一份、慢慢漂移。 */
static struct mcp_acl_rule *rule_make(const char *object, const char *method,
				      enum mcp_access access, bool confirm,
				      const char *rationale, const char *path)
{
	struct mcp_acl_rule *r = calloc(1, sizeof(*r));

	if (!r)
		return NULL;

	r->object_pat = strdup(object);
	r->method_pat = strdup(method && *method ? method : "*");
	r->access = access;
	r->confirm = confirm;
	r->rationale = rationale ? strdup(rationale) : NULL;
	r->src_path = strdup(path);

	if (!r->object_pat || !r->method_pat) {
		rule_free(r);
		return NULL;
	}

	return r;
}

static void parse_rule(struct mcp_acl_table *t, json_object *o,
		       enum mcp_source src, bool from_deny_list,
		       const char *path)
{
	json_object *match = NULL, *obj = NULL, *meth = NULL;
	json_object *acc = NULL, *conf = NULL, *rat = NULL;
	const char *object, *method = NULL, *access_str, *rationale = NULL;
	enum mcp_access access = MCP_ACCESS_DENY;
	struct mcp_acl_rule *r;
	bool confirm = false;

	if (!json_object_is_type(o, json_type_object))
		return;

	if (!json_object_object_get_ex(o, "match", &match) || !match)
		return;
	if (!json_object_object_get_ex(match, "object", &obj) || !obj)
		return;

	object = json_object_get_string(obj);
	if (!object || !*object)
		return;

	if (json_object_object_get_ex(match, "method", &meth) && meth)
		method = json_object_get_string(meth);

	if (json_object_object_get_ex(o, "access", &acc) && acc) {
		access_str = json_object_get_string(acc);

		if (access_str && !strcmp(access_str, "read"))
			access = MCP_ACCESS_READ;
		else if (access_str && !strcmp(access_str, "write"))
			access = MCP_ACCESS_WRITE;
		else
			access = MCP_ACCESS_DENY;
	}

	if (json_object_object_get_ex(o, "confirm", &conf) && conf)
		confirm = json_object_get_boolean(conf) != 0;

	if (json_object_object_get_ex(o, "rationale", &rat) && rat)
		rationale = json_object_get_string(rat);

	r = rule_make(object, method, access, confirm, rationale, path);
	if (!r)
		return;

	rule_append(t, layer_for(src, access, confirm, from_deny_list), r);
}

static void load_json_file(struct mcp_acl_table *t, const char *path,
			   enum mcp_source src, char *errbuf, size_t errlen)
{
	char *text;
	size_t len = 0;
	json_object *root = NULL, *arr = NULL;
	size_t i;

	text = mcp_read_file(path, MCP_MAX_CONFIG_FILE, &len);
	if (!text) {
		MCP_WARN("cannot read ACL file %s: %s", path, strerror(errno));
		t->parse_errors++;
		if (errbuf && errlen)
			snprintf(errbuf, errlen, "cannot read %s", path);
		return;
	}

	/* json_tokener_parse needs a NUL-terminated string, which mcp_read_file
	 * guarantees. */
	root = json_tokener_parse(text);
	free(text);

	if (!root || !json_object_is_type(root, json_type_object)) {
		MCP_WARN("ACL file %s is not a JSON object, skipped", path);
		t->parse_errors++;
		if (errbuf && errlen)
			snprintf(errbuf, errlen, "%s is not a JSON object", path);
		if (root)
			json_object_put(root);
		return;
	}

	/* "deny" is evaluated as core-grade denies.
	 * "deny" 数组按 core 级 deny 处理。 */
	if (json_object_object_get_ex(root, "deny", &arr) && arr &&
	    json_object_is_type(arr, json_type_array)) {
		for (i = 0; i < (size_t)json_object_array_length(arr); i++)
			parse_rule(t, json_object_array_get_idx(arr, i), src,
				   true, path);
	}

	if (json_object_object_get_ex(root, "rules", &arr) && arr &&
	    json_object_is_type(arr, json_type_array)) {
		for (i = 0; i < (size_t)json_object_array_length(arr); i++)
			parse_rule(t, json_object_array_get_idx(arr, i), src,
				   false, path);
	}

	json_object_put(root);
}

/*
 * One rule per line (grammar in acl_engine.h):
 *   <access> <object-glob> <method-glob> [confirm] [# rationale]
 * Blank lines and leading-'#' comment lines are ignored. A malformed line is
 * warned about and skipped -- never partially applied, because "the parser
 * accepted half a rule" would silently change what the AI may do.
 * 一行一条规则(语法见 acl_engine.h):
 *   <access> <object-glob> <method-glob> [confirm] [# 说明]
 * 空行与 '#' 开头的注释行忽略。格式错误的行告警并跳过 —— 绝不部分生效,
 * 因为"解析器只吃下了半条规则"会悄悄改变 AI 的权限。
 */
static char *next_tok(char **pp)
{
	char *s = *pp, *e;

	while (*s == ' ' || *s == '\t' || *s == '\r')
		s++;
	if (!*s) {
		*pp = s;
		return NULL;
	}

	e = s;
	while (*e && *e != ' ' && *e != '\t' && *e != '\r')
		e++;
	if (*e)
		*e++ = '\0';
	*pp = e;
	return s;
}

static void parse_acl_line(struct mcp_acl_table *t, char *line,
			   enum mcp_source src, const char *path,
			   unsigned int lineno)
{
	char *p = line, *hash, *acc_s, *obj, *meth, *extra, *rat = NULL;
	enum mcp_access access;
	bool confirm = false;
	struct mcp_acl_rule *r;

	hash = strchr(line, '#');
	if (hash) {
		*hash = '\0';
		rat = hash + 1;
		while (*rat == ' ' || *rat == '\t')
			rat++;
		if (!*rat)
			rat = NULL;
	}

	acc_s = next_tok(&p);
	if (!acc_s)	/* blank line or comment-only line */
		return;

	obj = next_tok(&p);
	meth = next_tok(&p);
	if (!obj || !meth) {
		MCP_WARN("ACL %s:%u: expected '<access> <object> <method>', skipped",
			 path, lineno);
		t->parse_errors++;
		return;
	}

	if (!strcmp(acc_s, "read"))
		access = MCP_ACCESS_READ;
	else if (!strcmp(acc_s, "write"))
		access = MCP_ACCESS_WRITE;
	else if (!strcmp(acc_s, "deny"))
		access = MCP_ACCESS_DENY;
	else {
		MCP_WARN("ACL %s:%u: unknown access '%s', skipped", path, lineno,
			 acc_s);
		t->parse_errors++;
		return;
	}

	extra = next_tok(&p);
	if (extra) {
		if (strcmp(extra, "confirm") != 0) {
			MCP_WARN("ACL %s:%u: unexpected token '%s', skipped", path,
				 lineno, extra);
			t->parse_errors++;
			return;
		}
		confirm = true;
		if (next_tok(&p)) {
			MCP_WARN("ACL %s:%u: trailing token after 'confirm', skipped",
				 path, lineno);
			t->parse_errors++;
			return;
		}
	}

	r = rule_make(obj, meth, access, confirm, rat, path);
	if (r)
		rule_append(t, layer_for(src, access, confirm, false), r);
}

static void load_acl_file(struct mcp_acl_table *t, const char *path,
			  enum mcp_source src, char *errbuf, size_t errlen)
{
	char *text, *line, *next;
	size_t len = 0;
	unsigned int lineno = 0;

	text = mcp_read_file(path, MCP_MAX_CONFIG_FILE, &len);
	if (!text) {
		MCP_WARN("cannot read ACL file %s: %s", path, strerror(errno));
		t->parse_errors++;
		if (errbuf && errlen)
			snprintf(errbuf, errlen, "cannot read %s", path);
		return;
	}

	for (line = text; line && *line; line = next) {
		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		lineno++;
		parse_acl_line(t, line, src, path, lineno);
	}

	free(text);
}

static bool name_is_json(const char *name)
{
	size_t n = strlen(name);

	return n > 5 && strcmp(name + n - 5, ".json") == 0;
}

static bool name_is_acl(const char *name)
{
	size_t n = strlen(name);

	return n > 4 && strcmp(name + n - 4, ".acl") == 0;
}

static int name_cmp(const void *a, const void *b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static char **dir_names_sorted(const char *dir, size_t *count_out)
{
	struct dirent *de;
	DIR *d;
	char **names = NULL;
	size_t n = 0, cap = 0;

	*count_out = 0;
	d = opendir(dir);
	if (!d) {
		/* Absent directory is normal: a fresh install has no auto rules.
		 * 目录不存在是正常的:全新安装还没有 auto 规则。 */
		if (errno != ENOENT && errno != ENOTDIR)
			MCP_WARN("cannot open ACL directory %s: %s", dir,
				 strerror(errno));
		return NULL;
	}

	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;

		if (n == cap) {
			size_t ncap = cap ? cap * 2 : 16;
			char **tmp = realloc(names, ncap * sizeof(*names));

			if (!tmp)
				break;
			names = tmp;
			cap = ncap;
		}

		names[n] = strdup(de->d_name);
		if (names[n])
			n++;
	}

	closedir(d);

	/*
	 * [Why sort / 为何排序] Inside a layer the first matching rule wins, so
	 * the order files are visited is part of the semantics. readdir() order
	 * is filesystem-dependent -- sorting by name makes the rule set the same
	 * on every device and in every test fixture.
	 * 同一层里先匹配者胜,因此访问文件的顺序本身就是语义的一部分。
	 * readdir() 的顺序取决于文件系统 —— 按名称排序后,每台设备与每个测试夹具
	 * 上的规则集都一致。
	 */
	if (n > 0)
		qsort(names, n, sizeof(*names), name_cmp);

	*count_out = n;
	return names;
}

static void dir_names_free(char **names, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		free(names[i]);
	free(names);
}

static void load_dir(struct mcp_acl_table *t, const char *dir,
		     enum mcp_source src, int depth, char *errbuf, size_t errlen)
{
	char **names;
	size_t n = 0, i;

	names = dir_names_sorted(dir, &n);
	for (i = 0; i < n; i++) {
		char *path = mcp_path_join(dir, names[i]);

		if (path) {
			/* .acl is the primary human-maintained format; .json is
			 * kept readable so existing rule libraries do not break
			 * on upgrade.  .acl 是主要的人工维护格式;.json 保持可读,
			 * 避免已有规则库因升级失效。 */
			if (name_is_acl(names[i]))
				load_acl_file(t, path, src, errbuf, errlen);
			else if (name_is_json(names[i]))
				load_json_file(t, path, src, errbuf, errlen);
			else if (depth < ACL_DIR_MAX_DEPTH) {
				struct stat st;

				/* A rule library is a directory: auto/<lib>/.
				 * 规则库就是一个目录:auto/<库名>/。 */
				if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
					load_dir(t, path, src, depth + 1, errbuf,
						 errlen);
			}
			free(path);
		}
	}
	dir_names_free(names, n);
}

#define ACL_MANIFEST_NAME "libraries.conf"

struct acl_lib_ref {
	char *name;
	bool fallback;
};

/* Library names become directory names under acl/auto/, so the manifest must
 * not accept anything that could escape the directory or be hidden by the
 * dot-file skip. 库名会成为 acl/auto/ 下的目录名,因此清单不能接受任何可能
 * 越出该目录、或被点号文件跳过规则隐藏的名字。 */
static bool library_name_valid(const char *s)
{
	const char *p;

	if (!s || !*s)
		return false;
	if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
	      (*s >= '0' && *s <= '9')))
		return false;
	for (p = s; *p; p++) {
		char c = *p;

		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
			continue;
		return false;
	}
	return true;
}

static void load_auto_library(struct mcp_acl_table *t, const char *auto_dir,
			      const char *name, char *errbuf, size_t errlen)
{
	char *path = mcp_path_join(auto_dir, name);
	struct stat st;

	if (!path)
		return;
	if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
		MCP_WARN("ACL library '%s' referenced by %s is missing",
			 name, ACL_MANIFEST_NAME);
		t->parse_errors++;
		if (errbuf && errlen)
			snprintf(errbuf, errlen, "missing library %s", name);
		free(path);
		return;
	}
	load_dir(t, path, MCP_SOURCE_AUTO, 1, errbuf, errlen);
	free(path);
}

/*
 * [Why the manifest lives in auto_dir / 为什么清单放在 auto_dir] The manifest is
 * itself a rule-directory file, so the same inotify watch and reload path
 * picks it up with no extra machinery. It only affects auto libraries: core
 * deny/confirm layers still outrank them by construction.
 * 清单本身就是规则目录里的文件,因此同一条 inotify 监听与重载路径就能覆盖它,
 * 无需额外机制。它只影响 auto 库:core deny/confirm 层在构造上仍然优先。
 */
static void load_auto_dir(struct mcp_acl_table *t, const char *dir,
			  char *errbuf, size_t errlen)
{
	char **names;
	size_t n = 0, i;
	char *mpath;
	struct stat st;
	bool has_manifest = false;

	names = dir_names_sorted(dir, &n);

	/* Top-level rule files first, sorted by name, then libraries. */
	for (i = 0; i < n; i++) {
		char *path;

		if (!name_is_acl(names[i]) && !name_is_json(names[i]))
			continue;
		path = mcp_path_join(dir, names[i]);
		if (!path)
			continue;
		if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
			free(path);
			continue;
		}
		if (name_is_acl(names[i]))
			load_acl_file(t, path, MCP_SOURCE_AUTO, errbuf, errlen);
		else
			load_json_file(t, path, MCP_SOURCE_AUTO, errbuf, errlen);
		free(path);
	}

	mpath = mcp_path_join(dir, ACL_MANIFEST_NAME);
	if (mpath && stat(mpath, &st) == 0 && S_ISREG(st.st_mode))
		has_manifest = true;

	if (has_manifest) {
		char *text = mcp_read_file(mpath, MCP_MAX_CONFIG_FILE, NULL);

		if (!text) {
			MCP_WARN("cannot read %s: %s", mpath, strerror(errno));
			t->parse_errors++;
			if (errbuf && errlen)
				snprintf(errbuf, errlen, "cannot read %s", mpath);
		} else {
			struct acl_lib_ref *refs = NULL;
			size_t nrefs = 0, cap = 0, k;
			char *line, *next;
			unsigned int lineno = 0;
			int pass;

			for (line = text; line && *line; line = next) {
				char *p = line, *mode, *name, *extra, *hash;
				bool fallback, dup = false;

				next = strchr(line, '\n');
				if (next)
					*next++ = '\0';
				lineno++;
				hash = strchr(line, '#');
				if (hash)
					*hash = '\0';

				mode = next_tok(&p);
				if (!mode)
					continue;
				name = next_tok(&p);
				extra = next_tok(&p);
				if (!name || extra) {
					MCP_WARN("libraries.conf:%u: expected '<primary|fallback> <library>', skipped",
						 lineno);
					t->parse_errors++;
					continue;
				}
				if (!strcmp(mode, "primary"))
					fallback = false;
				else if (!strcmp(mode, "fallback"))
					fallback = true;
				else {
					MCP_WARN("libraries.conf:%u: unknown mode '%s', skipped",
						 lineno, mode);
					t->parse_errors++;
					continue;
				}
				if (!library_name_valid(name)) {
					MCP_WARN("libraries.conf:%u: invalid library name '%s', skipped",
						 lineno, name);
					t->parse_errors++;
					continue;
				}
				for (k = 0; k < nrefs; k++) {
					if (!strcmp(refs[k].name, name)) {
						dup = true;
						break;
					}
				}
				if (dup) {
					MCP_WARN("libraries.conf:%u: duplicate library '%s', skipped",
						 lineno, name);
					t->parse_errors++;
					continue;
				}
				if (nrefs == cap) {
					size_t ncap = cap ? cap * 2 : 8;
					struct acl_lib_ref *tmp =
						realloc(refs, ncap * sizeof(*refs));

					if (!tmp)
						break;
					refs = tmp;
					cap = ncap;
				}
				refs[nrefs].name = strdup(name);
				if (!refs[nrefs].name)
					continue;
				refs[nrefs].fallback = fallback;
				nrefs++;
			}
			free(text);

			for (pass = 0; pass < 2; pass++) {
				for (k = 0; k < nrefs; k++) {
					if ((int)refs[k].fallback != pass)
						continue;
					load_auto_library(t, dir, refs[k].name,
							  errbuf, errlen);
				}
			}
			for (k = 0; k < nrefs; k++)
				free(refs[k].name);
			free(refs);
		}
	} else {
		/* Legacy mode: every subdirectory is a library, loaded in sorted
		 * name order. 兼容模式:每个子目录都是一个库,按名称排序加载。 */
		for (i = 0; i < n; i++) {
			char *path = mcp_path_join(dir, names[i]);

			if (!path)
				continue;
			if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
				load_dir(t, path, MCP_SOURCE_AUTO, 1, errbuf,
					 errlen);
			free(path);
		}
	}

	free(mpath);
	dir_names_free(names, n);
}

struct mcp_acl_table *mcp_acl_load(const char *core_dir, const char *auto_dir,
				   char *errbuf, size_t errlen)
{
	struct mcp_acl_table *t;
	int i;

	if (errbuf && errlen)
		errbuf[0] = '\0';

	t = calloc(1, sizeof(*t));
	if (!t)
		return NULL;

	/* Load auto first, then core, purely so that log output reads in
	 * priority order; table contents do not depend on load order.
	 * 先 auto 后 core,只为让日志按优先级顺序阅读;表内容与加载顺序无关。 */
	if (auto_dir)
		load_auto_dir(t, auto_dir, errbuf, errlen);
	if (core_dir)
		load_dir(t, core_dir, MCP_SOURCE_CORE, 0, errbuf, errlen);

	for (i = 0; i < MCP_ACL_LAYER_COUNT; i++)
		MCP_DBG("acl layer %-12s : %u rule(s)", mcp_acl_layer_name((enum mcp_acl_layer)i),
			t->counts[i]);

	return t;
}

void mcp_acl_check(const struct mcp_acl_table *t, const char *object,
		   const char *method, struct mcp_acl_decision *out)
{
	int layer;

	memset(out, 0, sizeof(*out));

	/* Default deny. */
	out->access = MCP_ACCESS_DENY;
	out->layer = MCP_ACL_LAYER_CORE_DENY;

	if (!t || !object || !*object || !method || !*method)
		return;

	for (layer = 0; layer < MCP_ACL_LAYER_COUNT; layer++) {
		const struct mcp_acl_rule *r;

		for (r = t->layers[layer]; r; r = r->next) {
			if (!mcp_glob_match(r->object_pat, object))
				continue;
			if (!mcp_glob_match(r->method_pat, method))
				continue;

			out->access = r->access;
			out->confirm = r->confirm;
			out->layer = (enum mcp_acl_layer)layer;
			out->rule = r;
			return;
		}
	}
}

void mcp_acl_print(const struct mcp_acl_table *t, FILE *out)
{
	int layer;

	if (!t || !out)
		return;

	for (layer = 0; layer < MCP_ACL_LAYER_COUNT; layer++) {
		const struct mcp_acl_rule *r;

		for (r = t->layers[layer]; r; r = r->next) {
			fprintf(out, "  %-12s %-5s %-30s %-22s%s",
				mcp_acl_layer_name((enum mcp_acl_layer)layer),
				mcp_access_name(r->access), r->object_pat,
				r->method_pat, r->confirm ? " confirm" : "");
			if (r->rationale)
				fprintf(out, "  # %s", r->rationale);
			fputc('\n', out);
		}
	}
}
