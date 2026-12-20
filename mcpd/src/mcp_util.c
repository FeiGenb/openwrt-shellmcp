/*
 * mcp_util.c - dependency-free helpers implementation / 无依赖通用工具实现
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "mcp_util.h"

bool mcp_glob_match(const char *pattern, const char *str)
{
	const char *p = pattern;
	const char *s = str;
	const char *star = NULL;	/* 最近一次遇到的 '*' 在 pattern 中的位置 */
	const char *ss = NULL;		/* 该 '*' 当前吞到 str 的哪个位置 */

	if (!pattern || !str)
		return false;

	while (*s) {
		if (*p == '?' || *p == *s) {
			p++;
			s++;
		} else if (*p == '*') {
			/* 先假设 '*' 匹配空串,记下回退点继续前进。 */
			star = p++;
			ss = s;
		} else if (star) {
			/* 失配:让上一个 '*' 多吞一个字符再试。 */
			p = star + 1;
			s = ++ss;
		} else {
			return false;
		}
	}

	/* str 已耗尽,pattern 剩余部分必须全是 '*'。 */
	while (*p == '*')
		p++;

	return *p == '\0';
}

char *mcp_read_file(const char *path, size_t max_size, size_t *len_out)
{
	struct stat st;
	char *buf;
	size_t total = 0;
	int fd;

	if (len_out)
		*len_out = 0;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;

	if (fstat(fd, &st) < 0)
		goto err;

	if (!S_ISREG(st.st_mode)) {
		errno = EISDIR;
		goto err;
	}

	if (st.st_size > 0 && (size_t)st.st_size > max_size) {
		errno = EFBIG;
		goto err;
	}

	/* +1 为 NUL 终点。[意图] 即使调用方按二进制使用,也保证可直接当 C 字符串。 */
	buf = malloc((size_t)st.st_size + 1);
	if (!buf)
		goto err;

	/* 读满:stat 得到的 size 只是快照,文件可能在读之前被追加。 */
	while (total < (size_t)st.st_size) {
		ssize_t n = read(fd, buf + total, (size_t)st.st_size - total);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			goto err;
		}
		if (n == 0)
			break;	/* 文件被截短 */
		total += (size_t)n;
	}

	buf[total] = '\0';
	close(fd);

	if (len_out)
		*len_out = total;

	return buf;

err:
	close(fd);
	return NULL;
}

char *mcp_path_join(const char *dir, const char *name)
{
	size_t dlen, nlen;
	char *out;
	bool need_slash;

	if (!dir || !name)
		return NULL;

	dlen = strlen(dir);
	nlen = strlen(name);

	/* 允许 dir 以 '/' 结尾,避免产生 "//"。 */
	need_slash = (dlen > 0 && dir[dlen - 1] != '/');

	out = malloc(dlen + (need_slash ? 1 : 0) + nlen + 1);
	if (!out)
		return NULL;

	memcpy(out, dir, dlen);
	if (need_slash)
		out[dlen] = '/';
	memcpy(out + dlen + (need_slash ? 1 : 0), name, nlen);
	out[dlen + (need_slash ? 1 : 0) + nlen] = '\0';

	return out;
}

bool mcp_dir_exists(const char *path)
{
	struct stat st;

	if (!path || stat(path, &st) < 0)
		return false;

	return S_ISDIR(st.st_mode);
}

bool mcp_file_exists(const char *path)
{
	struct stat st;

	if (!path || stat(path, &st) < 0)
		return false;

	return S_ISREG(st.st_mode);
}

size_t mcp_strlcpy(char *dst, const char *src, size_t size)
{
	size_t src_len;

	if (!dst || !src || size == 0)
		return src ? strlen(src) : 0;

	src_len = strlen(src);
	if (src_len >= size)
		src_len = size - 1;

	memcpy(dst, src, src_len);
	dst[src_len] = '\0';

	return strlen(src);
}

char *mcp_str_rtrim(char *s)
{
	size_t len;

	if (!s)
		return NULL;

	len = strlen(s);
	while (len > 0) {
		unsigned char c = (unsigned char)s[len - 1];

		if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
			break;
		s[--len] = '\0';
	}

	return s;
}
