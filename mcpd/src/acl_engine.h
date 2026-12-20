/*
 * acl_engine.h - the single source of authorization truth / 唯一授权依据
 *
 * [Security model / 安全模型] hints only shape what the AI *understands*; this
 * module alone decides what the AI may *do*. The priority order is encoded in
 * the layer enum, so it cannot be silently changed by reordering an if-chain.
 * hints 只影响 AI 的**理解**,只有本模块决定 AI 的**权力**。优先级顺序被固化成
 * 层枚举,不会因为某天调换了 if 顺序而悄悄改变。
 */
#ifndef MCPD_ACL_ENGINE_H
#define MCPD_ACL_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "mcp_types.h"

enum mcp_access {
	MCP_ACCESS_DENY = 0,	/* 拒绝,且不可被任何 allow 覆盖 */
	MCP_ACCESS_READ = 1,	/* 只读放行                     */
	MCP_ACCESS_WRITE = 2,	/* 可写放行                     */
};

/*
 * Evaluation walks layers in this exact order and stops at the first match.
 * 评估严格按此顺序逐层扫描,命中即停。
 */
enum mcp_acl_layer {
	MCP_ACL_LAYER_CORE_DENY = 0,	/* any deny, any source: highest   */
	MCP_ACL_LAYER_CORE_CONFIRM,	/* core confirm beats auto allow   */
	MCP_ACL_LAYER_AUTO,		/* user-approved auto rules        */
	MCP_ACL_LAYER_CORE_ALLOW,	/* core plain allow                */
	MCP_ACL_LAYER_COUNT,
};

struct mcp_acl_rule {
	char *object_pat;	/* glob: '*' and '?'               */
	char *method_pat;	/* glob                            */
	enum mcp_access access;
	bool confirm;		/* needs an explicit user confirmation */
	char *rationale;	/* human-readable, also used in audit logs */
	char *src_path;		/* originating file, for reload diagnosis */
	struct mcp_acl_rule *next;
};

struct mcp_acl_table {
	struct mcp_acl_rule *layers[MCP_ACL_LAYER_COUNT];
	unsigned int counts[MCP_ACL_LAYER_COUNT];
	unsigned int generation;
	/* Malformed lines / unreadable files seen while loading. Surfaced by
	 * `mcpd --check-acl` so an import cannot silently drop half a rule file.
	 * 加载时遇到的格式错误行 / 不可读文件。由 `mcpd --check-acl` 展示,
	 * 以免导入时悄悄丢掉半份规则文件。 */
	unsigned int parse_errors;
};

struct mcp_acl_decision {
	enum mcp_access access;
	bool confirm;
	enum mcp_acl_layer layer;
	const struct mcp_acl_rule *rule;	/* NULL when nothing matched */
};

/*
 * ACL rule file formats.
 *
 * .acl (primary, one rule per line):
 *   <access> <object-glob> <method-glob> [confirm] [# rationale]
 *   access is read | write | deny.  '#' starts a rationale/comment.  Blank
 *   lines and '#'-only lines are ignored.  Lines that do not parse are warned
 *   about and skipped.
 *
 * .json (legacy, still read):
 *   {"rules":[{"match":{"object":"..","method":".."},"access":"..",
 *              "confirm":true,"rationale":".."}],"deny":[...]}
 *
 * [Why two formats / 为何两种格式] The one-line form gives a rule exactly one
 * line in a diff, which is what a shared rule repository needs; the JSON reader
 * stays so existing rule libraries keep working.
 * 一行一条让每条规则在 diff 里恰好占一行,这是共享规则库需要的;JSON 读取保留,
 * 使已有规则库继续可用。
 *
 * [Layout / 布局] *.acl and *.json directly under core_dir / auto_dir, plus
 * subdirectories for imported rule libraries (auto/<library>/<file>.acl), up to
 * ACL_DIR_MAX_DEPTH levels deep. Entries are processed in sorted name order so
 * the rule order (which matters: first match in a layer wins) is the same on
 * every system instead of depending on readdir() order.
 * core_dir 与 auto_dir 下的 *.acl、*.json,以及用于导入规则库的子目录
 * (auto/<库名>/<文件>.acl),最多 ACL_DIR_MAX_DEPTH 层。条目按名称排序后处理,
 * 使层内规则顺序(同一层里先匹配先赢)在所有系统上一致,而不是取决于
 * readdir() 顺序。
 *
 * [Library reference order / 规则库引用顺序] auto_dir/libraries.conf may
 * explicitly list which libraries are loaded, and in which order:
 *   primary  <library-name>
 *   fallback <library-name>
 * All primary libraries are loaded first, in listed order; fallback libraries
 * are loaded after them, also in listed order. Since the first match in a
 * layer wins, an earlier referenced library overrides a later one in the same
 * layer. Unlisted libraries are ignored once the file exists. Without the
 * file every subdirectory is loaded in sorted name order (legacy behaviour).
 * auto_dir/libraries.conf 可以显式列出要加载的规则库及其顺序:
 *   primary  <库名>   # 优先匹配
 *   fallback <库名>   # 候补匹配
 * 先加载全部 primary 库(按列出顺序),再加载 fallback 库(同样按列出顺序)。
 * 由于同层先匹配先赢,排在前面引用的库会覆盖同层排在后面的库。存在该文件时,
 * 未被列出的库不加载;没有该文件时按名称排序加载所有子目录(兼容旧行为)。
 * (deny 与 core confirm 仍按层提升,不会被同层库顺序改变。)
 *
 * Load every *.acl and *.json under core_dir and auto_dir and build a fresh
 * table.  A missing directory is not an error (a system may have no auto rules
 * yet).  Returns NULL only when the table cannot be allocated at all.
 * 加载 core_dir 与 auto_dir 下的全部 *.acl 与 *.json 并构造新表。目录不存在不算
 * 错误(系统可能还没有 auto 规则)。仅在完全无法分配时返回 NULL。
 */
struct mcp_acl_table *mcp_acl_load(const char *core_dir, const char *auto_dir,
				   char *errbuf, size_t errlen);

void mcp_acl_free(struct mcp_acl_table *t);

/*
 * Decide access for (object, method).
 *
 * [Invariant / 不变量] Default is DENY. Forgetting a rule can only make the AI
 * less capable, never more. Adding a new ubus object or a new tool therefore
 * cannot silently open a hole.
 * 默认拒绝。漏写规则的后果只是"AI 用不了",绝不会是"AI 拿到了未授权能力";
 * 因此新增 ubus 对象或新增工具都不可能悄悄开出安全洞。
 */
void mcp_acl_check(const struct mcp_acl_table *t, const char *object,
		   const char *method, struct mcp_acl_decision *out);

/* Human-readable dump of every rule in the table, grouped by layer. Used by
 * `mcpd --check-acl` so an operator can review exactly what will be imported.
 * 按层打印表中的全部规则。供 `mcpd --check-acl` 使用,让运维逐行核对将要
 * 导入的规则。 */
void mcp_acl_print(const struct mcp_acl_table *t, FILE *out);

const char *mcp_acl_layer_name(enum mcp_acl_layer l);
const char *mcp_access_name(enum mcp_access a);

#endif /* MCPD_ACL_ENGINE_H */
