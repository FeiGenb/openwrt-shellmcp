/*
 * test_common.h - minimal assertion helpers / 极简断言助手
 *
 * [Intent / 意图] No external test framework. OpenWrt-scale code does not need
 * one, and keeping the dependency list empty means the tests run anywhere gcc
 * and json-c exist.
 * 不引入任何外部测试框架。这个规模的项目不需要,且零依赖意味着只要有 gcc 与
 * json-c 就能跑测试。
 */
#ifndef MCPD_TEST_COMMON_H
#define MCPD_TEST_COMMON_H

#include <stdio.h>
#include <string.h>

static int t_checks;
static int t_failures;

#define TEST_CHECK(cond)						\
	do {								\
		t_checks++;						\
		if (!(cond)) {						\
			t_failures++;					\
			fprintf(stderr, "  FAIL %s:%d: %s\n",		\
				__FILE__, __LINE__, #cond);		\
		}							\
	} while (0)

#define TEST_CHECK_STR_EQ(actual, expected)				\
	do {								\
		const char *_a = (actual);				\
		const char *_e = (expected);				\
		t_checks++;						\
		if (!_a || !_e || strcmp(_a, _e) != 0) {		\
			t_failures++;					\
			fprintf(stderr,					\
				"  FAIL %s:%d: got \"%s\", want \"%s\"\n", \
				__FILE__, __LINE__,			\
				_a ? _a : "(null)", _e ? _e : "(null)"); \
		}							\
	} while (0)

#define TEST_CHECK_INT_EQ(actual, expected)				\
	do {								\
		long long _a = (long long)(actual);			\
		long long _e = (long long)(expected);			\
		t_checks++;						\
		if (_a != _e) {						\
			t_failures++;					\
			fprintf(stderr,					\
				"  FAIL %s:%d: got %lld, want %lld\n",	\
				__FILE__, __LINE__, _a, _e);		\
		}							\
	} while (0)

/* 返回进程退出码:0 = 全通过 */
static inline int test_summary(const char *name)
{
	if (t_failures) {
		fprintf(stderr, "%s: %d/%d checks FAILED\n",
			name, t_failures, t_checks);
		return 1;
	}

	fprintf(stderr, "%s: %d checks passed\n", name, t_checks);
	return 0;
}

#endif /* MCPD_TEST_COMMON_H */
