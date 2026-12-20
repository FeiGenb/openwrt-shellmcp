/*
 * jsonrpc.h - JSON-RPC 2.0 envelope layer / JSON-RPC 2.0 信封层
 *
 * [Scope / 职责] Turn one line of text into a typed message, and build/emit
 * responses. Knows nothing about MCP method names or about ubus/uci.
 * 把一行文本变成有类型的消息,并构造/发出响应。不认识任何 MCP 方法名,
 * 也不碰 ubus/uci。
 *
 * [Ownership contract / 所有权约定]  —— 违反此约定会导致内存泄漏或 double free
 *   jsonrpc_parse():
 *     OK          -> out->root 与 out->id 均为**拥有**引用,必须
 *                    jsonrpc_msg_release() 释放;method/params 是借用 root 的指针。
 *     其他失败码   -> out->root 为 NULL,out->id 可能持有一个**拥有**引用
 *                    (用于把错误响应关联回原请求),同样必须 release。
 *   jsonrpc_response_new()/jsonrpc_error_new():
 *     result/data 的所有权**转移**给本函数(被消费);id 不转移(内部 get 增引用)。
 *     返回值由调用者释放。
 */
#ifndef MCPD_JSONRPC_H
#define MCPD_JSONRPC_H

#include <stdbool.h>
#include <stddef.h>

#include <json-c/json.h>

/* ---------- JSON-RPC 2.0 standard error codes / 标准错误码 ---------- */
#define JSONRPC_ERR_PARSE		(-32700)
#define JSONRPC_ERR_INVALID_REQ		(-32600)
#define JSONRPC_ERR_METHOD_NOT_FOUND	(-32601)
#define JSONRPC_ERR_INVALID_PARAMS	(-32602)
#define JSONRPC_ERR_INTERNAL		(-32603)

/* ---------- MCP 2025-06-18 additional error codes / MCP 额外错误码 ---------- */
#define MCP_ERR_RESOURCE_NOT_FOUND	(-32002)

enum jsonrpc_msg_kind {
	JSONRPC_MSG_UNKNOWN = 0,
	JSONRPC_MSG_REQUEST,		/* method + id member present      */
	JSONRPC_MSG_NOTIFICATION,	/* method, no id member            */
	JSONRPC_MSG_RESPONSE,		/* id + result|error               */
	JSONRPC_MSG_INVALID,
};

struct jsonrpc_msg {
	enum jsonrpc_msg_kind kind;
	json_object *root;	/* owned; NULL on parse failure      */

	/*
	 * [Important / 重要] json-c represents JSON null as a NULL pointer, so a
	 * NULL id is ambiguous: it can mean "no id member" (a notification) OR
	 * "id member present with JSON null value" (a request). Always use
	 * has_id_member -- never `id != NULL` -- to tell the two apart.
	 * json-c 用 NULL 指针表示 JSON null,所以 id 为 NULL 有歧义:既可能是
	 * "没有 id 成员"(通知),也可能是"id 成员存在但值为 JSON null"(请求)。
	 * 必须靠 has_id_member 区分,**不要**用 `id != NULL` 判断。
	 */
	bool has_id_member;
	json_object *id;	/* owned; a JSON null id is stored as NULL */
	const char *method;	/* borrowed from root                */
	json_object *params;	/* borrowed from root; may be NULL   */
};

enum jsonrpc_parse_result {
	JSONRPC_PARSE_OK = 0,
	JSONRPC_PARSE_EMPTY,		/* blank line -> ignore silently  */
	JSONRPC_PARSE_SYNTAX,		/* -> -32700                      */
	JSONRPC_PARSE_NOT_OBJECT,	/* -> -32600                      */
	JSONRPC_PARSE_BAD_VERSION,	/* "jsonrpc" != "2.0" -> -32600   */
	JSONRPC_PARSE_NO_METHOD,	/* neither method nor result -> -32600 */
};

/*
 * Parse one complete, single-line JSON-RPC message.
 * 解析一条完整的单行 JSON-RPC 消息。
 *
 * [Precondition / 前置] buf need not be NUL-terminated; len is authoritative.
 * buf 不必以 NUL 结尾,len 才是权威长度。
 *
 * [Contract / 契约] `out` is zeroed on entry. If the same struct is reused for
 * a second message, the caller MUST call jsonrpc_msg_release() on the previous
 * result first -- otherwise the owned id reference it still holds is leaked
 * silently. Getting this wrong is easy; LeakSanitizer is the only thing that
 * reliably catches it.
 * 进入时 `out` 会被清零。若用同一个结构体接收第二条消息,调用者**必须**先对上一次
 * 的结果调用 jsonrpc_msg_release(),否则其持有的 id 引用会被静默泄漏。这个错误
 * 很容易犯,而只有 LeakSanitizer 能可靠地抓到它。
 */
enum jsonrpc_parse_result jsonrpc_parse(const char *buf, size_t len,
					struct jsonrpc_msg *out);

/* Release everything jsonrpc_parse() handed out. Safe on a zeroed struct.
 * 释放 jsonrpc_parse() 交出的一切;对已清零的结构体调用是安全的。 */
void jsonrpc_msg_release(struct jsonrpc_msg *msg);

/* Build the error response matching a parse failure; NULL for EMPTY/OK
 * (a notification or a blank line must never be answered).
 * 根据解析失败类型构造错误响应;EMPTY/OK 返回 NULL(空行与通知绝不回应)。 */
json_object *jsonrpc_error_for_parse(const struct jsonrpc_msg *msg,
				     enum jsonrpc_parse_result r);

/*
 * Build a success response. result ownership is CONSUMED; NULL becomes an
 * empty object, because MCP success results are always an object.
 * Passing a NULL id emits "id":null, which is the correct reply for a request
 * whose id could not be determined.
 * 构造成功响应。result 所有权被消费;传 NULL 自动用空对象 —— MCP 的成功结果
 * 永远是对象。id 传 NULL 会输出 "id":null,这正是无法确定原请求 id 时的正确回法。
 */
json_object *jsonrpc_response_new(json_object *id, json_object *result);

/* Build an error response. data ownership is CONSUMED; NULL omits "data".
 * 构造错误响应。data 所有权被消费;传 NULL 则省略 "data" 字段。 */
json_object *jsonrpc_error_new(json_object *id, int code, const char *message,
			       json_object *data);

/*
 * Serialize to a single line WITHOUT the trailing newline (heap, caller frees).
 * 序列化成不含换行的一行文本(堆分配,调用者释放)。
 *
 * [Invariant / 不变量] Never emits a raw newline -- stdio transport requires
 * exactly one message per line. Pretty-printing flags must never reach here.
 * 绝不输出裸换行 —— stdio 传输要求一行一条消息;美化输出的 flag 绝不能进这里。
 */
char *jsonrpc_serialize_line(json_object *msg);

/* Serialize and write "msg\n" to fd. Returns bytes written, or -1.
 * 序列化并把 "msg\n" 写入 fd;返回写入字节数,失败返回 -1。 */
int jsonrpc_send_line(int fd, json_object *msg);

#endif /* MCPD_JSONRPC_H */
