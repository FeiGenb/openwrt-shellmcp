/*
 * jsonrpc.c - JSON-RPC 2.0 envelope layer / JSON-RPC 2.0 信封层实现
 */
#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#include "jsonrpc.h"
#include "mcp_log.h"

/*
 * [Intent / 意图] Serialization flags for the stdout channel.
 * JSON_C_TO_STRING_PLAIN keeps the message on one line (no indentation, no
 * newlines). NOSLASHESCAPE avoids "\/" so paths survive byte-identical, which
 * matters for ubus object names and uci keys.
 * stdout 通道的序列化标志位。PLAIN 保证消息只占一行(无缩进、无换行);
 * NOSLASHESCAPE 避免把 "/" 转义成 "\/",让 ubus 对象名与 uci 路径保持原样。
 */
#if defined(JSON_C_TO_STRING_NOSLASHESCAPE)
#  define JSONRPC_JSON_FLAGS	(JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE)
#else
#  define JSONRPC_JSON_FLAGS	(JSON_C_TO_STRING_PLAIN)
#endif

/* Index of the first byte that is not JSON-insignificant whitespace, or `len`
 * when the whole range is blank.
 * 返回第一个非空白字节的下标;整个区间都是空白时返回 len。 */
static size_t first_nonspace(const char *buf, size_t start, size_t len)
{
	size_t i;

	for (i = start; i < len; i++) {
		unsigned char c = (unsigned char)buf[i];

		if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
			return i;
	}

	return len;
}

enum jsonrpc_parse_result jsonrpc_parse(const char *buf, size_t len,
					struct jsonrpc_msg *out)
{
	struct json_tokener *tok;
	enum json_tokener_error jerr;
	json_object *root, *tmp, *idobj = NULL;
	bool id_member_present;
	size_t start;
#if defined(JSON_C_VERSION_NUM) && (JSON_C_VERSION_NUM >= 0x000D00)
	size_t consumed = 0;
#endif

	memset(out, 0, sizeof(*out));

	if (!buf || len == 0)
		return JSONRPC_PARSE_EMPTY;

	/* Clients occasionally emit a bare newline as a keep-alive; that is not
	 * an error, it is simply nothing to do.
	 * 客户端有时会发一个空行当作保活;这不是错误,只是无事可做。 */
	start = first_nonspace(buf, 0, len);
	if (start == len)
		return JSONRPC_PARSE_EMPTY;

	/* JSON-RPC 2.0 messages are objects (MCP does not support batching), so a
	 * cheap first-character check rejects scalars and arrays up front.
	 * This is not merely an optimization: with an exact known length,
	 * json_tokener_parse_ex reports json_tokener_continue for a top-level
	 * bare literal such as "null", which would be misreported as a syntax
	 * error instead of an invalid request.
	 * JSON-RPC 2.0 消息必须是对象(MCP 不支持批量),故先用首字符做廉价筛除。
	 * 这不只是优化:在给定精确长度时,json_tokener_parse_ex 对 "null" 这类
	 * 顶层裸字面量会返回 json_tokener_continue,会被误判成语法错误。
	 */
	if (buf[start] != '{')
		return JSONRPC_PARSE_NOT_OBJECT;

	/* json_tokener_parse_ex takes an int length; refuse absurd input rather
	 * than silently truncating it into a different message.
	 * parse_ex 的长度参数是 int:与其静默截断成另一条消息,不如直接拒绝。 */
	if (len > (size_t)INT_MAX)
		return JSONRPC_PARSE_SYNTAX;

	tok = json_tokener_new();
	if (!tok)
		return JSONRPC_PARSE_SYNTAX;

	/* Strict mode rejects comments, single quotes and trailing commas --
	 * things a conforming JSON-RPC peer never sends.
	 * 严格模式拒绝注释、单引号、尾随逗号 —— 合规对端不会发这些。 */
	json_tokener_set_flags(tok, JSON_TOKENER_STRICT);

	root = json_tokener_parse_ex(tok, buf, (int)len);
	jerr = json_tokener_get_error(tok);
#if defined(JSON_C_VERSION_NUM) && (JSON_C_VERSION_NUM >= 0x000D00)
	consumed = json_tokener_get_parse_end(tok);
#endif
	json_tokener_free(tok);

	if (jerr != json_tokener_success)
		return JSONRPC_PARSE_SYNTAX;

	/* A bare JSON "null" parses to a NULL pointer in json-c. */
	if (!root)
		return JSONRPC_PARSE_NOT_OBJECT;

#if defined(JSON_C_VERSION_NUM) && (JSON_C_VERSION_NUM >= 0x000D00)
	/* Trailing garbage means the client packed several messages onto one
	 * line. Handling only the first would silently drop the rest, so treat
	 * it as a hard error instead.
	 * 尾部有垃圾说明客户端把多条消息塞进了一行。只处理第一条会静默丢弃其余,
	 * 比报错危险得多,因此按硬错误处理。 */
	if (consumed > 0 && consumed <= len && first_nonspace(buf, consumed, len) < len) {
		json_object_put(root);
		return JSONRPC_PARSE_SYNTAX;
	}
#endif

	if (!json_object_is_type(root, json_type_object)) {
		json_object_put(root);
		return JSONRPC_PARSE_NOT_OBJECT;
	}

	/* "jsonrpc" is mandatory and must be exactly "2.0".
	 * "jsonrpc" 是必填字段,且必须精确等于 "2.0"。 */
	if (!json_object_object_get_ex(root, "jsonrpc", &tmp) || !tmp ||
	    !json_object_is_type(tmp, json_type_string) ||
	    strcmp(json_object_get_string(tmp), "2.0") != 0) {
		/* Salvage the id so the client can still correlate the error. */
		out->has_id_member = json_object_object_get_ex(root, "id", &idobj);
		if (idobj)
			out->id = json_object_get(idobj);
		json_object_put(root);
		return JSONRPC_PARSE_BAD_VERSION;
	}

	/* Presence of the "id" member decides Request vs Notification --
	 * not whether the value happens to be JSON null.
	 * 判定 Request 还是 Notification 看的是 "id" **成员是否存在**,
	 * 而不是它的值是否为 JSON null。 */
	id_member_present = json_object_object_get_ex(root, "id", &idobj);

	if (json_object_object_get_ex(root, "method", &tmp) && tmp &&
	    json_object_is_type(tmp, json_type_string)) {
		out->kind = id_member_present ? JSONRPC_MSG_REQUEST
					      : JSONRPC_MSG_NOTIFICATION;
		out->method = json_object_get_string(tmp);

		if (json_object_object_get_ex(root, "params", &tmp) && tmp)
			out->params = tmp;
		else
			out->params = NULL;

		out->has_id_member = id_member_present;

		/* Keep the id's JSON type intact (number stays number, string stays
		 * string) so the client can match it back to its request.
		 * For a JSON null id, idobj is NULL and json_object_get(NULL) yields
		 * NULL -- exactly the representation we want. */
		if (id_member_present)
			out->id = json_object_get(idobj);

		out->root = root;
		return JSONRPC_PARSE_OK;
	}

	/* A response received by the server: relevant once server-initiated
	 * requests exist (V2 elicitation / V3 sampling). */
	if (id_member_present &&
	    (json_object_object_get_ex(root, "result", &tmp) ||
	     json_object_object_get_ex(root, "error", &tmp))) {
		out->kind = JSONRPC_MSG_RESPONSE;
		out->has_id_member = true;
		out->id = json_object_get(idobj);
		out->root = root;
		return JSONRPC_PARSE_OK;
	}

	out->has_id_member = id_member_present;
	if (id_member_present)
		out->id = json_object_get(idobj);

	json_object_put(root);
	return JSONRPC_PARSE_NO_METHOD;
}

void jsonrpc_msg_release(struct jsonrpc_msg *msg)
{
	if (!msg)
		return;

	if (msg->root) {
		json_object_put(msg->root);
		msg->root = NULL;
	}
	if (msg->id) {
		json_object_put(msg->id);
		msg->id = NULL;
	}

	msg->params = NULL;
	msg->method = NULL;
	msg->kind = JSONRPC_MSG_UNKNOWN;
	msg->has_id_member = false;
}

json_object *jsonrpc_error_for_parse(const struct jsonrpc_msg *msg,
				     enum jsonrpc_parse_result r)
{
	json_object *id = msg ? msg->id : NULL;

	switch (r) {
	case JSONRPC_PARSE_SYNTAX:
		return jsonrpc_error_new(id, JSONRPC_ERR_PARSE,
					 "Parse error", NULL);
	case JSONRPC_PARSE_NOT_OBJECT:
	case JSONRPC_PARSE_NO_METHOD:
		return jsonrpc_error_new(id, JSONRPC_ERR_INVALID_REQ,
					 "Invalid Request", NULL);
	case JSONRPC_PARSE_BAD_VERSION:
		return jsonrpc_error_new(id, JSONRPC_ERR_INVALID_REQ,
					 "Invalid Request: \"jsonrpc\" must be \"2.0\"",
					 NULL);
	case JSONRPC_PARSE_EMPTY:
	case JSONRPC_PARSE_OK:
	default:
		/* Nothing to answer: a blank line and a notification are both
		 * "no response expected".
		 * 都无需响应:空行与通知都不期待回复。 */
		return NULL;
	}
}

json_object *jsonrpc_response_new(json_object *id, json_object *result)
{
	json_object *o;

	o = json_object_new_object();
	if (!o) {
		if (result)
			json_object_put(result);
		return NULL;
	}

	json_object_object_add(o, "jsonrpc", json_object_new_string("2.0"));

	/* Echo the id unchanged -- see the ownership note in jsonrpc.h. */
	if (id)
		json_object_object_add(o, "id", json_object_get(id));
	else
		json_object_object_add(o, "id", json_object_new_null());

	json_object_object_add(o, "result",
			       result ? result : json_object_new_object());

	return o;
}

json_object *jsonrpc_error_new(json_object *id, int code, const char *message,
			       json_object *data)
{
	json_object *o, *e;

	o = json_object_new_object();
	e = o ? json_object_new_object() : NULL;

	if (!o || !e) {
		if (o)
			json_object_put(o);
		if (e)
			json_object_put(e);
		if (data)
			json_object_put(data);
		return NULL;
	}

	json_object_object_add(e, "code", json_object_new_int(code));
	json_object_object_add(e, "message",
			       json_object_new_string(message ? message : "error"));
	if (data)
		json_object_object_add(e, "data", data);

	json_object_object_add(o, "jsonrpc", json_object_new_string("2.0"));
	if (id)
		json_object_object_add(o, "id", json_object_get(id));
	else
		json_object_object_add(o, "id", json_object_new_null());
	json_object_object_add(o, "error", e);

	return o;
}

char *jsonrpc_serialize_line(json_object *msg)
{
	const char *s;
	size_t len = 0;
	char *out;

	if (!msg)
		return NULL;

	s = json_object_to_json_string_length(msg, JSONRPC_JSON_FLAGS, &len);
	if (!s)
		return NULL;

	out = malloc(len + 1);
	if (!out)
		return NULL;

	memcpy(out, s, len);
	out[len] = '\0';

	return out;
}

/*
 * writev() retrying on partial writes and EINTR.
 * [Intent / 意图] The output fd is normally blocking; if it is not, waiting on
 * POLLOUT is used instead of a busy loop, so a slow client cannot burn CPU.
 * 输出 fd 正常应为阻塞;若不慎为非阻塞,用 POLLOUT 等待而不是忙等,
 * 免得慢客户端把 CPU 烧掉。
 */
static int writev_all(int fd, struct iovec *iov, int iovcnt)
{
	int idx = 0;

	while (idx < iovcnt) {
		ssize_t n = writev(fd, &iov[idx], iovcnt - idx);

		if (n < 0) {
			if (errno == EINTR)
				continue;

			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				struct pollfd pfd = { .fd = fd, .events = POLLOUT };

				if (poll(&pfd, 1, 1000) <= 0)
					return -1;
				continue;
			}

			return -1;
		}

		if (n == 0)
			return -1;

		while (idx < iovcnt && (size_t)n >= iov[idx].iov_len) {
			n -= (ssize_t)iov[idx].iov_len;
			idx++;
		}

		if (idx < iovcnt && n > 0) {
			iov[idx].iov_base = (char *)iov[idx].iov_base + n;
			iov[idx].iov_len -= (size_t)n;
		}
	}

	return 0;
}

int jsonrpc_send_line(int fd, json_object *msg)
{
	const char *s;
	size_t len = 0;
	struct iovec iov[2];
	char nl = '\n';

	if (!msg || fd < 0)
		return -1;

	s = json_object_to_json_string_length(msg, JSONRPC_JSON_FLAGS, &len);
	if (!s)
		return -1;

	/* Single writev keeps the message and its newline in one syscall; under
	 * PIPE_BUF it is also atomic against a concurrent writer.
	 * 用一次 writev 把消息和换行一起写出;不超过 PIPE_BUF 时对并发写者也是原子的。 */
	iov[0].iov_base = (void *)(uintptr_t)s;
	iov[0].iov_len = len;
	iov[1].iov_base = &nl;
	iov[1].iov_len = 1;

	if (writev_all(fd, iov, 2) < 0) {
		MCP_ERR("failed to write JSON-RPC message: %s", strerror(errno));
		return -1;
	}

	return (int)(len + 1);
}
