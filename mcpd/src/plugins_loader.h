/*
 * plugins_loader.h - declarative plugin tools / 声明式插件工具
 *
 * [Role / 角色] mcpd is the aggregating entry point for MCP on this router,
 * not its sole tool provider. A package that knows its own domain better than
 * any generic verb can declare dedicated tools; mcpd loads them and exposes
 * them alongside the generic ubus/uci ones.
 * mcpd 是这台路由器上 MCP 的聚合入口,而非唯一的工具提供者。比任何通用动词更
 * 懂自己领域的软件包可以声明专用工具;mcpd 加载它们,与通用 ubus/uci 工具并列
 * 暴露。
 *
 * [Form A vs B / 形态 A 与 B] This file implements FORM A: the plugin declares
 * a tool and mcpd EXECUTES it (today: as a ubus call). The tool therefore goes
 * through mcpd's ACL engine like any other. Form B -- proxying a plugin's own
 * MCP server process -- is deliberately NOT implemented: it would hand
 * execution to a process mcpd does not control, and with it the single-source
 * authorization model. The door is kept open: the tool struct carries the
 * plugin identity, so a future proxy backend can hang off the same table.
 * 本文件实现**形态 A**:插件声明工具,mcpd 执行(目前是转成 ubus 调用)。因此该
 * 工具与其它工具一样经过 mcpd 的 ACL 引擎。**形态 B** —— 代理插件自己的 MCP
 * 服务器进程 —— 刻意不实现:那会把执行权交给 mcpd 控制不了的进程,并连带丢掉
 * "唯一授权来源"的模型。门留着:工具结构体带插件身份,未来代理后端可以挂在同一
 * 张表上。
 *
 * [Precedence / 优先级] Plugin tools are a RECOMMENDATION, never a
 * substitution: the generic ubus/uci tools stay available. Hiding them would
 * make one broken plugin render the router unusable to the AI.
 * 插件工具是**推荐**,绝不是**替代**:通用 ubus/uci 工具始终可用。把它们藏起来
 * 会让一个坏掉的插件把整台路由器变成 AI 不可操作。
 */
#ifndef MCPD_PLUGINS_LOADER_H
#define MCPD_PLUGINS_LOADER_H

#include <stdbool.h>
#include <stddef.h>

#include <json-c/json.h>

struct mcp_plugin_tool {
	char *name;		/* full public name: "<plugin>.<tool>" */
	char *plugin;		/* plugin name -> ACL object "plugin.<plugin>" */
	char *short_name;	/* tool name -> ACL method */
	char *title;
	char *description;
	char *schema_json;	/* input schema, as JSON text */
	char *ubus_object;	/* what the tool actually calls */
	char *ubus_method;
	/* [ACL level / ACL 级别] Declared read-only tools only need READ; the
	 * default is the conservative one (a write-level check) so a plugin
	 * cannot under-state the permission its tool needs by omission.
	 * 声明只读的工具只需 READ;缺省取保守值(写级别),使插件无法靠省略字段
	 * 低估自己工具所需的权限。 */
	bool readonly;
	struct mcp_plugin_tool *next;
};

struct mcp_plugin_table {
	struct mcp_plugin_tool *head;
	unsigned int count;
};

/*
 * Load every *.json under `dir`. A missing directory is normal (no plugin
 * ships a tool declaration yet) and yields an empty table, not an error.
 * 加载 `dir` 下所有 *.json。目录不存在是正常的(还没有插件声明工具),得到空表,
 * 不是错误。
 */
struct mcp_plugin_table *mcp_plugins_load(const char *dir, char *errbuf,
						   size_t errlen);

void mcp_plugins_free(struct mcp_plugin_table *t);

const struct mcp_plugin_tool *mcp_plugins_find(const struct mcp_plugin_table *t,
					       const char *name);

/* Append the plugin tools to a tools/list "tools" array (already holds the
 * built-in ones). Returns the number appended.
 * 把插件工具追加到 tools/list 的数组(里面已有内置工具)。返回追加的条数。 */
unsigned int mcp_plugins_append_list(const struct mcp_plugin_table *t,
				     json_object *tools_array);

#endif /* MCPD_PLUGINS_LOADER_H */
