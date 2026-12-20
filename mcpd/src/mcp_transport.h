/*
 * mcp_transport.h - message transport abstraction / 传输层抽象
 *
 * [Intent / 意图] The protocol layer knows nothing about file descriptors or
 * sockets, so the V3 HTTP+SSE transport becomes a new file rather than a change
 * to mcp_protocol.c.
 * 协议层对 fd 与 socket 完全无知,于是 V3 的 HTTP+SSE 只是新增一个文件,
 * 而不是去改 mcp_protocol.c。
 *
 * [Layering / 分层] The stdio implementation depends on libc only -- no uloop.
 * Whoever owns the event loop (mcpd.c in production, a plain read loop in the
 * host test binary) reads bytes and hands them to mcp_stdio_feed(); this keeps
 * line framing and stdout protection testable on a development machine.
 * stdio 实现只依赖 libc,不依赖 uloop。谁拥有事件循环(生产环境是 mcpd.c,
 * 宿主测试程序是普通 read 循环)就负责读字节并交给 mcp_stdio_feed(),
 * 这样行分帧与 stdout 保护都能在开发机上测试。
 */
#ifndef MCPD_MCP_TRANSPORT_H
#define MCPD_MCP_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>

#include <json-c/json.h>

struct mcp_transport;

/* Called once per complete message, without its trailing newline.
 * Returning non-zero asks the session to end.
 * 每收到一条完整消息(不含换行)调用一次;返回非 0 表示要求结束会话。 */
typedef int (*mcp_transport_recv_cb)(void *priv, const char *line, size_t len);

struct mcp_transport_ops {
	int (*start)(struct mcp_transport *t, mcp_transport_recv_cb cb, void *priv);
	int (*send)(struct mcp_transport *t, json_object *msg);
	void (*stop)(struct mcp_transport *t);
};

struct mcp_transport {
	const char *name;
	const struct mcp_transport_ops *ops;
	void *priv;
};

/*
 * Create the stdio transport.
 *
 * [Side effect / 副作用] This is where stdout is protected: the real fd 1 is
 * duplicated into a private fd used for JSON-RPC, and fd 1 is then pointed at
 * stderr. Afterwards no printf, no library and no future code path can corrupt
 * the protocol stream by writing to stdout -- structural, not a matter of
 * discipline.
 * stdout 保护就发生在这里:真正的 fd 1 被复制成专供 JSON-RPC 的私有 fd,
 * 随后 fd 1 被指向 stderr。此后任何 printf、任何库、任何将来新增的代码路径都
 * 无法通过写 stdout 破坏协议流 —— 这是结构性保护,不是纪律问题。
 */
struct mcp_transport *mcp_transport_stdio_new(void);
void mcp_transport_free(struct mcp_transport *t);

/* The fd carrying JSON-RPC output (the saved original stdout). */
int mcp_stdio_output_fd(struct mcp_transport *t);

/* The fd to watch for input. */
int mcp_stdio_input_fd(struct mcp_transport *t);

/*
 * Feed raw input bytes. Complete lines are dispatched to the callback
 * registered with start().
 *
 * [Robustness / 健壮性] A line longer than MCP_MAX_LINE is discarded up to the
 * next newline instead of growing the buffer without bound, so a peer that
 * never sends a newline cannot exhaust memory.
 * 超过 MCP_MAX_LINE 的行会被丢弃到下一个换行,而不是让缓冲无限增长;
 * 因此一个只发字节不发换行的对端无法耗尽内存。
 */
int mcp_stdio_feed(struct mcp_transport *t, const char *data, size_t len);

#endif /* MCPD_MCP_TRANSPORT_H */
