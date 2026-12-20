/*
 * mcp_log.c - mcpd logging outlet implementation / mcpd 统一日志出口实现
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "mcp_log.h"

static int log_level = LOG_INFO;
static bool log_to_stderr = true;
static bool log_to_syslog = true;
static const char *log_ident = "mcpd";

void mcp_log_open(const char *ident, bool use_stderr)
{
	if (ident)
		log_ident = ident;

	log_to_stderr = use_stderr;
	log_to_syslog = true;

	/* LOG_PID:便于同一个 mcpd 多次重启后在日志里区分实例。
	 * LOG_NDELAY:立即建立连接,避免第一条日志丢失(启动期日志最关键)。 */
	openlog(log_ident, LOG_PID | LOG_NDELAY, LOG_DAEMON);
}

void mcp_log_close(void)
{
	closelog();
}

void mcp_log_set_level(int level)
{
	log_level = level;
}

int mcp_log_level(void)
{
	return log_level;
}

const char *mcp_log_ident(void)
{
	return log_ident;
}

void mcp_log(int priority, const char *fmt, ...)
{
	va_list ap;

	/* syslog 优先级数值越小越严重,故大于阈值即为"更啰嗦",需要丢弃。 */
	if (priority > log_level)
		return;

	va_start(ap, fmt);

	if (log_to_stderr) {
		va_list ap_stderr;

		va_copy(ap_stderr, ap);
		fprintf(stderr, "%s: ", log_ident);
		vfprintf(stderr, fmt, ap_stderr);
		fputc('\n', stderr);
		fflush(stderr);	/* 守护态下崩溃前也要保证日志已经落地 */
		va_end(ap_stderr);
	}

	if (log_to_syslog)
		vsyslog(priority, fmt, ap);

	va_end(ap);
}
