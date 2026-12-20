/*
 * plugins_loader.c - load declarative plugin tool definitions
 * 加载声明式插件工具定义
 *
 * A plugin file is deliberately dumb: it names tools, gives each a schema and
 * says which ubus method it maps to. There is no code in it, so loading one
 * cannot execute anything -- the worst a broken file can do is add a tool that
 * fails at call time, and the generic tools remain available.
 * 插件文件刻意保持"笨":只列工具名、给每个工具一个 schema、说明它映射到哪个
 * ubus 方法。里面没有代码,因此加载它不会执行任何东西 —— 一个坏文件最坏只是加
 * 入一个调用时失败的工具有通用工具仍可用。
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp_log.h"
#include "mcp_util.h"
#include "plugins_loader.h"

static void tool_free(struct mcp_plugin_tool *t)
{
	if (!t)
		return;

	free(t->name);
	free(t->plugin);
	free(t->short_name);
	free(t->title);
	free(t->description);
	free(t->schema_json);
	free(t->ubus_object);
	free(t->ubus_method);
	free(t);
}

/* [Safety / 安全] A public tool name may only contain these characters. It is
 * matched against ACL methods and appears in tools/list, so anything exotic is
 * a malformed declaration rather than a legitimate one.
 * 公开工具名只允许这些字符。它要与 ACL 方法名匹配并出现在 tools/list 中,
 * 因此任何花哨字符都是畸形声明,而不是合法声明。 */
static bool name_ok(const char *s)
{
	if (!s || !*s)
		return false;

	for (; *s; s++) {
		char c = *s;

		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')
			continue;

		return false;
	}

	return true;
}

static const char *str_field(json_object *o, const char *key)
{
	json_object *v = NULL;

	if (!o || !json_object_object_get_ex(o, key, &v) || !v ||
	    !json_object_is_type(v, json_type_string))
		return NULL;

	return json_object_get_string(v);
}

/* Parse one plugin file and append its tools. Returns the number added. */
static unsigned int load_one_file(const char *path, struct mcp_plugin_table *t,
				  char *errbuf, size_t errlen)
{
	json_object *root = NULL, *tools = NULL;
	const char *pname, *pdesc;
	unsigned int added = 0;
	size_t i, n;

	root = json_object_from_file(path);
	if (!root || !json_object_is_type(root, json_type_object)) {
		snprintf(errbuf, errlen, "%s: not a JSON object", path);
		if (root)
			json_object_put(root);
		return 0;
	}

	pname = str_field(root, "name");
	pdesc = str_field(root, "description");

	if (!name_ok(pname)) {
		snprintf(errbuf, errlen, "%s: missing or malformed \"name\"", path);
		json_object_put(root);
		return 0;
	}

	if (!json_object_object_get_ex(root, "tools", &tools) || !tools ||
	    !json_object_is_type(tools, json_type_array)) {
		snprintf(errbuf, errlen, "%s: \"tools\" must be an array", path);
		json_object_put(root);
		return 0;
	}

	n = (size_t)json_object_array_length(tools);

	for (i = 0; i < n; i++) {
		json_object *ti = json_object_array_get_idx(tools, i);
		json_object *ubus = NULL, *schema = NULL;
		struct mcp_plugin_tool *pt;
		const char *tname, *tdesc, *uobj, *umeth, *ttitle;
		char full[192];

		if (!ti || !json_object_is_type(ti, json_type_object))
			continue;

		tname = str_field(ti, "name");
		tdesc = str_field(ti, "description");

		if (!name_ok(tname) || !tdesc) {
			MCP_WARN("%s: tool %zu skipped: needs name and description",
				 path, i);
			continue;
		}

		if (!json_object_object_get_ex(ti, "ubus", &ubus) || !ubus ||
		    !json_object_is_type(ubus, json_type_object)) {
			MCP_WARN("%s: tool %s skipped: needs a ubus mapping", path,
				 tname);
			continue;
		}

		uobj = str_field(ubus, "object");
		umeth = str_field(ubus, "method");

		if (!name_ok(uobj) || !name_ok(umeth)) {
			MCP_WARN("%s: tool %s skipped: malformed ubus object/method",
				 path, tname);
			continue;
		}

		snprintf(full, sizeof(full), "%s.%s", pname, tname);

		/* A duplicate would make the ACL method ambiguous.
		 * 重名会让 ACL 方法名产生歧义。 */
		if (mcp_plugins_find(t, full)) {
			MCP_WARN("%s: duplicate tool name %s", path, full);
			continue;
		}

		pt = calloc(1, sizeof(*pt));
		if (!pt)
			break;

		pt->name = strdup(full);
		pt->plugin = strdup(pname);
		pt->short_name = strdup(tname);
		ttitle = str_field(ti, "title");
		pt->title = ttitle ? strdup(ttitle) : NULL;
		pt->description = strdup(tdesc);
		pt->ubus_object = strdup(uobj);
		pt->ubus_method = strdup(umeth);

		{
			json_object *ro = NULL;

			if (json_object_object_get_ex(ti, "readonly", &ro) && ro)
				pt->readonly = json_object_get_boolean(ro);
		}

		/* The schema is optional; a tool with no arguments gets an empty
		 * object schema. Serialised defensively: a malformed schema must
		 * not take the whole plugin down.
		 * schema 可选;无参工具得到一个空对象 schema。序列化是防御式的:
		 * 一个畸形 schema 不该把整个插件拖垮。 */
		if (json_object_object_get_ex(ti, "schema", &schema) && schema) {
			pt->schema_json = strdup(json_object_to_json_string(schema));
		} else {
			pt->schema_json = strdup("{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}");
		}

		if (!pt->name || !pt->plugin || !pt->short_name ||
		    !pt->description || !pt->ubus_object || !pt->ubus_method ||
		    !pt->schema_json) {
			tool_free(pt);
			break;
		}

		pt->next = t->head;
		t->head = pt;
		t->count++;
		added++;
	}

	/* `pdesc` is kept only for the log line: it documents the plugin as a
	 * whole, and a reader scanning the log should be able to tell which
	 * package contributed what.
	 * pdesc 只用于日志:它说明整个插件,扫日志的人应能看出哪个包贡献了什么。 */
	if (added)
		MCP_NOTE("plugin %s: %u tool(s) loaded%s%s", pname, added,
			 pdesc ? " - " : "", pdesc ? pdesc : "");

	json_object_put(root);
	return added;
}

struct mcp_plugin_table *mcp_plugins_load(const char *dir, char *errbuf,
						   size_t errlen)
{
	struct mcp_plugin_table *t;
	struct dirent *de;
	DIR *d;

	t = calloc(1, sizeof(*t));
	if (!t)
		return NULL;

	if (!dir || !*dir)
		return t;

	d = opendir(dir);
	if (!d)
		return t;	/* no plugins yet is the normal case */

	while ((de = readdir(d)) != NULL) {
		char *path;
		size_t len;

		if (de->d_name[0] == '.')
			continue;

		len = strlen(de->d_name);
		if (len < 5 || strcmp(de->d_name + len - 5, ".json") != 0)
			continue;

		path = mcp_path_join(dir, de->d_name);
		if (!path)
			break;

		load_one_file(path, t, errbuf, errlen);
		free(path);
	}

	closedir(d);

	return t;
}

void mcp_plugins_free(struct mcp_plugin_table *t)
{
	struct mcp_plugin_tool *p, *next;

	if (!t)
		return;

	for (p = t->head; p; p = next) {
		next = p->next;
		tool_free(p);
	}

	free(t);
}

const struct mcp_plugin_tool *mcp_plugins_find(const struct mcp_plugin_table *t,
					       const char *name)
{
	const struct mcp_plugin_tool *p;

	if (!t || !name)
		return NULL;

	for (p = t->head; p; p = p->next)
		if (strcmp(p->name, name) == 0)
			return p;

	return NULL;
}

unsigned int mcp_plugins_append_list(const struct mcp_plugin_table *t,
				     json_object *tools_array)
{
	const struct mcp_plugin_tool *p;
	unsigned int added = 0;

	if (!t || !tools_array)
		return 0;

	for (p = t->head; p; p = p->next) {
		json_object *obj = json_object_new_object();
		json_object *schema = json_tokener_parse(p->schema_json);

		if (!obj)
			break;

		json_object_object_add(obj, "name", json_object_new_string(p->name));
		if (p->title)
			json_object_object_add(obj, "title",
					       json_object_new_string(p->title));
		json_object_object_add(obj, "description",
				       json_object_new_string(p->description));

		/* [Precedence / 优先级] The namespace makes it obvious at a glance
		 * that this is a dedicated tool, and the description says to prefer
		 * it -- but the generic ubus_call remains listed and usable.
		 * 命名空间让人一眼认出这是专用工具,描述里也提示优先用它 ——
		 * 但通用的 ubus_call 仍在列表里且可用。 */
		json_object_object_add(obj, "inputSchema",
				       (schema && json_object_is_type(schema, json_type_object))
					       ? schema
					       : json_object_new_object());

		json_object_array_add(tools_array, obj);
		added++;
	}

	return added;
}
