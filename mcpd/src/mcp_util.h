/*
 * mcp_util.h - dependency-free helpers / 无依赖的通用工具
 *
 * [Design / 设计] libc only -- no libubox, no json-c -- so every function here
 * is directly unit-testable on the development machine.
 * 全部基于 libc,不依赖 libubox/json-c,以便在开发机上直接单元测试。
 */
#ifndef MCPD_MCP_UTIL_H
#define MCPD_MCP_UTIL_H

#include <stdbool.h>
#include <stddef.h>

/* 配置文件尺寸上限。超过即视为异常/恶意输入。
 * [意图] 嵌入式设备内存敏感,不能让一个畸形的大文件把进程打爆。 */
#define MCP_MAX_CONFIG_FILE	(256 * 1024)

/* 单行 JSON-RPC 消息上限。MCP 的批量结果可能较大,给到 1 MiB。
 * [意图] 给行缓冲一个确定上界,防止对端只发换行不发内容时无限增长。 */
#define MCP_MAX_LINE		(1024 * 1024)

/*
 * glob 匹配:支持 '*' (匹配任意序列,可为空) 与 '?' (匹配任意单个字符)。
 *
 * [意图] ACL 的 object/method 需要通配,例如 "network.interface.*"。
 * [实现] 经典两指针回退算法:无递归、最坏 O(n*m)、不会爆栈,
 *        适合在栈很紧张的嵌入式环境里跑不可信输入。
 */
bool mcp_glob_match(const char *pattern, const char *str);

/*
 * 一次性读入整个文件。
 * 成功返回 malloc 的 NUL 结尾缓冲区,并通过 len_out(可传 NULL)返回字节数;
 * 失败返回 NULL(errno 有意义)。
 * [约束] 大于 max_size 的文件直接判失败,不做截断 —— 截断的 JSON 必然是坏数据。
 */
char *mcp_read_file(const char *path, size_t max_size, size_t *len_out);

/* 拼接目录与文件名,返回 malloc 结果;失败返回 NULL。 */
char *mcp_path_join(const char *dir, const char *name);

/* 判断路径是否为已存在的目录。 */
bool mcp_dir_exists(const char *path);

/* 判断路径是否为已存在的普通文件。 */
bool mcp_file_exists(const char *path);

/* [不变量] 结果一定 NUL 结尾;返回 src 的长度(不含 NUL),
 * 因此返回值 >= size 表示发生了截断。 */
size_t mcp_strlcpy(char *dst, const char *src, size_t size);

/* 去掉尾部空白(原地)。返回 dst。 */
char *mcp_str_rtrim(char *s);

#endif /* MCPD_MCP_UTIL_H */
