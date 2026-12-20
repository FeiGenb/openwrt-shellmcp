/*
 * mcp_types.h - shared configuration types / 配置层共享类型
 *
 * [Intent / 意图] hints and ACL files both come from one of two roots, and the
 * distinction is a security-relevant fact: core ships with the package and is
 * human-maintained, auto is proposed by AI and only becomes effective after the
 * user approves it.
 * hints 与 ACL 都来自两个根目录之一,而该区别具有安全含义:core 随包发布、
 * 由人维护;auto 由 AI 提议,必须用户批准后才生效。
 */
#ifndef MCPD_MCP_TYPES_H
#define MCPD_MCP_TYPES_H

enum mcp_source {
	MCP_SOURCE_CORE = 0,
	MCP_SOURCE_AUTO,
};

/* Stable string form, also used in logs and in "source" JSON fields. */
static inline const char *mcp_source_name(enum mcp_source s)
{
	return s == MCP_SOURCE_AUTO ? "auto" : "core";
}

#endif /* MCPD_MCP_TYPES_H */
