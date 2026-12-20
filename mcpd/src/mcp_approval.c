/*
 * mcp_approval.c - human approval queue for confirm-marked ACL rules
 * 审批队列:给 ACL 中标记为 confirm 的操作挂起一条待批记录,等人批准后再放行
 *
 * [Storage / 存储] One JSON file per request: <pending_dir>/approval-<id>.json.
 * The id is 8 hex characters from /dev/urandom (never sequential), and the
 * file is created with O_EXCL so two concurrent requests cannot collide.
 * 每个请求一个 JSON 文件:<pending_dir>/approval-<id>.json。id 是 /dev/urandom
 * 产生的 8 位十六进制(绝不递增),文件用 O_EXCL 创建,两个并发请求不会撞名。
 *
 * [Not policy / 不是策略] This directory is never loaded as ACL rules; it is
 * only a queue. mcpd's policy comes from acl/core and acl/auto alone.
 * 该目录从不作为 ACL 规则加载,它只是队列;mcpd 的策略只来自 acl/core 与 acl/auto。
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "mcp_approval.h"
#include "mcp_log.h"
#include "mcp_util.h"

#define APPROVAL_PREFIX		"approval-"
#define APPROVAL_SUFFIX		".json"
#define APPROVAL_ID_MAX		32
#define APPROVAL_PATH_MAX	1024
/* Bound the queue so a chatty client cannot fill the flash with requests that
 * a human will never read. / 给队列一个上界,免得客户端把 flash 塞满。 */
#define APPROVAL_MAX_PENDING	32
#define APPROVAL_MAX_BYTES	(64 * 1024)

/* [Intent / 意图] One concise, human-readable reason; must never be NULL when
 * we report a refusal, because the dispatcher forwards it to the client. */
static void __attribute__((format(printf, 2, 3)))
set_reason(char **reason, const char *fmt, ...)
{
	va_list ap;
	char buf[512];

	if (!reason)
		return;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	*reason = strdup(buf);
}

/* [Safety / 安全] Only [A-Za-z0-9_-] and a bounded length ever reach a path. */
static bool approval_id_valid(const char *id)
{
	size_t i;

	if (!id || !*id || strlen(id) > APPROVAL_ID_MAX)
		return false;

	for (i = 0; id[i]; i++) {
		unsigned char c = (unsigned char)id[i];

		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
		      (c >= 'A' && c <= 'Z') || c == '_' || c == '-'))
			return false;
	}

	return true;
}

static int approval_path(char *buf, size_t buflen, const char *dir,
			 const char *id)
{
	int n = snprintf(buf, buflen, "%s/" APPROVAL_PREFIX "%s" APPROVAL_SUFFIX,
			 dir, id);

	return (n > 0 && (size_t)n < buflen) ? 0 : -1;
}

static json_object *approval_load(const char *path)
{
	char *text;
	json_object *doc;

	text = mcp_read_file(path, APPROVAL_MAX_BYTES, NULL);
	if (!text)
		return NULL;

	doc = json_tokener_parse(text);
	free(text);

	if (doc && !json_object_is_type(doc, json_type_object)) {
		json_object_put(doc);
		doc = NULL;
	}

	return doc;
}

static const char *approval_str(json_object *doc, const char *key)
{
	json_object *v = NULL;

	if (!json_object_object_get_ex(doc, key, &v) || !v ||
	    !json_object_is_type(v, json_type_string))
		return NULL;

	return json_object_get_string(v);
}

static int64_t approval_int(json_object *doc, const char *key)
{
	json_object *v = NULL;

	if (!json_object_object_get_ex(doc, key, &v) || !v ||
	    !json_object_is_type(v, json_type_int))
		return 0;

	return json_object_get_int64(v);
}

/*
 * The arguments a human approved: the call's own arguments with the gate's
 * "approval" key removed. The rest of the dispatcher still sees the original
 * args object untouched.
 * 人批准的那份调用参数:去掉闸门自己的 "approval" 键;分派器看到的原 args
 * 不受影响。
 */
static json_object *approval_args_without_id(json_object *args)
{
	json_object *copy = json_object_new_object();

	if (!copy)
		return NULL;

	if (!args || !json_object_is_type(args, json_type_object))
		return copy;

	json_object_object_foreach(args, key, val) {
		if (!strcmp(key, "approval"))
			continue;
		if (val)
			json_object_object_add(copy, key, json_object_get(val));
	}

	return copy;
}

/* [Bound check / 绑定校验] tool + object + method + full argument equality. */
static bool approval_record_matches(json_object *doc, const char *tool,
				    const char *object, const char *method,
				    json_object *args_no)
{
	const char *t = approval_str(doc, "tool");
	const char *o = approval_str(doc, "object");
	const char *m = approval_str(doc, "method");
	json_object *a = NULL;

	if (!t || strcmp(t, tool) != 0)
		return false;
	if (!o || strcmp(o, object) != 0)
		return false;
	if (!m || strcmp(m, method) != 0)
		return false;
	if (!json_object_object_get_ex(doc, "arguments", &a) || !a ||
	    !json_object_is_type(a, json_type_object))
		return false;

	return json_object_equal(a, args_no) != 0;
}

static void approval_make_id(char *buf, size_t buflen)
{
	unsigned char bytes[4];
	int fd;

	fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		ssize_t n = read(fd, bytes, sizeof(bytes));

		close(fd);
		if (n == (ssize_t)sizeof(bytes)) {
			snprintf(buf, buflen, "%02x%02x%02x%02x", bytes[0],
				 bytes[1], bytes[2], bytes[3]);
			return;
		}
	}

	/* Fallback: time ^ pid is still unpredictable enough to avoid collisions
	 * on a device without /dev/urandom. / 无 /dev/urandom 时的回退。 */
	snprintf(buf, buflen, "%08x",
		 (unsigned int)(((uint64_t)time(NULL) * 2654435761u) ^
				(uint64_t)getpid()));
}

/* Consume ONE explicitly named approval request. Returns 1 allow, 0 refuse. */
static int approval_consume_named(const char *dir, const char *id,
				  const char *tool, const char *object,
				  const char *method, json_object *args_no,
				  char **reason)
{
	char path[APPROVAL_PATH_MAX];
	json_object *doc;
	const char *status, *kind;
	int64_t expires;
	int64_t now = (int64_t)time(NULL);

	if (!approval_id_valid(id)) {
		set_reason(reason, "invalid approval id '%s'", id ? id : "");
		return 0;
	}
	if (approval_path(path, sizeof(path), dir, id) < 0) {
		set_reason(reason, "approval pending directory path is too long");
		return -1;
	}

	doc = approval_load(path);
	if (!doc) {
		set_reason(reason,
			   "no approval request '%s' is available (unknown, expired or already used). "
			   "Call again without the 'approval' argument to stage a new request",
			   id);
		return 0;
	}

	kind = approval_str(doc, "kind");
	status = approval_str(doc, "status");
	expires = approval_int(doc, "expires_at");

	if (!kind || strcmp(kind, "approval") != 0) {
		json_object_put(doc);
		set_reason(reason, "approval request '%s' is malformed", id);
		return 0;
	}

	if (!status || strcmp(status, "approved") != 0) {
		json_object_put(doc);
		set_reason(reason,
			   "approval request '%s' has not been approved by a human yet; "
			   "ask a human to approve it (mcpd --approve %s) and retry",
			   id, id);
		return 0;
	}

	if (expires <= 0 || expires < now) {
		json_object_put(doc);
		(void)unlink(path);
		set_reason(reason,
			   "approval request '%s' has expired; call again without the 'approval' argument to stage a new request",
			   id);
		return 0;
	}

	if (!approval_record_matches(doc, tool, object, method, args_no)) {
		json_object_put(doc);
		set_reason(reason,
			   "approval request '%s' was granted for a different call (tool, subject or arguments differ); it was not consumed",
			   id);
		return 0;
	}

	json_object_put(doc);

	/* [One-shot / 一次性] Consume BEFORE running the operation, never after.
	 * If this unlink fails the approval would stay replayable, so refuse.
	 * 先消费再执行,绝不反过来。unlink 失败意味着批准仍可重放,因此拒绝。 */
	if (unlink(path) != 0) {
		set_reason(reason, "cannot consume approval request '%s': %s", id,
			   strerror(errno));
		return 0;
	}

	MCP_NOTE("approval %s consumed: %s %s.%s", id, tool, object, method);

	return 1;
}

struct approval_scan {
	const char *dir;
	const char *tool;
	const char *object;
	const char *method;
	json_object *args_no;
	char pending_id[APPROVAL_ID_MAX + 1];
	bool found_pending;
	unsigned int count;
};

static bool approval_name_id(const char *name, char *id, size_t idlen)
{
	size_t plen = strlen(APPROVAL_PREFIX);
	size_t slen = strlen(APPROVAL_SUFFIX);
	size_t nlen = strlen(name);
	size_t mid;

	if (nlen <= plen + slen)
		return false;
	if (strncmp(name, APPROVAL_PREFIX, plen) != 0)
		return false;
	if (strcmp(name + nlen - slen, APPROVAL_SUFFIX) != 0)
		return false;

	mid = nlen - plen - slen;
	if (mid >= idlen)
		return false;

	memcpy(id, name + plen, mid);
	id[mid] = '\0';

	return approval_id_valid(id);
}

/*
 * Scan the pending directory once. Returns 1 when an already-approved record
 * matching this exact call was found and consumed; 0 otherwise (with
 * s->found_pending / s->pending_id / s->count filled for the caller).
 * 扫一遍 pending 目录。命中"已批准且完全匹配"的记录并消费时返回 1;否则返回 0,
 * 并把"是否已有同调用的待批记录"与总数交给调用方。
 */
static int approval_scan_dir(struct approval_scan *s)
{
	DIR *d;
	struct dirent *de;
	int64_t now = (int64_t)time(NULL);

	d = opendir(s->dir);
	if (!d)
		return 0;

	while ((de = readdir(d)) != NULL) {
		char path[APPROVAL_PATH_MAX];
		char idbuf[APPROVAL_ID_MAX + 1];
		json_object *doc;
		const char *kind, *status, *rid;
		int64_t expires;
		int n;

		if (!approval_name_id(de->d_name, idbuf, sizeof(idbuf)))
			continue;

		n = snprintf(path, sizeof(path), "%s/%s", s->dir, de->d_name);
		if (n <= 0 || (size_t)n >= sizeof(path))
			continue;

		s->count++;

		doc = approval_load(path);
		if (!doc)
			continue;

		kind = approval_str(doc, "kind");
		status = approval_str(doc, "status");
		expires = approval_int(doc, "expires_at");
		rid = approval_str(doc, "id");
		if (!rid)
			rid = idbuf;

		if (!kind || strcmp(kind, "approval") != 0) {
			json_object_put(doc);
			continue;
		}

		if (status && strcmp(status, "approved") == 0) {
			if (expires > 0 && expires >= now &&
			    approval_record_matches(doc, s->tool, s->object,
						    s->method, s->args_no)) {
				json_object_put(doc);
				if (unlink(path) == 0) {
					MCP_NOTE("approval %s consumed: %s %s.%s",
						 rid, s->tool, s->object,
						 s->method);
					closedir(d);
					return 1;
				}
				continue;
			}
			if (expires > 0 && expires < now)
				(void)unlink(path);
		} else if (status && strcmp(status, "pending") == 0) {
			if (!s->found_pending &&
			    approval_record_matches(doc, s->tool, s->object,
						    s->method, s->args_no)) {
				s->found_pending = true;
				mcp_strlcpy(s->pending_id, rid,
					    sizeof(s->pending_id));
			}
		}

		json_object_put(doc);
	}

	closedir(d);

	return 0;
}

static int approval_write(int fd, const char *text, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t w = write(fd, text + off, len - off);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		off += (size_t)w;
	}

	return 0;
}

static int approval_create(const char *dir, const char *tool,
			   const char *object, const char *method,
			   json_object *args_no, const char *requester,
			   char *id_out, size_t idlen, char **reason)
{
	int attempt;

	for (attempt = 0; attempt < 8; attempt++) {
		char id[APPROVAL_ID_MAX + 1];
		char path[APPROVAL_PATH_MAX];
		char *text = NULL;
		json_object *doc;
		const char *serialized;
		size_t slen;
		int fd;

		approval_make_id(id, sizeof(id));

		if (approval_path(path, sizeof(path), dir, id) < 0) {
			set_reason(reason,
				   "approval pending directory path is too long");
			return -1;
		}

		doc = json_object_new_object();
		if (!doc) {
			set_reason(reason, "out of memory");
			return -1;
		}

		json_object_object_add(doc, "kind",
				       json_object_new_string("approval"));
		json_object_object_add(doc, "id", json_object_new_string(id));
		json_object_object_add(doc, "status",
				       json_object_new_string("pending"));
		json_object_object_add(doc, "tool",
				       json_object_new_string(tool));
		json_object_object_add(doc, "object",
				       json_object_new_string(object));
		json_object_object_add(doc, "method",
				       json_object_new_string(method));
		json_object_object_add(doc, "arguments",
				       json_object_get(args_no));
		json_object_object_add(doc, "created_at",
				       json_object_new_int64((int64_t)time(NULL)));
		/* 0 = not granted yet; approve sets it to now + ttl. */
		json_object_object_add(doc, "expires_at",
				       json_object_new_int64(0));
		if (requester && *requester)
			json_object_object_add(doc, "requester",
					       json_object_new_string(requester));
		json_object_object_add(doc, "note",
				       json_object_new_string(
					       "NOT executed. A human reads this and runs "
					       "`mcpd --approve <id>`; then retry the same "
					       "tool call with extra argument "
					       "\"approval\": \"<id>\"."));

		serialized = json_object_to_json_string_ext(
			doc, JSON_C_TO_STRING_PRETTY);
		slen = serialized ? strlen(serialized) : 0;
		if (slen > 0) {
			text = malloc(slen + 1);
			if (text) {
				memcpy(text, serialized, slen);
				text[slen] = '\n';
			}
		}
		json_object_put(doc);

		if (!text) {
			set_reason(reason, "out of memory");
			return -1;
		}

		fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
		if (fd < 0 && errno == EEXIST) {
			free(text);
			continue;
		}
		if (fd < 0) {
			int e = errno;

			free(text);
			set_reason(reason,
				   "cannot stage an approval request: %s",
				   strerror(e));
			return -1;
		}

		if (approval_write(fd, text, slen + 1) < 0) {
			int e = errno;

			close(fd);
			unlink(path);
			free(text);
			set_reason(reason,
				   "cannot write the approval request: %s",
				   strerror(e));
			return -1;
		}
		free(text);

		if (close(fd) != 0) {
			set_reason(reason, "cannot write the approval request: %s",
				   strerror(errno));
			unlink(path);
			return -1;
		}

		mcp_strlcpy(id_out, id, idlen);
		MCP_NOTE("approval request %s staged for %s %s.%s", id, tool,
			 object, method);

		return 0;
	}

	set_reason(reason, "cannot allocate a unique approval id");
	return -1;
}

int mcp_approval_gate(const char *pending_dir, const char *tool,
		      const char *object, const char *method,
		      json_object *args, const char *requester, char **reason)
{
	json_object *v = NULL, *args_no;
	const char *id = NULL;
	struct approval_scan scan;

	if (reason)
		*reason = NULL;

	if (!pending_dir || !*pending_dir || !tool || !*tool || !object ||
	    !*object || !method || !*method) {
		set_reason(reason,
			   "operation requires human approval, but the approval queue is not available");
		return 0;
	}

	args_no = approval_args_without_id(args);
	if (!args_no) {
		set_reason(reason, "out of memory");
		return -1;
	}

	if (args && json_object_object_get_ex(args, "approval", &v) && v) {
		if (!json_object_is_type(v, json_type_string)) {
			json_object_put(args_no);
			set_reason(reason,
				   "the 'approval' argument must be a string: the approval request id");
			return 0;
		}
		id = json_object_get_string(v);
	}

	if (id) {
		int rc = approval_consume_named(pending_dir, id, tool, object,
						method, args_no, reason);

		json_object_put(args_no);
		return rc;
	}

	memset(&scan, 0, sizeof(scan));
	scan.dir = pending_dir;
	scan.tool = tool;
	scan.object = object;
	scan.method = method;
	scan.args_no = args_no;

	/* No id supplied: first honour any approval that is already waiting for
	 * this exact call (a retry need not remember the id), then dedupe against
	 * a pending request for the same call.
	 * 未带 id:先兑现已批准且等待同一调用的记录(重试不必记住 id),再对同一调用
	 * 的待批记录去重。 */
	if (approval_scan_dir(&scan) == 1) {
		json_object_put(args_no);
		return 1;
	}

	if (scan.found_pending) {
		set_reason(reason,
			   "an approval request for this exact call is already pending: id '%s'. "
			   "A human must approve it (mcpd --approve %s); then retry with \"approval\": \"%s\"",
			   scan.pending_id, scan.pending_id, scan.pending_id);
		json_object_put(args_no);
		return 0;
	}

	if (scan.count >= APPROVAL_MAX_PENDING) {
		set_reason(reason,
			   "the approval queue is full (%u pending requests); a human must review it before new requests can be staged",
			   scan.count);
		json_object_put(args_no);
		return 0;
	}

	if (!mcp_dir_exists(pending_dir)) {
		if (mkdir(pending_dir, 0700) != 0 &&
		    !mcp_dir_exists(pending_dir)) {
			set_reason(reason,
				   "cannot create the approval queue directory %s: %s",
				   pending_dir, strerror(errno));
			json_object_put(args_no);
			return -1;
		}
	}

	{
		char id_out[APPROVAL_ID_MAX + 1];
		int rc = approval_create(pending_dir, tool, object, method,
					 args_no, requester, id_out,
					 sizeof(id_out), reason);

		json_object_put(args_no);

		if (rc < 0)
			return -1;

		set_reason(reason,
			   "operation requires human approval. Approval request '%s' is staged (%s.%s via %s). "
			   "A human must approve it with `mcpd --approve %s` (or via LuCI), then retry this same call "
			   "with the extra argument \"approval\": \"%s\". The operation has NOT been executed",
			   id_out, object, method, tool, id_out, id_out);

		return 0;
	}
}

/*
 * [Manual approval has the highest priority / 人工批准优先级最高] This runs
 * BEFORE the ACL table is consulted, so a request a human approved in the LuCI
 * approvals page cannot be blocked by library order or a deny rule.
 * 本函数在查询 ACL 表**之前**运行,因此在 LuCI 审批页被人工批准的请求不会被
 * 规则库顺序或 deny 规则挡住。
 */
int mcp_approval_precheck(const char *pending_dir, const char *tool,
			  const char *object, const char *method,
			  json_object *args)
{
	struct approval_scan scan;
	json_object *args_no;
	int rc;

	if (!pending_dir || !*pending_dir || !tool || !*tool || !object ||
	    !*object || !method || !*method)
		return 0;

	args_no = approval_args_without_id(args);
	if (!args_no)
		return 0;

	memset(&scan, 0, sizeof(scan));
	scan.dir = pending_dir;
	scan.tool = tool;
	scan.object = object;
	scan.method = method;
	scan.args_no = args_no;

	rc = approval_scan_dir(&scan);

	json_object_put(args_no);
	return rc == 1 ? 1 : 0;
}

static const char *approval_fmt_time(int64_t t)
{
	static char buf[32];
	time_t tt = (time_t)t;
	struct tm tm;

	if (t <= 0)
		return "-";
	if (!localtime_r(&tt, &tm))
		return "-";

	strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
	return buf;
}

static void approval_print_record(FILE *out, const char *fallback_id,
				  json_object *doc)
{
	const char *id = approval_str(doc, "id");
	const char *status = approval_str(doc, "status");
	const char *tool = approval_str(doc, "tool");
	const char *object = approval_str(doc, "object");
	const char *method = approval_str(doc, "method");
	json_object *args = NULL;
	int64_t created = approval_int(doc, "created_at");
	int64_t expires = approval_int(doc, "expires_at");
	const char *rid = id ? id : fallback_id;

	fprintf(out, "%s  [%s]  %s  %s.%s\n", rid, status ? status : "?",
		tool ? tool : "?", object ? object : "?",
		method ? method : "?");
	fprintf(out, "  created: %s", approval_fmt_time(created));
	if (expires > 0)
		fprintf(out, "  expires: %s%s", approval_fmt_time(expires),
			time(NULL) > (time_t)expires ? " (EXPIRED)" : "");
	fputc('\n', out);
	if (json_object_object_get_ex(doc, "arguments", &args) && args)
		fprintf(out, "  arguments: %s\n",
			json_object_to_json_string_ext(args,
						       JSON_C_TO_STRING_PLAIN));
	if (status && strcmp(status, "pending") == 0)
		fprintf(out, "  approve: mcpd --approve %s   deny: mcpd --deny %s\n",
			rid, rid);
}

int mcp_approval_list(const char *pending_dir, FILE *out)
{
	DIR *d;
	struct dirent *de;
	unsigned int shown = 0;

	if (!pending_dir || !*pending_dir || !out)
		return -1;

	d = opendir(pending_dir);
	if (!d) {
		fprintf(out, "no approval queue at %s (%s)\n", pending_dir,
			strerror(errno));
		return 0;
	}

	while ((de = readdir(d)) != NULL) {
		char path[APPROVAL_PATH_MAX];
		char idbuf[APPROVAL_ID_MAX + 1];
		json_object *doc;
		int n;

		if (!approval_name_id(de->d_name, idbuf, sizeof(idbuf)))
			continue;

		n = snprintf(path, sizeof(path), "%s/%s", pending_dir,
			     de->d_name);
		if (n <= 0 || (size_t)n >= sizeof(path))
			continue;

		doc = approval_load(path);
		if (!doc) {
			fprintf(out, "%s  [unreadable]\n", idbuf);
			continue;
		}

		approval_print_record(out, idbuf, doc);
		json_object_put(doc);
		shown++;
	}

	closedir(d);

	if (shown == 0)
		fprintf(out, "no approval requests\n");

	return 0;
}

/* Atomic rewrite: temp file + rename, so a reader never sees half a record.
 * 原子重写:临时文件 + rename,读者不会看到写了一半的记录。 */
static int approval_rewrite(const char *path, json_object *doc)
{
	char tmp[APPROVAL_PATH_MAX];
	const char *text;
	FILE *f;
	int n;

	n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
	if (n <= 0 || (size_t)n >= sizeof(tmp))
		return -1;

	text = json_object_to_json_string_ext(doc, JSON_C_TO_STRING_PRETTY);
	if (!text)
		return -1;

	f = fopen(tmp, "w");
	if (!f)
		return -1;

	if (fputs(text, f) < 0 || fputc('\n', f) < 0) {
		fclose(f);
		unlink(tmp);
		return -1;
	}
	if (fclose(f) != 0) {
		unlink(tmp);
		return -1;
	}
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}

	return 0;
}

int mcp_approval_approve(const char *pending_dir, const char *id, int ttl_sec,
			 FILE *out)
{
	char path[APPROVAL_PATH_MAX];
	json_object *doc;

	if (!out)
		return -1;
	if (!approval_id_valid(id)) {
		fprintf(out, "mcpd: invalid approval id '%s'\n",
			id ? id : "");
		return -1;
	}
	if (!pending_dir || !*pending_dir ||
	    approval_path(path, sizeof(path), pending_dir, id) < 0)
		return -1;

	doc = approval_load(path);
	if (!doc) {
		fprintf(out, "no approval request '%s'\n", id);
		return -1;
	}

	if (ttl_sec <= 0)
		ttl_sec = MCP_APPROVAL_TTL_DEFAULT;
	if (ttl_sec > MCP_APPROVAL_TTL_MAX)
		ttl_sec = MCP_APPROVAL_TTL_MAX;

	json_object_object_add(doc, "status",
			       json_object_new_string("approved"));
	json_object_object_add(doc, "approved_at",
			       json_object_new_int64((int64_t)time(NULL)));
	json_object_object_add(doc, "expires_at",
			       json_object_new_int64((int64_t)time(NULL) + ttl_sec));

	if (approval_rewrite(path, doc) != 0) {
		fprintf(out, "mcpd: cannot update approval request '%s'\n", id);
		json_object_put(doc);
		return -1;
	}
	json_object_put(doc);

	fprintf(out,
		"approval request '%s' approved; valid for %d s. Retry the same tool call with "
		"\"approval\": \"%s\"\n",
		id, ttl_sec, id);
	return 0;
}

int mcp_approval_deny(const char *pending_dir, const char *id, FILE *out)
{
	char path[APPROVAL_PATH_MAX];

	if (!out)
		return -1;
	if (!approval_id_valid(id)) {
		fprintf(out, "mcpd: invalid approval id '%s'\n",
			id ? id : "");
		return -1;
	}
	if (!pending_dir || !*pending_dir ||
	    approval_path(path, sizeof(path), pending_dir, id) < 0)
		return -1;

	if (unlink(path) != 0) {
		fprintf(out, "mcpd: cannot discard approval request '%s': %s\n",
			id, strerror(errno));
		return -1;
	}

	fprintf(out, "approval request '%s' discarded\n", id);
	return 0;
}
