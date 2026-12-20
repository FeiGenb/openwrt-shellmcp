/*
 * mcp_log.h - mcpd logging outlet / mcpd 统一日志出口
 *
 * [Intent / 意图] Under stdio transport, stdout carries JSON-RPC only; any log
 * written to stdout corrupts the protocol stream. This module funnels all logs
 * to syslog and stderr.
 * stdio 传输模式下 stdout 是 JSON-RPC 专用通道,任何日志写进 stdout 都会破坏
 * 协议流。本模块把日志统一导向 syslog 与 stderr。
 *
 * [Design / 设计] Depends only on POSIX <syslog.h> + stdio, deliberately NOT on
 * libubox's ulog. Consequence: every module at L2 and below stays free of
 * OpenWrt library dependencies and can be unit-tested on a stock dev machine.
 * ulog itself is a syslog wrapper, so no real capability is lost.
 * 刻意只依赖 POSIX <syslog.h> + stdio,不依赖 libubox 的 ulog。这样 L2 及以下
 * 所有模块都不依赖 OpenWrt 库,可在开发机上完整单元测试;而 ulog 底层同样是
 * syslog,没有真正的能力损失。
 */
#ifndef MCPD_MCP_LOG_H
#define MCPD_MCP_LOG_H

#include <stdbool.h>
#include <syslog.h>

/*
 * 初始化日志。use_stderr 为 false 时只写 syslog(适合由 procd 拉起的守护态)。
 * [前置条件] 应在任何 mcp_log() 调用之前执行一次。
 */
void mcp_log_open(const char *ident, bool use_stderr);

/* 关闭 syslog 连接。进程退出前调用,避免 fd 泄漏。 */
void mcp_log_close(void);

/* 设置阈值,取值同 syslog:LOG_DEBUG..LOG_EMERG(数值越小越严重)。 */
void mcp_log_set_level(int level);
int mcp_log_level(void);

/* 重新指向日志标识(热重载后 ident 一般不变,保留给将来用)。 */
const char *mcp_log_ident(void);

void mcp_log(int priority, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

#define MCP_ERR(fmt, ...)  mcp_log(LOG_ERR,     fmt, ## __VA_ARGS__)
#define MCP_WARN(fmt, ...) mcp_log(LOG_WARNING, fmt, ## __VA_ARGS__)
#define MCP_NOTE(fmt, ...) mcp_log(LOG_NOTICE,  fmt, ## __VA_ARGS__)
#define MCP_INFO(fmt, ...) mcp_log(LOG_INFO,    fmt, ## __VA_ARGS__)
#define MCP_DBG(fmt, ...)  mcp_log(LOG_DEBUG,   fmt, ## __VA_ARGS__)

#endif /* MCPD_MCP_LOG_H */
