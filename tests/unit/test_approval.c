/*
 * test_approval.c - approval queue tests / 审批队列测试
 *
 * [Intent / 意图] These tests guard the security contract of the confirm gate:
 * a confirm-marked call never runs unless a human approved THAT exact call,
 * and a granted approval is consumed exactly once.
 * 这些测试守护 confirm 闸门的安全约定:没有人工批准"那一次具体调用",操作绝不
 * 执行;而批准一旦放行就被恰好消费一次。
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mcp_approval.h"
#include "mcp_util.h"
#include "test_common.h"

#define TEST_DIR "build/approval-test-tmp"

static void clean_dir(void)
{
	DIR *d = opendir(TEST_DIR);
	struct dirent *de;

	if (!d)
		return;

	while ((de = readdir(d)) != NULL) {
		char p[512];

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		snprintf(p, sizeof(p), "%s/%s", TEST_DIR, de->d_name);
		unlink(p);
	}
	closedir(d);
	rmdir(TEST_DIR);
}

static void ensure_dir(void)
{
	mkdir(TEST_DIR, 0700);
}

/* Return the id of the only approval-*.json file currently in TEST_DIR. */
static bool find_one_id(char *id, size_t idlen)
{
	DIR *d = opendir(TEST_DIR);
	struct dirent *de;
	bool found = false;
	size_t plen = strlen("approval-");
	size_t slen = strlen(".json");

	if (!d)
		return false;

	while ((de = readdir(d)) != NULL) {
		size_t n = strlen(de->d_name);

		if (n <= plen + slen || strncmp(de->d_name, "approval-", plen) ||
		    strcmp(de->d_name + n - slen, ".json"))
			continue;

		if (n - plen - slen < idlen) {
			memcpy(id, de->d_name + plen, n - plen - slen);
			id[n - plen - slen] = '\0';
			found = true;
		}
	}
	closedir(d);

	return found;
}

static json_object *make_args(const char *object, const char *method)
{
	json_object *a = json_object_new_object();

	json_object_object_add(a, "object", json_object_new_string(object));
	json_object_object_add(a, "method", json_object_new_string(method));
	json_object_object_add(a, "params", json_object_new_object());

	return a;
}

static json_object *args_with_approval(json_object *base, const char *id)
{
	json_object *a = json_object_new_object();
	json_object_object_foreach(base, k, v) {
		if (v)
			json_object_object_add(a, k, json_object_get(v));
	}
	json_object_object_add(a, "approval", json_object_new_string(id));

	return a;
}

static void rewrite_expiry(const char *id, int64_t when)
{
	char path[256];
	char *text;
	json_object *doc;
	FILE *f;

	snprintf(path, sizeof(path), TEST_DIR "/approval-%s.json", id);
	text = mcp_read_file(path, 64 * 1024, NULL);
	if (!text)
		return;
	doc = json_tokener_parse(text);
	free(text);
	if (!doc)
		return;

	json_object_object_add(doc, "expires_at",
			       json_object_new_int64(when));
	f = fopen(path, "w");
	if (f) {
		fputs(json_object_to_json_string_ext(
			      doc, JSON_C_TO_STRING_PRETTY),
		      f);
		fputc('\n', f);
		fclose(f);
	}
	json_object_put(doc);
}

int main(void)
{
	json_object *args = make_args("network.interface.wan", "renew");
	char *reason = NULL;
	char id[64], id2[64];
	int rc;

	clean_dir();
	ensure_dir();

	/* 1. First attempt without an approval: staged, NOT executed. */
	rc = mcp_approval_gate(TEST_DIR, "ubus_call", "network.interface",
			       "renew", args, "tester", &reason);
	TEST_CHECK_INT_EQ(rc, 0);
	TEST_CHECK(reason != NULL && strstr(reason, "staged") != NULL);
	TEST_CHECK(find_one_id(id, sizeof(id)));
	free(reason);
	reason = NULL;

	/* 2. A second attempt for the same call is refused as already pending. */
	rc = mcp_approval_gate(TEST_DIR, "ubus_call", "network.interface",
			       "renew", args, "tester", &reason);
	TEST_CHECK_INT_EQ(rc, 0);
	TEST_CHECK(reason != NULL && strstr(reason, "already pending") != NULL);
	TEST_CHECK(reason != NULL && strstr(reason, id) != NULL);
	free(reason);
	reason = NULL;

	/* 3. Retrying with the id before a human approves is still refused. */
	{
		json_object *with_id = args_with_approval(args, id);

		rc = mcp_approval_gate(TEST_DIR, "ubus_call",
				       "network.interface", "renew", with_id,
				       "tester", &reason);
		TEST_CHECK_INT_EQ(rc, 0);
		TEST_CHECK(reason != NULL &&
			   strstr(reason, "not been approved") != NULL);
		free(reason);
		reason = NULL;
		json_object_put(with_id);
	}

	/* 4. A human approves; the exact call now runs, once. */
	TEST_CHECK_INT_EQ(mcp_approval_approve(TEST_DIR, id, 0, stdout), 0);
	{
		json_object *with_id = args_with_approval(args, id);

		rc = mcp_approval_gate(TEST_DIR, "ubus_call",
				       "network.interface", "renew", with_id,
				       "tester", &reason);
		TEST_CHECK_INT_EQ(rc, 1);
		TEST_CHECK(reason == NULL);
		free(reason);
		reason = NULL;

		/* 5. Replay is refused: the approval was consumed. */
		rc = mcp_approval_gate(TEST_DIR, "ubus_call",
				       "network.interface", "renew", with_id,
				       "tester", &reason);
		TEST_CHECK_INT_EQ(rc, 0);
		free(reason);
		reason = NULL;
		TEST_CHECK(!find_one_id(id2, sizeof(id2)));
		json_object_put(with_id);
	}

	/* 6. An approval granted for one call cannot run a different call. */
	rc = mcp_approval_gate(TEST_DIR, "ubus_call", "network.interface",
			       "renew", args, "tester", &reason);
	TEST_CHECK_INT_EQ(rc, 0);
	TEST_CHECK(find_one_id(id2, sizeof(id2)));
	free(reason);
	reason = NULL;
	TEST_CHECK_INT_EQ(mcp_approval_approve(TEST_DIR, id2, 0, stdout), 0);
	{
		json_object *other = make_args("network.interface.lan", "renew");
		json_object *with_id = args_with_approval(other, id2);

		rc = mcp_approval_gate(TEST_DIR, "ubus_call",
				       "network.interface", "renew", with_id,
				       "tester", &reason);
		TEST_CHECK_INT_EQ(rc, 0);
		TEST_CHECK(reason != NULL &&
			   strstr(reason, "different call") != NULL);
		free(reason);
		reason = NULL;
		json_object_put(with_id);
		json_object_put(other);
	}
	/* The unconsumed approval still works for the call it was granted for. */
	{
		json_object *with_id = args_with_approval(args, id2);

		rc = mcp_approval_gate(TEST_DIR, "ubus_call",
				       "network.interface", "renew", with_id,
				       "tester", &reason);
		TEST_CHECK_INT_EQ(rc, 1);
		free(reason);
		reason = NULL;
		json_object_put(with_id);
	}

	/* 7. An expired approval is refused. */
	rc = mcp_approval_gate(TEST_DIR, "ubus_call", "network.interface",
			       "renew", args, "tester", &reason);
	TEST_CHECK_INT_EQ(rc, 0);
	TEST_CHECK(find_one_id(id2, sizeof(id2)));
	free(reason);
	reason = NULL;
	TEST_CHECK_INT_EQ(mcp_approval_approve(TEST_DIR, id2, 0, stdout), 0);
	rewrite_expiry(id2, 1);
	{
		json_object *with_id = args_with_approval(args, id2);

		rc = mcp_approval_gate(TEST_DIR, "ubus_call",
				       "network.interface", "renew", with_id,
				       "tester", &reason);
		TEST_CHECK_INT_EQ(rc, 0);
		TEST_CHECK(reason != NULL &&
			   strstr(reason, "expired") != NULL);
		free(reason);
		reason = NULL;
		json_object_put(with_id);
	}

	/* 8. An already-approved matching call is honoured without the id. */
	rc = mcp_approval_gate(TEST_DIR, "ubus_call", "network.interface",
			       "renew", args, "tester", &reason);
	TEST_CHECK_INT_EQ(rc, 0);
	TEST_CHECK(find_one_id(id2, sizeof(id2)));
	free(reason);
	reason = NULL;
	TEST_CHECK_INT_EQ(mcp_approval_approve(TEST_DIR, id2, 0, stdout), 0);
	rc = mcp_approval_gate(TEST_DIR, "ubus_call", "network.interface",
			       "renew", args, "tester", &reason);
	TEST_CHECK_INT_EQ(rc, 1);
	free(reason);
	reason = NULL;

	/* 9. deny discards the request. */
	rc = mcp_approval_gate(TEST_DIR, "ubus_call", "network.interface",
			       "renew", args, "tester", &reason);
	TEST_CHECK_INT_EQ(rc, 0);
	TEST_CHECK(find_one_id(id2, sizeof(id2)));
	free(reason);
	reason = NULL;
	TEST_CHECK_INT_EQ(mcp_approval_deny(TEST_DIR, id2, stdout), 0);
	TEST_CHECK(!find_one_id(id2, sizeof(id2)));

	/* 10. Invalid ids and a missing queue fail closed. */
	{
		json_object *bad = args_with_approval(args, "../etc/passwd");

		rc = mcp_approval_gate(TEST_DIR, "ubus_call",
				       "network.interface", "renew", bad,
				       "tester", &reason);
		TEST_CHECK_INT_EQ(rc, 0);
		free(reason);
		reason = NULL;
		json_object_put(bad);
	}
	rc = mcp_approval_gate(NULL, "ubus_call", "network.interface", "renew",
			       args, "tester", &reason);
	TEST_CHECK_INT_EQ(rc, 0);
	TEST_CHECK(reason != NULL &&
		   strstr(reason, "not available") != NULL);
	free(reason);
	reason = NULL;

	/* 11. list prints a pending request (fmemopen is GNU). */
	{
		char buf[2048];
		FILE *mem;

		rc = mcp_approval_gate(TEST_DIR, "ubus_call",
				       "network.interface", "renew", args,
				       "tester", &reason);
		TEST_CHECK_INT_EQ(rc, 0);
		free(reason);
		reason = NULL;
		TEST_CHECK(find_one_id(id, sizeof(id)));
		buf[0] = '\0';
		mem = fmemopen(buf, sizeof(buf), "w");
		TEST_CHECK(mem != NULL);
		TEST_CHECK_INT_EQ(mcp_approval_list(TEST_DIR, mem), 0);
		fclose(mem);
		TEST_CHECK(strstr(buf, id) != NULL);
		TEST_CHECK(strstr(buf, "pending") != NULL);
	}

	json_object_put(args);
	clean_dir();

	return test_summary("test_approval");
}
