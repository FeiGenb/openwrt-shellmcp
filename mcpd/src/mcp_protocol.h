/*
 * mcp_protocol.h - MCP lifecycle and dispatch / MCP 生命周期与方法分发
 *
 * [Scope / 职责] Owns the session state machine, protocol version negotiation,
 * method routing, and argument validation. Knows nothing about ubus or uci --
 * it reaches the system only through the tool registry and the bridges.
 * 负责会话状态机、协议版本协商、方法路由与参数校验。完全不认识 ubus/uci,
 * 只通过工具注册表与 bridge 触达系统。
 */
#ifndef MCPD_MCP_PROTOCOL_H
#define MCPD_MCP_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>

#include <json-c/json.h>

#include "jsonrpc.h"
#include "mcp_tools.h"

#ifndef MCPD_VERSION
#define MCPD_VERSION "0.1.0"
#endif

/*
 * Versions this server can speak. The first entry is the newest and is what we
 * fall back to when the client asks for something we do not know.
 * 本服务器支持的协议版本。第一项是最新版,当客户端请求未知版本时回退到它。
 */
#define MCP_PROTOCOL_VERSION_LATEST	"2025-06-18"
#define MCP_PROTOCOL_VERSION_LEGACY	"2024-11-05"

enum mcp_session_state {
	MCP_SESSION_NEW = 0,	/* nothing received yet                 */
	MCP_SESSION_INITIALIZING,/* initialize answered, awaiting initialized */
	MCP_SESSION_READY,	/* normal operation                     */
	MCP_SESSION_CLOSING,	/* shutdown requested / stdin closed    */
};

struct mcp_client_capabilities {
	bool roots;
	bool roots_list_changed;
	bool sampling;
	bool elicitation;
	bool elicitation_form;	/* form mode, as opposed to URL mode */
};

struct mcp_session {
	enum mcp_session_state state;
	char protocol_version[16];
	char client_name[64];
	char client_version[32];
	struct mcp_client_capabilities client_caps;
	unsigned long requests_handled;
};

struct mcp_acl_table;
struct mcp_hint_table;
struct mcp_transport;

struct mcp_plugin_table;

struct mcp_server {
	struct mcp_session session;
	/* Declarative plugin tools (form A, see plugins_loader.h); may be NULL.
	 * 声明式插件工具(形态 A,见 plugins_loader.h);可为 NULL。 */
	struct mcp_plugin_table *plugins;
	struct mcp_acl_table *acl;	/* owned elsewhere; may be NULL */
	struct mcp_hint_table *hints;	/* owned elsewhere; may be NULL */
	struct mcp_transport *transport;
	/* Writable hints directory for mcp_propose_hint; NULL disables the tool. */
	const char *hints_auto_dir;
	/* Staging directory for mcp_propose_acl; NULL disables the tool. */
	const char *acl_pending_dir;
};

void mcp_server_init(struct mcp_server *srv);

/*
 * Pick the protocol version to answer with.
 * [Spec / 规范] If the client's version is one we support, echo it; otherwise
 * answer with our newest supported version, which the client may then accept or
 * disconnect over. Returning the client's unknown version would be a lie.
 * 客户端版本受支持则原样回显;否则回本机支持的最新版,由客户端决定接受还是断开。
 * 回显一个自己不认识的版本等于撒谎。
 */
const char *mcp_negotiate_version(const char *client_version);

/*
 * Handle one parsed message.
 * On success *reply holds an owned response object, or NULL when the message
 * needs no response (a notification, or a blank/idle message).
 * Returns 0 normally; -1 only for a fatal transport error.
 * 处理一条已解析消息。成功时 *reply 为拥有所有权的响应对象,或 NULL 表示无需响应
 * (通知等)。正常返回 0;仅在致命传输错误时返回 -1。
 */
int mcp_server_handle(struct mcp_server *srv, struct jsonrpc_msg *msg,
		      json_object **reply);

/* Parse one line, handle it, and send the reply through the transport.
 * 解析一行、处理、并经传输层发出响应。 */
int mcp_server_handle_line(struct mcp_server *srv, const char *line, size_t len);

#endif /* MCPD_MCP_PROTOCOL_H */
