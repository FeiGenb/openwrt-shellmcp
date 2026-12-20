/*
 * mcp_approval.h - human approval queue for confirm-marked ACL rules
 * 审批队列:给 ACL 中标记为 confirm 的操作挂起一条待批记录,等人批准后再放行
 *
 * [Model / 模型] A call that an operator marked "confirm" is never executed on
 * its own. Instead the call is staged as one JSON file under the pending
 * directory, and a human must approve that exact call before a retry may run
 * it. Approving a request grants ONE execution of ONE specific call -- it is
 * not a rule and it never reloads policy.
 * 运维标记为 confirm 的调用不会自行执行,而是以一份 JSON 文件暂存在 pending
 * 目录下;必须由人批准那一次具体调用后,重试才会被放行。批准只授予"那一次具体
 * 调用"的一次执行权 —— 它不是一条规则,也不会重新加载策略。
 *
 * [Bound to the call / 绑定到具体调用] The call is identified by tool name,
 * ACL subject (object, method) and the call arguments. A human approves what
 * they can read on screen; the retry must match all of it or it is refused.
 * 调用由工具名、ACL 主体(object、method)与调用参数共同标识。人批准的是屏幕
 * 上能读到的那次调用,重试必须完全吻合,否则拒绝。
 *
 * [Side effects / 副作用] gate() may write/delete files under pending_dir;
 * the other functions read/modify/unlink files there. All are safe to call
 * with a directory that does not exist yet (gate creates it lazily).
 * gate() 可能在 pending_dir 下写/删文件;其余函数同样只操作该目录。目录不存在
 * 时可安全调用(gate 会按需创建)。
 */
#ifndef MCPD_MCP_APPROVAL_H
#define MCPD_MCP_APPROVAL_H

#include <stdbool.h>
#include <stdio.h>

#include <json-c/json.h>

/* Default lifetime of a granted approval: short on purpose, because the
 * approval is for the call a human just read, not for the rest of the day.
 * 人工批准后的默认有效期。刻意很短:批准只对刚刚看过的那次调用负责。 */
#define MCP_APPROVAL_TTL_DEFAULT	300
#define MCP_APPROVAL_TTL_MAX		3600

/*
 * Gate one confirm-marked operation through the approval queue.
 * 让一次 confirm 操作通过审批队列。
 *
 * Returns:
 *   1  an approval was verified and consumed -- the caller may run the call
 *      校验通过且批准已消费 —— 调用方可以执行该调用
 *   0  refused; *reason (if reason != NULL) is a malloc'd, human-readable
 *      explanation to hand back to the client
 *      拒绝;*reason 为 malloc 的解释文本(可交给客户端)
 *  -1  internal failure (allocation, I/O); *reason likewise set
 *      内部失败(内存/IO);*reason 同样会设置
 *
 * [Failure behaviour / 失败行为] Any doubt (unknown id, not yet approved,
 * expired, arguments mismatch, unlink failure) is a refusal, never an allow.
 * 任何疑点(未知 id、未批准、过期、参数不符、消费失败)都是拒绝,绝不放行。
 */
int mcp_approval_gate(const char *pending_dir, const char *tool,
		      const char *object, const char *method,
		      json_object *args, const char *requester, char **reason);

/*
 * Pre-check for an already-approved request matching this exact call.
 * 预检:是否存在与本次调用完全匹配、且已由人批准的请求。
 *
 * [Why this exists / 为何存在] An approval granted in the LuCI approvals page
 * must outrank library order and even deny rules: a human looked at the call
 * and said yes. This checks (and consumes) such a record before the policy is
 * consulted. It never stages a new request and never creates the directory.
 * 人在 LuCI 审批页批准过的请求必须高于规则库顺序、甚至高于 deny 规则 ——
 * 人已经看过这次调用并说了可以。本函数在咨询策略之前检查并消费这样的记录;
 * 它绝不新暂存请求,也绝不创建目录。
 *
 * Returns 1 when an approved record was consumed (caller may run the call),
 * 0 otherwise. 返回 1 表示已消费一条批准(可执行),否则返回 0。
 */
int mcp_approval_precheck(const char *pending_dir, const char *tool,
			  const char *object, const char *method,
			  json_object *args);

/* Print all approval requests in the pending directory to `out`.
 * 把 pending 目录里的所有审批请求打印到 out。 */
int mcp_approval_list(const char *pending_dir, FILE *out);

/* Mark approval request `id` as approved for ttl_sec seconds (clamped to
 * [1, MCP_APPROVAL_TTL_MAX]; 0 selects the default). Returns 0 on success.
 * 把审批请求 `id` 标记为已批准,有效期 ttl_sec 秒(0 取默认)。成功返回 0。 */
int mcp_approval_approve(const char *pending_dir, const char *id, int ttl_sec,
			 FILE *out);

/* Discard approval request `id`. / 丢弃审批请求 `id`。 */
int mcp_approval_deny(const char *pending_dir, const char *id, FILE *out);

#endif /* MCPD_MCP_APPROVAL_H */
