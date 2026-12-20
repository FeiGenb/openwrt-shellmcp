/*
 * mcp_tools.c - tool registry and read-only V1 tools / 工具注册表与 V1 只读工具
 *
 * [Scope / 范围] V1 registers the five read-only tools. Write tools
 * (uci_set/commit/apply/confirm) and meta tools (mcp_propose_hint/acl) arrive
 * in V2 together with the confirmation flow they need -- registering a tool
 * that cannot honour its own safety contract would be worse than not having it.
 * V1 只注册五个只读工具。写工具与 meta 工具在 V2 与其所需的确认流程一同加入 ——
 * 注册一个无法履行自身安全约定的工具,比没有这个工具更糟。
 */
#define _GNU_SOURCE

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "acl_engine.h"
#include "hints_loader.h"
#include "mcp_approval.h"
#include "mcp_log.h"
#include "mcp_tools.h"
#include "mcp_util.h"
#include "ubus_bridge.h"
#include "uci_bridge.h"

/*
 * Authorization gate.
 *
 * [Intent / 意图] The error deliberately does not echo the matched rule or its
 * rationale: a probing client must not be able to map the policy by trial.
 * 错误信息刻意不回显命中的规则或理由:试探型客户端不该能靠反复尝试把策略摸清。
 */
int mcp_tools_acl_require(struct mcp_tool_ctx *ctx, const char *object,
			  const char *method, int need, json_object **error)
{
	struct mcp_acl_decision d;

	if (!ctx || !ctx->acl) {
		/* Fail closed: no policy means no permission.
		 * 失败关闭:没有策略就是没有权限。 */
		MCP_ERR("acl: no ACL table loaded, refusing %s.%s", object, method);
		*error = json_object_new_string("authorization unavailable");
		return -1;
	}

	/* A manually approved request outranks every rule, including denies and
	 * library order. 人工批准的请求优先于所有规则(包括 deny 与规则库顺序)。 */
	if (ctx->tool_name && ctx->acl_pending_dir && ctx->args &&
	    mcp_approval_precheck(ctx->acl_pending_dir, ctx->tool_name, object,
				  method, (json_object *)ctx->args) == 1) {
		MCP_NOTE("acl: allowed %s.%s by a manually approved request",
			 object, method);
		return 0;
	}

	mcp_acl_check(ctx->acl, object, method, &d);

	if (d.access == MCP_ACCESS_DENY || (int)d.access < (int)need) {
		/*
		 * Distinguish "a rule said no" from "nothing matched". The two call
		 * for completely different operator action, and conflating them in
		 * the log is exactly how a missing rule gets mistaken for a
		 * deliberate denial.
		 * 区分"有规则说不"与"什么都没匹配"。两者需要运维做的事完全不同;在日志
		 * 里混为一谈,正是漏写规则被误当成有意拒绝的原因。
		 */
		if (d.rule)
			MCP_NOTE("acl: refused %s.%s (need %s, verdict %s via %s)",
				 object, method, mcp_access_name(need),
				 mcp_access_name(d.access),
				 mcp_acl_layer_name(d.layer));
		else
			MCP_NOTE("acl: refused %s.%s (need %s, no matching rule -> default deny)",
				 object, method, mcp_access_name(need));

		*error = json_object_new_string("operation refused by policy");
		return -1;
	}

	if (d.confirm) {
		/*
		 * An operator marked this operation as needing a human in the loop.
		 * [Approval queue / 审批队列] The call is NOT executed: it is staged
		 * under acl/pending and a human must approve that exact call before a
		 * retry may run it. Only a path that identifies the call (tool name +
		 * raw arguments) can use the queue; anything else keeps the old
		 * fail-closed refusal.
		 * 运维把这个操作标记为需要人参与。该操作**不执行**:它在 acl/pending 下
		 * 暂存一条审批请求,等人批准那一次具体调用后重试才放行。只有带调用身份的
		 * 路径(工具名 + 原始参数)能走审批队列;其余路径保持原来的 fail-closed。
		 */
		if (ctx->tool_name && ctx->acl_pending_dir) {
			char *reason = NULL;
			int rc = mcp_approval_gate(ctx->acl_pending_dir,
						   ctx->tool_name, object, method,
						   (json_object *)ctx->args,
						   ctx->requester, &reason);

			if (rc == 1) {
				free(reason);
				return 0;
			}

			MCP_NOTE("acl: %s.%s requires human approval: %s", object,
				 method, reason ? reason : "(no reason)");
			*error = json_object_new_string(
				reason ? reason
				       : "operation requires human approval");
			free(reason);
			return -1;
		}

		MCP_NOTE("acl: %s.%s is marked confirm-only, but this path carries "
			 "no call identity for the approval queue", object, method);
		*error = json_object_new_string(
			"operation is marked as requiring explicit confirmation; retry through a tool call that identifies the operation");
		return -1;
	}

	return 0;
}

/* 取出必填字符串参数;调用方必须先用 schema 校验过,这里只做防御。 */
static bool tool_arg_string(json_object *args, const char *key, const char **out)
{
	json_object *v = NULL;

	if (!args || !json_object_object_get_ex(args, key, &v) || !v)
		return false;
	if (!json_object_is_type(v, json_type_string))
		return false;

	*out = json_object_get_string(v);

	return *out && **out;
}

static int tool_ubus_list(struct mcp_tool_ctx *ctx, json_object *args,
			  json_object **result, json_object **error)
{
	json_object *objects = NULL, *hints;

	(void)args;

	if (mcp_tools_acl_require(ctx, "ubus", "list", MCP_ACCESS_READ, error) < 0)
		return -1;

	if (ubus_bridge_list(result, error) < 0)
		return -1;

	/*
	 * Semantic overlay as a SIDE MAP.
	 * [Design / 设计] The object list stays a plain array of strings, so any
	 * consumer that only wants names is unaffected; summaries ride alongside
	 * in a separate field that is absent when there are no hints.
	 * 语义叠加做成**旁路映射**:对象列表仍是纯字符串数组,只想要名字的消费者
	 * 不受影响;说明文本放在另一个字段里,没有 hint 时该字段直接不出现。
	 */
	if (ctx->hints && json_object_object_get_ex(*result, "objects", &objects)) {
		hints = mcp_hints_map_for_objects(ctx->hints, objects);
		if (hints)
			json_object_object_add(*result, "hints", hints);
	}

	return 0;
}

static int tool_ubus_describe(struct mcp_tool_ctx *ctx, json_object *args,
			      json_object **result, json_object **error)
{
	const char *object;
	json_object *ann;

	if (!tool_arg_string(args, "object", &object)) {
		*error = json_object_new_string("missing parameter: object");
		return -1;
	}

	if (mcp_tools_acl_require(ctx, "ubus", "describe", MCP_ACCESS_READ, error) < 0)
		return -1;

	if (ubus_bridge_describe(object, result, error) < 0)
		return -1;

	/* The raw signature says what is callable; the hint says what it MEANS.
	 * Keeping them in separate fields makes it obvious which is which.
	 * 原始签名说明"能调什么",hint 说明"它意味着什么"。分开放,一眼可辨。 */
	if (ctx->hints) {
		ann = mcp_hints_object_annotation(ctx->hints, object);
		if (ann)
			json_object_object_add(*result, "hint", ann);
	}

	return 0;
}

static int tool_ubus_call(struct mcp_tool_ctx *ctx, json_object *args,
			  json_object **result, json_object **error)
{
	json_object *params = NULL;
	const char *object, *method;

	if (!tool_arg_string(args, "object", &object) ||
	    !tool_arg_string(args, "method", &method)) {
		*error = json_object_new_string("missing parameter: object or method");
		return -1;
	}

	if (json_object_object_get_ex(args, "params", &params) &&
	    !json_object_is_type(params, json_type_object))
		params = NULL;

	/*
	 * [Reserved ubus objects / 保留对象] `uci` has dedicated tools whose ACL
	 * subject is (uci, get|show|set|commit|apply|confirm|revert); `mcp` and
	 * `mcpd` are mcpd's own control surface. Letting ubus_call reach them
	 * would make one ACL rule unlock a path that bypasses the tool-side
	 * guards (the uci tools own the rollback timer and the write accounting).
	 * Refuse them here, before the ACL check, so the collision between a
	 * tool's subject and a real ubus object name can never be turned into a
	 * bypass.
	 * `uci` 有专用工具,ACL 主体就是 (uci, get|show|set|commit|apply|...);
	 * `mcp`/`mcpd` 是 mcpd 自己的控制面。允许 ubus_call 抵达它们,会让一条 ACL
	 * 规则解锁一条绕过工具侧护栏的路径(uci 工具掌握回滚定时器与写入记录)。
	 * 因此在 ACL 之前就拒绝,使"工具主体与真实 ubus 对象同名"这件事不可能变成
	 * 一条旁路。
	 */
	if (!strcmp(object, "uci")) {
		MCP_NOTE("acl: ubus_call on reserved object '%s' refused", object);
		*error = json_object_new_string(
			"ubus object 'uci' is reserved: use the dedicated uci_get/uci_show/uci_set/uci_commit/uci_apply/uci_confirm/uci_revert tools");
		return -1;
	}
	if (!strcmp(object, "mcp") || !strcmp(object, "mcpd")) {
		MCP_NOTE("acl: ubus_call on reserved object '%s' refused", object);
		*error = json_object_new_string(
			"ubus object is reserved for mcpd's internal control surface");
		return -1;
	}

	/* [安全核心] The ACL subject is the *target object and method*, not the
	 * tool name -- that is what makes "any package that registers a ubus
	 * object is automatically controllable, but only within policy" true.
	 * ACL 的主体是**目标对象与方法**,而不是工具名 —— 这正是"任何注册了 ubus
	 * 对象的包都自动可控,但只在策略允许范围内"这句话成立的原因。 */
	if (mcp_tools_acl_require(ctx, object, method, MCP_ACCESS_READ, error) < 0)
		return -1;

	return ubus_bridge_call(object, method, params, result, error);
}

static int tool_uci_get(struct mcp_tool_ctx *ctx, json_object *args,
			json_object **result, json_object **error)
{
	const char *key;

	if (!tool_arg_string(args, "key", &key)) {
		*error = json_object_new_string("missing parameter: key");
		return -1;
	}

	if (mcp_tools_acl_require(ctx, "uci", "get", MCP_ACCESS_READ, error) < 0)
		return -1;

	return uci_bridge_get(key, result, error);
}

static int tool_uci_show(struct mcp_tool_ctx *ctx, json_object *args,
			 json_object **result, json_object **error)
{
	const char *config = NULL;
	json_object *v = NULL;

	if (args && json_object_object_get_ex(args, "config", &v) && v &&
	    json_object_is_type(v, json_type_string))
		config = json_object_get_string(v);

	if (mcp_tools_acl_require(ctx, "uci", "show", MCP_ACCESS_READ, error) < 0)
		return -1;

	return uci_bridge_show(config, result, error);
}

/*
 * mcp_propose_hint - let the AI record what it learned about a ubus object.
 *
 * [Security boundary / 安全边界] This writes ONLY into hints/auto, the overlay
 * the AI is allowed to influence. It never touches hints/core (package-owned)
 * and cannot touch acl/ at all: changing what the AI may DO requires
 * mcp_propose_acl plus explicit user approval. A hint changes understanding,
 * never authority.
 * 本工具**只**写 hints/auto —— 允许 AI 影响的叠加层。它绝不碰 hints/core
 * (属于软件包),更完全不能碰 acl/:改变 AI 的**权力**需要 mcp_propose_acl 加
 * 用户显式批准。hint 改变的是理解,从来不是权限。
 */

/*
 * Turn an untrusted object name into ONE safe filename component.
 * [Safety / 安全] Keep [A-Za-z0-9._-], replace everything else, and strip a
 * leading dot -- so neither a path separator nor "." / ".." can ever be
 * produced, whatever the client sends.
 * 把不可信的对象名变成**单一**安全的文件名片段:只保留 [A-Za-z0-9._-],其余替换,
 * 并去掉前导点 —— 于是无论客户端发什么,都造不出路径分隔符或 "." / ".."。
 */
static void hint_filename_stem(const char *object, char *out, size_t outsz)
{
	size_t j = 0, i;

	for (i = 0; object[i] && j + 1 < outsz; i++) {
		unsigned char c = (unsigned char)object[i];

		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
			out[j++] = (char)c;
		else
			out[j++] = '_';
	}
	out[j] = '\0';

	while (out[0] == '.' && out[0] != '\0')
		memmove(out, out + 1, strlen(out));

	if (out[0] == '\0')
		mcp_strlcpy(out, "unnamed", outsz);
}

/* Upper bound on a proposed hint: a hint is a few sentences of meaning, not a
 * payload. Without a cap, this tool becomes an arbitrary-file-writer.
 * 提议 hint 的大小上限:它是几句语义说明,不是数据载荷。没有上限,这个工具就
 * 变成了任意文件写入器。 */
#define MCP_HINT_MAX_BYTES	(32 * 1024)

static int tool_propose_hint(struct mcp_tool_ctx *ctx, json_object *args,
			     json_object **result, json_object **error)
{
	char stem[128], fname[160];
	const char *object = NULL, *summary = NULL, *text;
	json_object *methods = NULL, *doc, *v = NULL;
	char *path = NULL;
	FILE *f;
	size_t len;

	if (!tool_arg_string(args, "object", &object)) {
		*error = json_object_new_string("missing parameter: object");
		return -1;
	}

	if (json_object_object_get_ex(args, "summary", &v) && v &&
	    json_object_is_type(v, json_type_string))
		summary = json_object_get_string(v);

	if (json_object_object_get_ex(args, "methods", &v) && v &&
	    json_object_is_type(v, json_type_object))
		methods = v;

	if (!ctx->hints_auto_dir) {
		*error = json_object_new_string(
			"hint proposals are disabled: no writable hints directory is configured");
		return -1;
	}

	/* A write is a write: it goes through the ACL like everything else, so with
	 * no matching rule this tool is denied and stays off until an administrator
	 * turns it on.
	 * 写就是写:与其它操作一样过 ACL。没有匹配规则即拒绝,因此该工具在管理员
	 * 显式开启之前一直是关闭的。 */
	if (mcp_tools_acl_require(ctx, "mcp", "propose_hint",
				  MCP_ACCESS_WRITE, error) < 0)
		return -1;

	doc = json_object_new_object();
	json_object_object_add(doc, "version", json_object_new_string("1.0"));
	json_object_object_add(doc, "ubus_object", json_object_new_string(object));
	json_object_object_add(doc, "source", json_object_new_string("auto"));
	if (summary)
		json_object_object_add(doc, "summary",
				       json_object_new_string(summary));
	if (methods)
		json_object_object_add(doc, "methods", json_object_get(methods));
	/* Provenance: an operator reading hints/auto later must be able to tell
	 * that a machine wrote this file, and which one.
	 * 来源标注:以后读 hints/auto 的运维必须能看出这文件是机器写的、哪台机器。 */
	json_object_object_add(doc, "_proposed_by",
			       json_object_new_string("mcpd mcp_propose_hint"));

	text = json_object_to_json_string_ext(doc, JSON_C_TO_STRING_PRETTY);
	len = text ? strlen(text) : 0;

	if (len == 0 || len > MCP_HINT_MAX_BYTES) {
		json_object_put(doc);
		*error = json_object_new_string("proposed hint is empty or too large");
		return -1;
	}

	hint_filename_stem(object, stem, sizeof(stem));
	snprintf(fname, sizeof(fname), "proposed-%s.json", stem);
	path = mcp_path_join(ctx->hints_auto_dir, fname);
	if (!path) {
		json_object_put(doc);
		*error = json_object_new_string("out of memory");
		return -1;
	}

	f = fopen(path, "w");
	if (!f) {
		MCP_ERR("cannot write hint %s: %s", path, strerror(errno));
		free(path);
		json_object_put(doc);
		*error = json_object_new_string("cannot write the hint file");
		return -1;
	}

	fputs(text, f);
	fputc('\n', f);
	fclose(f);
	json_object_put(doc);

	MCP_NOTE("hint proposed for %s -> %s", object, path);
	*result = json_object_new_object();
	json_object_object_add(*result, "written",
			       json_object_new_string(path));
	json_object_object_add(*result, "effective",
			       json_object_new_string("immediately: the hint watcher reloads hints/auto on change"));
	free(path);

	return 0;
}

/* ------------------------------------------------------------------ */
/* UCI write path / UCI 写路径                                          */
/* ------------------------------------------------------------------ */

/*
 * [Safety model / 安全模型] Three independent things must line up before a
 * configuration change can hurt anything:
 *   1. the ACL must grant WRITE for the specific operation (default: denied);
 *   2. `set` only stages a delta -- nothing touches disk until `commit`;
 *   3. `apply` arms OpenWrt's own rollback timer by default, so an unconfirmed
 *      change reverts itself.
 * None of that needs MCP elicitation, which no OpenWrt MCP project uses and
 * which would additionally depend on the client supporting it.
 * 配置变更造成伤害之前,必须同时满足三件独立的事:ACL 对该操作授予 WRITE
 * (默认拒绝);`set` 只暂存 delta,`commit` 之前不落盘;`apply` 默认启动 OpenWrt
 * 自己的回滚定时器,使未确认的变更自动还原。这些都不需要 MCP elicitation ——
 * 没有哪个 OpenWrt MCP 项目用它,而且它还会额外依赖客户端支持。
 */

static int tool_uci_set(struct mcp_tool_ctx *ctx, json_object *args,
			json_object **result, json_object **error)
{
	const char *key, *value;

	if (!tool_arg_string(args, "key", &key) ||
	    !tool_arg_string(args, "value", &value)) {
		*error = json_object_new_string("uci_set needs 'key' and 'value'");
		return -1;
	}

	if (mcp_tools_acl_require(ctx, "uci", "set", MCP_ACCESS_WRITE, error) < 0)
		return -1;

	return uci_bridge_set(key, value, result, error);
}

static int tool_uci_commit(struct mcp_tool_ctx *ctx, json_object *args,
			   json_object **result, json_object **error)
{
	const char *config = NULL;
	json_object *v = NULL;
	bool rollback = true;	/* the safe default, deliberately */
	int timeout = 30;

	if (args && json_object_object_get_ex(args, "config", &v) && v &&
	    json_object_is_type(v, json_type_string))
		config = json_object_get_string(v);

	if (args && json_object_object_get_ex(args, "rollback", &v) && v)
		rollback = json_object_get_boolean(v) != 0;

	if (args && json_object_object_get_ex(args, "timeout", &v) && v)
		timeout = json_object_get_int(v);

	/* Same clamp as uci_apply: a zero/negative window makes the rollback
	 * meaningless, and an unbounded one leaves the router in limbo for as
	 * long as the client likes.
	 * 与 uci_apply 相同的夹取:窗口为零或负数会让回滚失去意义;无上限则让路由器
	 * 在客户端想留多久就留多久的状态下悬着。 */
	if (timeout <= 0)
		timeout = 30;
	if (timeout > 600)
		timeout = 600;

	if (mcp_tools_acl_require(ctx, "uci", "commit", MCP_ACCESS_WRITE, error) < 0)
		return -1;

	return uci_bridge_commit(config, rollback, timeout, result, error);
}

static int tool_uci_apply(struct mcp_tool_ctx *ctx, json_object *args,
			  json_object **result, json_object **error)
{
	json_object *v = NULL;
	bool rollback = true;	/* the safe default, deliberately */
	int timeout = 30;

	if (args && json_object_object_get_ex(args, "rollback", &v) && v)
		rollback = json_object_get_boolean(v) != 0;

	if (args && json_object_object_get_ex(args, "timeout", &v) && v)
		timeout = json_object_get_int(v);

	/* Clamp: a zero/negative window makes the rollback meaningless, and an
	 * unbounded one leaves the router half-applied for as long as the client
	 * likes.
	 * 夹取范围:窗口为零或负数会让回滚失去意义;无上限则让路由器在客户端想留
	 * 多久就留多久的半应用状态下悬着。 */
	if (timeout <= 0)
		timeout = 30;
	if (timeout > 600)
		timeout = 600;

	if (mcp_tools_acl_require(ctx, "uci", "apply", MCP_ACCESS_WRITE, error) < 0)
		return -1;

	return uci_bridge_apply(rollback, timeout, result, error);
}

static int tool_uci_confirm(struct mcp_tool_ctx *ctx, json_object *args,
			    json_object **result, json_object **error)
{
	(void)args;

	if (mcp_tools_acl_require(ctx, "uci", "confirm", MCP_ACCESS_WRITE, error) < 0)
		return -1;

	return uci_bridge_confirm(result, error);
}

static int tool_uci_revert(struct mcp_tool_ctx *ctx, json_object *args,
			   json_object **result, json_object **error)
{
	const char *config = NULL;
	json_object *v = NULL;

	if (args && json_object_object_get_ex(args, "config", &v) && v &&
	    json_object_is_type(v, json_type_string))
		config = json_object_get_string(v);

	if (mcp_tools_acl_require(ctx, "uci", "revert", MCP_ACCESS_WRITE, error) < 0)
		return -1;

	return uci_bridge_revert(config, result, error);
}

/*
 * mcp_propose_acl - stage a policy change for a HUMAN to approve.
 *
 * [The security property / 安全属性] This tool does NOT write anywhere mcpd
 * loads rules from. It writes into a staging directory that nothing watches, so
 * a proposal has exactly zero effect until a person moves the file into
 * acl/auto/. That is deliberately a different level of trust from
 * mcp_propose_hint: a hint changes what the AI understands, and the AI may
 * write those directly; a policy changes what the AI may DO, so the AI can only
 * ever propose it.
 * 本工具**不写** mcpd 加载规则的任何目录,而是写进一个没有任何监听者的暂存目录,
 * 因此提议在人把文件移入 acl/auto/ 之前效果严格为零。它与 mcp_propose_hint 刻意
 * 处于不同信任层级:hint 改变 AI 的**理解**,AI 可以直接写;策略改变 AI 的**权力**,
 * 所以 AI 永远只能提议。
 */
static int tool_propose_acl(struct mcp_tool_ctx *ctx, json_object *args,
			    json_object **result, json_object **error)
{
	char stem_o[64], stem_m[64], fname[160];
	const char *object, *method, *access_str, *rationale;
	json_object *match, *rule, *rules, *doc, *v = NULL;
	const char *text;
	char *path = NULL;
	bool confirm = false;
	size_t len;
	FILE *f;

	if (!tool_arg_string(args, "object", &object) ||
	    !tool_arg_string(args, "method", &method) ||
	    !tool_arg_string(args, "access", &access_str) ||
	    !tool_arg_string(args, "rationale", &rationale)) {
		*error = json_object_new_string(
			"mcp_propose_acl needs object, method, access and rationale");
		return -1;
	}

	/* Only the three access levels the engine understands. Accepting a typo
	 * would stage a rule that does nothing once approved.
	 * 只接受引擎认识的三档权限。接受错拼会暂存一条批准后毫无作用的规则。 */
	if (strcmp(access_str, "read") != 0 && strcmp(access_str, "write") != 0 &&
	    strcmp(access_str, "deny") != 0) {
		*error = json_object_new_string("access must be one of: read, write, deny");
		return -1;
	}

	if (args && json_object_object_get_ex(args, "confirm", &v) && v)
		confirm = json_object_get_boolean(v) != 0;

	if (!ctx->acl_pending_dir) {
		*error = json_object_new_string(
			"ACL proposals are disabled: no staging directory is configured");
		return -1;
	}

	if (mcp_tools_acl_require(ctx, "mcp", "propose_acl",
				  MCP_ACCESS_WRITE, error) < 0)
		return -1;

	match = json_object_new_object();
	json_object_object_add(match, "object", json_object_new_string(object));
	json_object_object_add(match, "method", json_object_new_string(method));

	rule = json_object_new_object();
	json_object_object_add(rule, "match", match);
	json_object_object_add(rule, "access", json_object_new_string(access_str));
	if (confirm)
		json_object_object_add(rule, "confirm", json_object_new_boolean(true));
	json_object_object_add(rule, "rationale", json_object_new_string(rationale));

	rules = json_object_new_array();
	json_object_array_add(rules, rule);

	/* The file is a normal ACL file on purpose: approving it is a `mv`, with
	 * nothing to rewrite and nothing to get wrong at 3am.
	 * 文件刻意写成一份普通 ACL 文件:批准它就是一次 `mv`,无需改写任何东西,也不会
	 * 在凌晨三点改错。 */
	doc = json_object_new_object();
	json_object_object_add(doc, "version", json_object_new_string("1.0"));
	json_object_object_add(doc, "source", json_object_new_string("auto"));
	json_object_object_add(doc, "rules", rules);
	json_object_object_add(doc, "deny", json_object_new_array());
	json_object_object_add(doc, "_status",
			       json_object_new_string("PENDING HUMAN APPROVAL - NOT IN EFFECT"));
	json_object_object_add(doc, "_proposed_by",
			       json_object_new_string("mcpd mcp_propose_acl"));
	json_object_object_add(doc, "_to_approve",
			       json_object_new_string("move this file into the acl/auto directory; "
						      "it takes effect immediately, with no restart"));

	text = json_object_to_json_string_ext(doc, JSON_C_TO_STRING_PRETTY);
	len = text ? strlen(text) : 0;

	if (len == 0 || len > MCP_HINT_MAX_BYTES) {
		json_object_put(doc);
		*error = json_object_new_string("proposed rule is empty or too large");
		return -1;
	}

	hint_filename_stem(object, stem_o, sizeof(stem_o));
	hint_filename_stem(method, stem_m, sizeof(stem_m));
	snprintf(fname, sizeof(fname), "proposed-%s-%s.json", stem_o, stem_m);

	/* Best effort: the directory is normally created by the package, but a
	 * single manual test run should not have to. EEXIST is the normal case.
	 * 尽力而为:该目录通常由软件包创建,但手动跑一次测试不该被迫先建它。EEXIST
	 * 才是常态。 */
	mkdir(ctx->acl_pending_dir, 0700);

	path = mcp_path_join(ctx->acl_pending_dir, fname);
	if (!path) {
		json_object_put(doc);
		*error = json_object_new_string("out of memory");
		return -1;
	}

	f = fopen(path, "w");
	if (!f) {
		MCP_ERR("cannot stage the ACL proposal at %s: %s", path, strerror(errno));
		free(path);
		json_object_put(doc);
		*error = json_object_new_string("cannot write the proposal file");
		return -1;
	}

	fputs(text, f);
	fputc('\n', f);
	fclose(f);
	json_object_put(doc);

	/* If the tool is about to be switched off by its own approval, say so here
	 * rather than letting the operator discover it later.
	 * 如果这条提议被批准后会把这个工具自身关掉,就在这里说清楚,而不是让运维
	 * 事后才发现。 */
	MCP_NOTE("ACL rule proposed (NOT in effect until approved): %s %s -> %s",
		 object, method, access_str);

	*result = json_object_new_object();
	json_object_object_add(*result, "staged_at", json_object_new_string(path));
	json_object_object_add(*result, "in_effect", json_object_new_boolean(false));
	json_object_object_add(*result, "proposed_access",
			       json_object_new_string(access_str));
	json_object_object_add(*result, "note",
			       json_object_new_string("this rule is NOT active. mcpd does not load "
						      "anything from the staging directory."));
	json_object_object_add(*result, "to_approve",
			       json_object_new_string("a human must move the file into the acl/auto "
						      "directory; it takes effect immediately after that"));
	free(path);

	return 0;
}

/*
 * Static registry. Kept sorted by name so the source and `tools/list` output
 * can be diffed by eye.
 * 静态注册表,按名称排序,便于用肉眼比对源码与 tools/list 输出。
 */
static const struct mcp_tool mcp_tools[] = {
	{
		.name = "mcp_propose_hint",
		.title = "Propose a hint / 提议语义说明",
		.description =
			"Record what a ubus object or method MEANS, so later sessions "
			"understand it without re-deriving it. The proposal is written to "
			"hints/auto/ and takes effect immediately. It never changes what you "
			"are allowed to do -- that is decided by the ACL, which this tool "
			"cannot touch. / 记录某个 ubus 对象或方法**意味着什么**,让之后的会话"
			"不必重新推导。提议写入 hints/auto/ 并立即生效。它绝不改变你的权限 —— "
			"权限由 ACL 决定,本工具无法触碰。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{"
			"\"object\":{\"type\":\"string\",\"description\":"
			"\"ubus object name; globs like hostapd.* are allowed / ubus 对象名,"
			"允许 hostapd.* 这类通配\"},"
			"\"summary\":{\"type\":\"string\",\"description\":"
			"\"what this object is for, in one or two sentences / 该对象用途\"},"
			"\"methods\":{\"type\":\"object\",\"description\":"
			"\"per-method {summary, readonly, annotations} keyed by method name / "
			"按方法名索引的说明\"}"
			"},\"required\":[\"object\",\"summary\"],\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_META,
		.annotations = {
			.valid = true,
			.read_only_hint = false,	/* it writes a file */
			.destructive_hint = false,	/* worst case: a wrong description */
			.idempotent_hint = true,	/* same input, same file */
			.open_world_hint = false,
		},
		.handler = tool_propose_hint,
	},
	{
		.name = "mcp_propose_acl",
		.title = "Propose an ACL rule (needs approval) / 提议 ACL 规则(需批准)",
		.description =
			"Propose a change to what you are ALLOWED to do. The rule is written to a staging directory and has NO effect: a human must move the file into the ACL directory before it applies. This is intentionally different from mcp_propose_hint -- a hint changes what you understand and takes effect at once, a policy changes your authority and therefore only a person may enact it. / 提议一条改变你**权限**的规则。规则写入暂存目录且**没有任何效果**:必须由人把文件移入 ACL 目录才会生效。这与 mcp_propose_hint 刻意不同 —— hint 改变你的理解且立即生效,策略改变你的权力,因此只能由人来颁布。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{\"object\":{\"type\":\"string\",\"description\":\"ubus object name; globs allowed / ubus 对象名,允许通配\"},\"method\":{\"type\":\"string\",\"description\":\"method name; globs allowed / 方法名,允许通配\"},\"access\":{\"type\":\"string\",\"enum\":[\"read\",\"write\",\"deny\"],\"description\":\"requested access level / 请求的权限级别\"},\"confirm\":{\"type\":\"boolean\",\"description\":\"mark it as needing explicit confirmation / 标记为需显式确认\"},\"rationale\":{\"type\":\"string\",\"description\":\"why a human should approve this / 人应当批准它的理由\"}},\"required\":[\"object\",\"method\",\"access\",\"rationale\"],\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_META,
		.annotations = {
			.valid = true,
			.read_only_hint = false,	/* it writes a file */
			.destructive_hint = false,	/* it cannot change policy by itself */
			.idempotent_hint = true,
			.open_world_hint = false,
		},
		.handler = tool_propose_acl,
	},
	{
		.name = "ubus_call",
		.title = "Call a ubus method / 调用 ubus 方法",
		.description =
			"Invoke a method on any registered ubus object and return its "
			"JSON reply. Whether a given object/method pair is callable is "
			"decided by the ACL policy, not by this tool: an unauthorised "
			"call is refused. Use ubus_describe first to learn the method "
			"signature. / 调用任意已注册 ubus 对象的方法并返回其 JSON 结果。"
			"某个对象/方法是否可调用由 ACL 策略决定,未授权调用会被拒绝。"
			"建议先用 ubus_describe 查看方法签名。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{"
			"\"object\":{\"type\":\"string\",\"description\":"
			"\"ubus object name, e.g. network.interface.wan / ubus 对象名\"},"
			"\"method\":{\"type\":\"string\",\"description\":"
			"\"method name, e.g. status / 方法名\"},"
			"\"params\":{\"type\":\"object\",\"description\":"
			"\"method arguments as a JSON object; omit when the method takes none / 方法参数\"}"
			"},\"required\":[\"object\",\"method\"],\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_READ,
		.annotations = {
			.valid = true,
			.read_only_hint = false,	/* depends on the target method */
			.destructive_hint = false,
			.idempotent_hint = false,
			.open_world_hint = true,
		},
		.handler = tool_ubus_call,
	},
	{
		.name = "ubus_describe",
		.title = "Describe a ubus object / 查看 ubus 对象签名",
		.description =
			"Return the method signatures of one ubus object, including "
			"argument names and types. / 返回单个 ubus 对象的方法签名,"
			"包括参数名与类型。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{"
			"\"object\":{\"type\":\"string\",\"description\":"
			"\"ubus object name / ubus 对象名\"}"
			"},\"required\":[\"object\"],\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_READ,
		.annotations = {
			.valid = true,
			.read_only_hint = true,
			.destructive_hint = false,
			.idempotent_hint = true,
			.open_world_hint = false,
		},
		.handler = tool_ubus_describe,
	},
	{
		.name = "ubus_list",
		.title = "List ubus objects / 列出 ubus 对象",
		.description =
			"List every ubus object currently registered on the system. This "
			"is the discovery entry point: anything a package registers with "
			"ubus shows up here. / 列出系统上当前注册的全部 ubus 对象。这是"
			"发现入口:任何软件包注册到 ubus 的能力都会出现在这里。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{},"
			"\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_READ,
		.annotations = {
			.valid = true,
			.read_only_hint = true,
			.destructive_hint = false,
			.idempotent_hint = true,
			.open_world_hint = false,
		},
		.handler = tool_ubus_list,
	},
	{
		.name = "uci_apply",
		.title = "Apply staged configuration / 应用暂存的配置",
		.description =
			"Apply the staged UCI changes. By DEFAULT a rollback timer is armed: if uci_confirm is not called within the timeout, OpenWrt reverts the configuration on its own. Pass rollback=false only when the change must survive without confirmation. This is the step that can interrupt connectivity. / 应用暂存的 UCI 变更。**默认**启动回滚定时器:若超时前未调用 uci_confirm,OpenWrt 会自行还原配置。只有变更必须不经确认就保留时才传 rollback=false。这一步可能中断连通性。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{\"rollback\":{\"type\":\"boolean\",\"description\":\"arm the auto-revert timer (default true) / 是否启动自动回滚,默认 true\"},\"timeout\":{\"type\":\"integer\",\"description\":\"seconds to wait for confirm, 1..600 (default 30) / 等待确认的秒数\"}},\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_WRITE,
		.annotations = {
			.valid = true,
			.read_only_hint = false,
			.destructive_hint = true,
			.idempotent_hint = false,
			.open_world_hint = false,
		},
		.handler = tool_uci_apply,
	},
	{
		.name = "uci_commit",
		.title = "Commit staged UCI changes / 提交暂存的配置",
		.description =
			"Persist staged changes to disk. By DEFAULT this arms a rollback timer too: if uci_confirm is not called within the timeout, mcpd restores the configuration that was in place before the first change. Pass rollback=false only when the change must survive without confirmation. It does not reload affected services -- use uci_apply for that (it joins the same rollback window). / 把暂存变更落盘。**默认**也会启动回滚定时器:若超时前未调用 uci_confirm,mcpd 会还原第一次变更之前的配置。只有变更必须不经确认就保留时才传 rollback=false。它不重载受影响的服务 —— 那要用 uci_apply(会加入同一回滚窗口)。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{\"config\":{\"type\":\"string\",\"description\":\"config name; omit for all / 配置名,省略表示全部\"},\"rollback\":{\"type\":\"boolean\",\"description\":\"arm the auto-revert timer (default true) / 是否启动自动回滚,默认 true\"},\"timeout\":{\"type\":\"integer\",\"description\":\"seconds to wait for confirm, 1..600 (default 30) / 等待确认的秒数\"}},\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_WRITE,
		.annotations = {
			.valid = true,
			.read_only_hint = false,
			.destructive_hint = false,
			.idempotent_hint = true,
			.open_world_hint = false,
		},
		.handler = tool_uci_commit,
	},
	{
		.name = "uci_confirm",
		.title = "Confirm configuration / 确认配置",
		.description =
			"Cancel the pending rollback, keeping the applied configuration. This is the human-said-yes step; without it, OpenWrt reverts the change when the timer expires. / 取消待执行的回滚,保留已应用的配置。这就是人工确认那一步;不做它,OpenWrt 会在定时器到期时还原变更。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_WRITE,
		.annotations = {
			.valid = true,
			.read_only_hint = false,
			.destructive_hint = false,
			.idempotent_hint = true,
			.open_world_hint = false,
		},
		.handler = tool_uci_confirm,
	},
	{
		.name = "uci_get",
		.title = "Read a UCI value / 读取 UCI 配置值",
		.description =
			"Read one UCI configuration value by its dotted path, e.g. "
			"network.lan.ipaddr or network.lan (a whole section). / 按点分路径"
			"读取单个 UCI 配置值,例如 network.lan.ipaddr,或整节 network.lan。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{"
			"\"key\":{\"type\":\"string\",\"description\":"
			"\"dotted UCI path / 点分 UCI 路径\"}"
			"},\"required\":[\"key\"],\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_READ,
		.annotations = {
			.valid = true,
			.read_only_hint = true,
			.destructive_hint = false,
			.idempotent_hint = true,
			.open_world_hint = false,
		},
		.handler = tool_uci_get,
	},
	{
		.name = "uci_revert",
		.title = "Discard staged changes / 丢弃暂存变更",
		.description =
			"Drop staged UCI changes without touching what is on disk. Use it to undo a uci_set that has not been committed. / 丢弃暂存的 UCI 变更,不影响磁盘上的内容。用于撤销尚未 commit 的 uci_set。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{\"config\":{\"type\":\"string\",\"description\":\"config name; omit for all / 配置名,省略表示全部\"}},\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_WRITE,
		.annotations = {
			.valid = true,
			.read_only_hint = false,
			.destructive_hint = false,
			.idempotent_hint = true,
			.open_world_hint = false,
		},
		.handler = tool_uci_revert,
	},
	{
		.name = "uci_set",
		.title = "Stage a UCI value / 暂存 UCI 配置值",
		.description =
			"Stage a configuration value by dotted key. NOTHING is written to disk yet: review with uci_show, then uci_commit to persist and uci_apply to make it take effect. / 按点分键暂存一个配置值。此时什么都不落盘:先用 uci_show 复核,再 uci_commit 持久化、uci_apply 使其生效。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"string\",\"description\":\"full config.section.option path pointing at a named section / 指向命名节的完整三段路径\"},\"value\":{\"type\":\"string\",\"description\":\"new value / 新值\"}},\"required\":[\"key\",\"value\"],\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_WRITE,
		.annotations = {
			.valid = true,
			.read_only_hint = false,
			.destructive_hint = false,
			.idempotent_hint = true,
			.open_world_hint = false,
		},
		.handler = tool_uci_set,
	},
	{
		.name = "uci_show",
		.title = "Dump UCI configuration / 导出 UCI 配置树",
		.description =
			"Dump a whole UCI config file as a nested object, or the entire "
			"configuration tree when no config is given. / 以嵌套对象形式导出"
			"单个 UCI 配置文件;不指定 config 时导出整棵配置树。",
		.input_schema =
			"{\"type\":\"object\",\"properties\":{"
			"\"config\":{\"type\":\"string\",\"description\":"
			"\"config name such as network or wireless; omit for all / 配置文件"
			"名,如 network、wireless;省略表示全部\"}"
			"},\"additionalProperties\":false}",
		.class = MCP_TOOL_CLASS_READ,
		.annotations = {
			.valid = true,
			.read_only_hint = true,
			.destructive_hint = false,
			.idempotent_hint = true,
			.open_world_hint = false,
		},
		.handler = tool_uci_show,
	},
};

#define MCP_TOOLS_COUNT (sizeof(mcp_tools) / sizeof(mcp_tools[0]))

/*
 * Cached "tools" array for tools/list. Parsing eleven schema strings on every
 * call would be pure waste, and tools/list is normally called exactly once per
 * session.
 * tools/list 用的缓存数组。每次调用都重新解析 schema 纯属浪费,而 tools/list
 * 每个会话通常只调用一次。
 */
static json_object *tools_list_cache;

unsigned int mcp_tools_count(void)
{
	return (unsigned int)MCP_TOOLS_COUNT;
}

const struct mcp_tool *mcp_tool_find(const char *name)
{
	size_t i;

	if (!name)
		return NULL;

	for (i = 0; i < MCP_TOOLS_COUNT; i++) {
		if (strcmp(mcp_tools[i].name, name) == 0)
			return &mcp_tools[i];
	}

	return NULL;
}

static json_object *schema_to_object(const struct mcp_tool *t)
{
	json_object *schema;

	schema = json_tokener_parse(t->input_schema);
	if (!schema) {
		/* The schema is a compile-time constant, so this can only be a
		 * coding error; degrade to a permissive object rather than
		 * advertising a tool with a broken schema.
		 * schema 是编译期常量,走到这里只可能是代码错误;退化成宽松对象,
		 * 而不是对外宣告一个坏 schema 的工具。 */
		MCP_ERR("tool %s has an unparsable input schema", t->name);
		return json_object_new_object();
	}

	return schema;
}

json_object *mcp_tools_build_list(void)
{
	json_object *arr, *o, *ann;
	size_t i;

	if (tools_list_cache)
		return json_object_get(tools_list_cache);

	arr = json_object_new_array();
	if (!arr)
		return NULL;

	for (i = 0; i < MCP_TOOLS_COUNT; i++) {
		const struct mcp_tool *t = &mcp_tools[i];

		o = json_object_new_object();
		json_object_object_add(o, "name", json_object_new_string(t->name));
		json_object_object_add(o, "title", json_object_new_string(t->title));
		json_object_object_add(o, "description",
				       json_object_new_string(t->description));
		json_object_object_add(o, "inputSchema", schema_to_object(t));

		if (t->annotations.valid) {
			ann = json_object_new_object();
			json_object_object_add(ann, "readOnlyHint",
					       json_object_new_boolean(t->annotations.read_only_hint));
			json_object_object_add(ann, "destructiveHint",
					       json_object_new_boolean(t->annotations.destructive_hint));
			json_object_object_add(ann, "idempotentHint",
					       json_object_new_boolean(t->annotations.idempotent_hint));
			json_object_object_add(ann, "openWorldHint",
					       json_object_new_boolean(t->annotations.open_world_hint));
			json_object_object_add(o, "annotations", ann);
		}

		json_object_array_add(arr, o);
	}

	tools_list_cache = arr;

	return json_object_get(tools_list_cache);
}

void mcp_tools_invalidate_cache(void)
{
	if (tools_list_cache) {
		json_object_put(tools_list_cache);
		tools_list_cache = NULL;
	}
}

/*
 * Render a domain value to text for the content envelope.
 *
 * [Ownership / 所有权] Returns a heap copy the caller must free.
 * [Trap / 陷阱] json_object_to_json_string_ext() returns a pointer into the
 * object's OWN internal buffer: never free() it, and never use it after the
 * object is released. An earlier version stored that pointer in a variable it
 * then free()d, producing a double free. Copy, always.
 * json_object_to_json_string_ext() 返回的是对象**内部缓冲**的指针:绝不能
 * free(),也不能在对象释放后再用。早先版本把它当堆内存释放,导致 double free。
 * 一律复制。
 */
static char *domain_to_text(json_object *domain)
{
	const char *s;

	if (!domain)
		return strdup("{}");

	if (json_object_is_type(domain, json_type_string))
		return strdup(json_object_get_string(domain));

	s = json_object_to_json_string_ext(domain, JSON_C_TO_STRING_PLAIN);

	return strdup(s ? s : "{}");
}

static json_object *wrap_text(const char *text, bool is_error)
{
	json_object *out = json_object_new_object();
	json_object *content = json_object_new_array();
	json_object *item = json_object_new_object();

	if (!out || !content || !item) {
		if (out)
			json_object_put(out);
		if (content)
			json_object_put(content);
		if (item)
			json_object_put(item);
		return NULL;
	}

	json_object_object_add(item, "type", json_object_new_string("text"));
	json_object_object_add(item, "text",
			       json_object_new_string(text ? text : ""));
	json_object_array_add(content, item);

	json_object_object_add(out, "content", content);
	json_object_object_add(out, "isError", json_object_new_boolean(is_error));

	return out;
}

json_object *mcp_tools_wrap_result(json_object *domain)
{
	char *text = domain_to_text(domain);
	json_object *out = wrap_text(text, false);

	free(text);
	if (domain)
		json_object_put(domain);

	return out;
}

json_object *mcp_tools_wrap_error(json_object *error)
{
	char *text;
	json_object *out;

	if (!error)
		text = strdup("tool execution failed");
	else if (json_object_is_type(error, json_type_string))
		text = strdup(json_object_get_string(error));
	else
		text = domain_to_text(error);

	out = wrap_text(text, true);

	free(text);
	if (error)
		json_object_put(error);

	return out;
}
