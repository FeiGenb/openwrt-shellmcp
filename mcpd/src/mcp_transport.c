/*
 * mcp_transport.c - stdio transport / stdio 传输实现
 *
 * Depends on libc + json-c only, so the framing rules and the stdout protection
 * are unit-testable off-device.
 * 只依赖 libc + json-c,因此行分帧规则与 stdout 保护可以在设备外单元测试。
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "jsonrpc.h"
#include "mcp_log.h"
#include "mcp_transport.h"
#include "mcp_util.h"

struct stdio_transport {
	struct mcp_transport base;	/* must stay first: we cast to/from it */
	int in_fd;
	int out_fd;

	char *buf;
	size_t len;
	size_t cap;
	bool overflow;			/* current line exceeded the cap */

	mcp_transport_recv_cb cb;
	void *cb_priv;
};

/* The base member is first, so this is a plain cast and not a container_of. */
static struct stdio_transport *st_of(struct mcp_transport *t)
{
	return (struct stdio_transport *)t;
}

static void fd_set_blocking(int fd)
{
	int flags = fcntl(fd, F_GETFL, 0);

	if (flags >= 0)
		fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
}

static int stdio_start(struct mcp_transport *t, mcp_transport_recv_cb cb,
		       void *priv)
{
	struct stdio_transport *st = st_of(t);

	st->cb = cb;
	st->cb_priv = priv;

	return 0;
}

static int stdio_send(struct mcp_transport *t, json_object *msg)
{
	struct stdio_transport *st = st_of(t);

	if (st->out_fd < 0)
		return -1;

	return jsonrpc_send_line(st->out_fd, msg) < 0 ? -1 : 0;
}

static void stdio_stop(struct mcp_transport *t)
{
	struct stdio_transport *st = st_of(t);

	free(st->buf);
	st->buf = NULL;
	st->len = 0;
	st->cap = 0;
	st->overflow = false;
}

static const struct mcp_transport_ops stdio_ops = {
	.start = stdio_start,
	.send = stdio_send,
	.stop = stdio_stop,
};

struct mcp_transport *mcp_transport_stdio_new(void)
{
	struct stdio_transport *st;
	int saved;

	st = calloc(1, sizeof(*st));
	if (!st)
		return NULL;

	/*
	 * Structural stdout protection.
	 * [Intent / 意图] Rather than trusting every current and future line of
	 * code (and every linked library) to keep quiet on fd 1, we take fd 1
	 * away from them: the real stdout becomes a private JSON-RPC channel and
	 * fd 1 is redirected to stderr, where noise is harmless.
	 * 与其信任现在和将来的每一行代码(以及每个被链接的库)都自觉不碰 fd 1,
	 * 不如把 fd 1 从它们手里拿走:真正的 stdout 变成私有 JSON-RPC 通道,
	 * fd 1 则改指 stderr,在那里噪音无害。
	 */
	saved = dup(STDOUT_FILENO);
	if (saved < 0) {
		MCP_ERR("cannot duplicate stdout: %s", strerror(errno));
		free(st);
		return NULL;
	}

	if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
		MCP_ERR("cannot redirect stdout to stderr: %s", strerror(errno));
		close(saved);
		free(st);
		return NULL;
	}

	/* A partially written response would be worse than a blocked write, so
	 * the RPC channel must be blocking.
	 * 写了一半的响应比阻塞更糟,因此 RPC 通道必须是阻塞的。 */
	fd_set_blocking(saved);

	st->in_fd = STDIN_FILENO;
	st->out_fd = saved;
	st->base.name = "stdio";
	st->base.ops = &stdio_ops;
	st->base.priv = st;

	return &st->base;
}

int mcp_stdio_output_fd(struct mcp_transport *t)
{
	if (!t || t->ops != &stdio_ops)
		return -1;

	return st_of(t)->out_fd;
}

int mcp_stdio_input_fd(struct mcp_transport *t)
{
	if (!t || t->ops != &stdio_ops)
		return -1;

	return st_of(t)->in_fd;
}

void mcp_transport_free(struct mcp_transport *t)
{
	struct stdio_transport *st;

	if (!t)
		return;

	st = st_of(t);

	if (t->ops && t->ops->stop)
		t->ops->stop(t);

	if (st->out_fd >= 0 && st->out_fd != STDOUT_FILENO)
		close(st->out_fd);

	free(st);
}

/* Grow the line buffer, honouring the hard cap. Returns false on OOM. */
static bool buffer_grow(struct stdio_transport *st)
{
	size_t ncap;
	char *nb;

	if (st->cap >= MCP_MAX_LINE)
		return true;	/* caller checks the cap and flags overflow */

	ncap = st->cap ? st->cap * 2 : 4096;
	if (ncap > MCP_MAX_LINE)
		ncap = MCP_MAX_LINE;

	nb = realloc(st->buf, ncap);
	if (!nb) {
		MCP_ERR("out of memory growing input buffer to %zu bytes", ncap);
		return false;
	}

	st->buf = nb;
	st->cap = ncap;

	return true;
}

int mcp_stdio_feed(struct mcp_transport *t, const char *data, size_t len)
{
	struct stdio_transport *st;
	size_t i;

	if (!t || t->ops != &stdio_ops || !data)
		return -1;

	st = st_of(t);

	for (i = 0; i < len; i++) {
		char c = data[i];

		if (c == '\n') {
			int rc = 0;

			if (st->overflow) {
				MCP_ERR("discarded an input line longer than %d bytes",
					MCP_MAX_LINE);
			} else {
				/* Tolerate CRLF: a Windows-hosted client would
				 * otherwise send a trailing '\r' inside the JSON.
				 * 容忍 CRLF:否则 Windows 上的客户端会把 '\r'
				 * 留在 JSON 里发过来。 */
				if (st->len > 0 && st->buf[st->len - 1] == '\r')
					st->len--;

				if (st->cb)
					rc = st->cb(st->cb_priv, st->buf, st->len);
			}

			st->len = 0;
			st->overflow = false;

			if (rc)
				return rc;

			continue;
		}

		if (st->overflow)
			continue;

		if (st->len + 1 > st->cap && !buffer_grow(st))
			return -1;

		/* buffer_grow() may have found the cap already reached; then the
		 * line is oversized and everything up to the next newline is
		 * dropped rather than buffered. */
		if (st->len >= st->cap) {
			MCP_ERR("input line exceeds %d bytes; discarding",
				MCP_MAX_LINE);
			st->overflow = true;
			continue;
		}

		st->buf[st->len++] = c;
	}

	return 0;
}
