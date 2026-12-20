/*
 * mcp_tools.h - tool registry / 工具注册表
 *
 * [Design / 设计] The whole registry is a compile-time const table living in
 * .rodata: no allocation, no registration step, and `tools/list` can never
 * disagree with what is actually implemented.
 * 整张注册表是编译期常量表,位于只读段:无分配、无注册步骤,
 * 且 tools/list 的输出不可能与实际实现不一致。
 *
 * [Boundary / 边界] Tools do NOT decide permissions. Each handler receives the
 * ACL table through mcp_tool_ctx and asks acl_engine; the registry only
 * describes and dispatches.
 * 工具不决定权限。每个 handler 通过 mcp_tool_ctx 拿到 ACL 表并询问 acl_engine;
 * 注册表只负责描述与分发。
 */
#ifndef MCPD_MCP_TOOLS_H
#define MCPD_MCP_TOOLS_H

#include <stdbool.h>

#include <json-c/json.h>

struct mcp_session;
struct mcp_acl_table;
struct mcp_hint_table;

/*
 * MCP tool annotations, mirroring the 2025-06-18 schema.
 * `valid` is false when hints supplied nothing, in which case the annotations
 * must be omitted from the wire format rather than defaulted.
 * MCP 工具注解,对应 2025-06-18 schema。hints 未提供时 valid 为 false,
 * 此时必须在输出里省略注解,而不是填默认值。
 */
struct mcp_annotations {
	bool valid;
	bool read_only_hint;
	bool destructive_hint;
	bool idempotent_hint;
	bool open_world_hint;
};

/*
 * Coarse classification, used for documentation, ACL shortcuts and to decide
 * which operations need a confirmation round-trip in V2.
 * 粗粒度分类:用于文档、ACL 快捷判定,以及 V2 中判断哪些操作需要确认往返。
 */
enum mcp_tool_class {
	MCP_TOOL_CLASS_READ = 0,
	MCP_TOOL_CLASS_WRITE,
	MCP_TOOL_CLASS_META,
};

struct mcp_tool_ctx {
	struct mcp_session *session;
	struct mcp_acl_table *acl;
	/* Read-only semantic overlay. It may decorate a result; it must never be
	 * consulted for a permission decision.
	 * 只读的语义叠加层。它可以装饰结果,**绝不能**参与权限判定。 */
	struct mcp_hint_table *hints;

	/* Where a meta tool may write an AI-proposed hint. NULL disables writing --
	 * a context that cannot name the directory must not be able to write into
	 * one.
	 * 元工具可写入 AI 提议 hint 的目录。为 NULL 即禁止写入 —— 说不出目录在哪
	 * 的上下文,就不该有写进去的能力。 */
	const char *hints_auto_dir;

	/* Where an AI-proposed ACL rule is staged for a human to approve.
	 * [Critical / 关键] This is NOT the directory mcpd loads rules from: a
	 * proposal here has no effect until a person moves it. That separation is
	 * the whole security property of mcp_propose_acl.
	 * AI 提议的 ACL 规则暂存以待人工批准的目录。**关键**:这不是 mcpd 加载规则的
	 * 目录 —— 放在这里的提议在人手动移动之前不产生任何效果。这条隔离正是
	 * mcp_propose_acl 的全部安全属性所在。 */
	const char *acl_pending_dir;

	/* Identity of the call being dispatched: the public tool name and the raw
	 * arguments. Used ONLY by the confirm gate to stage and verify an approval
	 * request for "that exact call". NULL on paths that do not identify a call
	 * (e.g. resources/read) -- those stay fail-closed.
	 * 正在分派的调用身份:公开工具名与原始参数。**仅**供 confirm 闸门暂存和校验
	 * "那一次具体调用"的审批请求使用。没有调用身份的路径(如 resources/read)
	 * 保持为 NULL,继续 fail-closed。 */
	const char *tool_name;
	const json_object *args;

	/* MCP client name from the initialize handshake; may be NULL. */
	const char *requester;
};

/*
 * Returns 0 on success with *result holding the DOMAIN result (an ordinary
 * JSON value; the MCP content envelope is added by the dispatcher).
 * Returns -1 on execution failure; *error, when set, describes it.
 *
 * [Note / 注意] Per MCP, a tool execution failure is reported inside the
 * result as isError=true -- NOT as a JSON-RPC error. Unknown tools and invalid
 * arguments are protocol errors and do become JSON-RPC errors; that split is
 * handled by mcp_protocol.c, not here.
 * 按 MCP 规定,工具执行失败用结果内的 isError=true 表达,**不是** JSON-RPC 错误。
 * 未知工具与参数非法属于协议错误,才走 JSON-RPC 错误;该分流由
 * mcp_protocol.c 负责,不在本层。
 */
typedef int (*mcp_tool_handler_fn)(struct mcp_tool_ctx *ctx, json_object *args,
				   json_object **result, json_object **error);

struct mcp_tool {
	const char *name;
	const char *title;
	const char *description;
	/* Static JSON text in .rodata; parsed on demand, not at startup. */
	const char *input_schema;
	enum mcp_tool_class class;
	struct mcp_annotations annotations;
	mcp_tool_handler_fn handler;
};

/* Linear scan over ~11 entries: faster than any hash lookup at this size.
 * 在约 11 个条目上线性扫描:这个规模下比任何哈希查找都快。 */
const struct mcp_tool *mcp_tool_find(const char *name);

/* Number of registered tools. */
unsigned int mcp_tools_count(void);

/* Build the "tools" array for tools/list, applying hint overlays.
 * 构造 tools/list 的 "tools" 数组,并叠加 hints。 */
json_object *mcp_tools_build_list(void);

/* Invalidate the cached parsed-schema array (called after a hints reload). */
void mcp_tools_invalidate_cache(void);

/*
 * Wrap a domain result into the MCP tool-result envelope:
 * {"content":[{"type":"text","text":"<compact JSON>"}], "isError":false}
 * The domain value ownership is consumed.
 * 把领域结果包装成 MCP 工具结果信封;领域值的所有权被消费。
 */
json_object *mcp_tools_wrap_result(json_object *domain);

/* Wrap an execution error into {"content":[...],"isError":true}. */
json_object *mcp_tools_wrap_error(json_object *error);

/*
 * Ask the ACL engine whether (object, method) may be used at `need` level, and
 * turn a refusal into a ready-to-emit error object.
 * Returns 0 when allowed; -1 when refused, with *error set.
 *
 * [Intent / 意图] Exported so the resource layer enforces exactly the same gate
 * as the tool layer -- two independent checks would eventually drift apart.
 * 导出以便资源层使用与工具层完全相同的门禁 —— 两套独立检查迟早会走偏。
 *
 * [Note / 注意] A NULL ctx or NULL ctx->acl means "no policy", which fails
 * closed. A confirm-gated match is also refused, because V1 has no way to run
 * the confirmation round-trip.
 * ctx 或其 acl 为 NULL 表示"没有策略",按失败关闭处理。命中 confirm 规则同样
 * 拒绝,因为 V1 无法完成确认往返。
 */
int mcp_tools_acl_require(struct mcp_tool_ctx *ctx, const char *object,
			  const char *method, int need, json_object **error);

#endif /* MCPD_MCP_TOOLS_H */
