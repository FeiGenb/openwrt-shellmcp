/*
 * hints_loader.h - optional semantic overlay / 可选的语义叠加层
 *
 * [Boundary / 边界] Hints change what the AI UNDERSTANDS, never what it may DO.
 * The ACL engine is the only source of authorization truth; nothing in this
 * file may be consulted to make a permission decision.
 * hints 只改变 AI 的**理解**,绝不改变 AI 的**权力**。ACL 引擎是唯一的授权依据;
 * 本文件的任何内容都不得参与权限判定。
 *
 * [Where it shows up / 生效位置] Hints decorate the results of ubus_list and
 * ubus_describe -- they annotate ubus *objects and methods*, so that is where
 * they belong. They do not rewrite tool descriptions.
 * hints 叠加在 ubus_list 与 ubus_describe 的结果上 —— 它们描述的是 ubus
 * **对象与方法**,因此就该出现在那里;它们不改写工具描述。
 */
#ifndef MCPD_HINTS_LOADER_H
#define MCPD_HINTS_LOADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include <json-c/json.h>

#include "mcp_tools.h"	/* struct mcp_annotations */
#include "mcp_types.h"	/* enum mcp_source       */

struct mcp_hint_method {
	char *name;
	char *summary;
	bool has_readonly;
	bool readonly;
	struct mcp_annotations ann;
	struct mcp_hint_method *next;
};

struct mcp_hint_object {
	char *object;		/* exact ubus object name */
	char *summary;
	enum mcp_source source;	/* decided by the directory, not by the file */
	struct mcp_hint_method *methods;
	char *src_path;
	struct mcp_hint_object *next;
};

struct mcp_hint_table {
	struct mcp_hint_object *head;
	unsigned int objects;
	unsigned int methods;
	unsigned int generation;	/* bumped on every reload, for log tracing */
	/* Malformed / unreadable hint files seen while loading. Surfaced by
	 * `mcpd --check-hints`. 加载时遇到的坏文件/不可读文件,由
	 * `mcpd --check-hints` 展示。 */
	unsigned int parse_errors;
};

/*
 * Load every *.json under core_dir then auto_dir.
 *
 * [Precedence / 优先级] auto overrides core per object and per method: an
 * approved auto hint may replace a core summary, but it cannot remove the fact
 * that a method exists.
 * auto 按对象、按方法覆盖 core:已批准的 auto hint 可以替换 core 的说明,
 * 但不能让一个方法凭空消失。
 *
 * A missing directory is normal (a fresh install has no auto hints yet) and is
 * not an error. Returns NULL only if the table cannot be allocated.
 * 目录不存在是正常的(全新安装还没有 auto hints),不算错误。仅在完全无法分配
 * 时返回 NULL。
 */
struct mcp_hint_table *mcp_hints_load(const char *core_dir, const char *auto_dir,
				      char *errbuf, size_t errlen);

void mcp_hints_free(struct mcp_hint_table *t);

/* Human-readable dump for `mcpd --check-hints`. / 供 `--check-hints` 打印。 */
void mcp_hints_print(const struct mcp_hint_table *t, FILE *out);

const struct mcp_hint_object *mcp_hints_find_object(const struct mcp_hint_table *t,
						    const char *object);

const struct mcp_hint_method *mcp_hints_find_method(const struct mcp_hint_object *o,
						    const char *method);

/*
 * Build the "hints" side-map for a ubus_list result:
 *   {"network.interface.wan": {"summary": "...", "source": "core"}, ...}
 * Returns NULL when nothing is annotated, so callers can omit the field
 * entirely rather than emitting an empty object.
 * 为 ubus_list 结果构造 "hints" 旁路映射。没有任何标注时返回 NULL,让调用方
 * 直接省略该字段,而不是输出一个空对象。
 */
json_object *mcp_hints_map_for_objects(const struct mcp_hint_table *t,
				       json_object *object_names);

/*
 * Build the "hint" annotation block for one object (summary + per-method
 * summaries/annotations), or NULL when the object has no hint.
 * 为单个对象构造 "hint" 标注块;该对象没有 hint 时返回 NULL。
 */
json_object *mcp_hints_object_annotation(const struct mcp_hint_table *t,
					 const char *object);

#endif /* MCPD_HINTS_LOADER_H */
