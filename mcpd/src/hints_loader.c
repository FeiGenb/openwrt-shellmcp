/*
 * hints_loader.c - semantic overlay loading / 语义叠加层加载
 *
 * libc + json-c only, so the whole overlay is testable off-device.
 * 只依赖 libc + json-c,因此整层可在设备外测试。
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "hints_loader.h"
#include "mcp_log.h"
#include "mcp_util.h"

/* Hint libraries live one or two directories below hints/auto (auto/<lib>/).
 * The cap stops a symlink loop from turning a load into an endless walk.
 * Hint 规则库位于 hints/auto 下的一到两层子目录。上限防止符号链接成环时把一次
 * 加载变成无限遍历。 */
#define HINTS_DIR_MAX_DEPTH 2

/* ---------------------------------------------------------------- */
/* Lookup / 查找                                                      */
/* ---------------------------------------------------------------- */

const struct mcp_hint_object *mcp_hints_find_object(const struct mcp_hint_table *t,
						    const char *object)
{
	const struct mcp_hint_object *o, *pattern_hit = NULL;

	if (!t || !object)
		return NULL;

	/*
	 * Exact name first, then a glob pattern.
	 *
	 * [Why globs / 为什么要通配] Many ubus object names are instance-specific:
	 * hostapd registers "hostapd.<ifname>", so a hint pinned to
	 * "hostapd.wlan0" would silently stop applying the moment the interface
	 * is renamed. A pattern such as "hostapd.*" survives that.
	 * [Precedence / 优先级] An exact hint always outranks a pattern, so a
	 * device-specific refinement can be layered on top of a general rule.
	 * 先精确名,再通配模式。很多 ubus 对象名带实例名:hostapd 注册的是
	 * "hostapd.<ifname>",写死 "hostapd.wlan0" 的 hint 在接口改名那一刻就悄悄
	 * 失效了,而 "hostapd.*" 不会。精确 hint 永远优先于模式,因此可以在通用规则
	 * 之上再叠一层设备专属的细化。
	 */
	for (o = t->head; o; o = o->next) {
		if (strcmp(o->object, object) == 0)
			return o;

		if (!pattern_hit && strpbrk(o->object, "*?") &&
		    mcp_glob_match(o->object, object))
			pattern_hit = o;
	}

	return pattern_hit;
}

const struct mcp_hint_method *mcp_hints_find_method(const struct mcp_hint_object *o,
						    const char *method)
{
	const struct mcp_hint_method *m;

	if (!o || !method)
		return NULL;

	for (m = o->methods; m; m = m->next) {
		if (strcmp(m->name, method) == 0)
			return m;
	}

	return NULL;
}

/* ---------------------------------------------------------------- */
/* Free / 释放                                                        */
/* ---------------------------------------------------------------- */

static void method_free(struct mcp_hint_method *m)
{
	free(m->name);
	free(m->summary);
	free(m);
}

void mcp_hints_free(struct mcp_hint_table *t)
{
	struct mcp_hint_object *o;

	if (!t)
		return;

	o = t->head;
	while (o) {
		struct mcp_hint_object *onext = o->next;
		struct mcp_hint_method *m = o->methods;

		while (m) {
			struct mcp_hint_method *mnext = m->next;

			method_free(m);
			m = mnext;
		}

		free(o->object);
		free(o->summary);
		free(o->src_path);
		free(o);
		o = onext;
	}

	free(t);
}

/* ---------------------------------------------------------------- */
/* Loading / 加载                                                     */
/* ---------------------------------------------------------------- */

static void replace_str(char **dst, const char *src)
{
	free(*dst);
	*dst = src ? strdup(src) : NULL;
}

/*
 * Find or create the object entry, honouring auto-over-core precedence.
 * 查找或创建对象条目,遵循 auto 覆盖 core 的优先级。
 */
static struct mcp_hint_object *object_get_or_add(struct mcp_hint_table *t,
						 const char *name,
						 enum mcp_source source,
						 const char *path)
{
	struct mcp_hint_object *o;

	for (o = t->head; o; o = o->next) {
		if (strcmp(o->object, name) == 0) {
			/* An auto file may upgrade a core entry in place; a core
			 * file must never clobber an already-loaded auto entry.
			 * auto 可以就地把 core 条目升级;core 绝不能覆盖已加载的
			 * auto 条目。 */
			if (source == MCP_SOURCE_AUTO) {
				o->source = MCP_SOURCE_AUTO;
				replace_str(&o->src_path, path);
			}
			return o;
		}
	}

	o = calloc(1, sizeof(*o));
	if (!o)
		return NULL;

	o->object = strdup(name);
	o->source = source;
	o->src_path = strdup(path);
	if (!o->object) {
		free(o);
		return NULL;
	}

	o->next = t->head;
	t->head = o;
	t->objects++;

	return o;
}

static void annotations_read(struct mcp_annotations *ann, json_object *o)
{
	json_object *v = NULL;

	memset(ann, 0, sizeof(*ann));

	if (!o || !json_object_is_type(o, json_type_object))
		return;

	ann->valid = true;

	if (json_object_object_get_ex(o, "readOnlyHint", &v) && v)
		ann->read_only_hint = json_object_get_boolean(v) != 0;
	if (json_object_object_get_ex(o, "destructiveHint", &v) && v)
		ann->destructive_hint = json_object_get_boolean(v) != 0;
	if (json_object_object_get_ex(o, "idempotentHint", &v) && v)
		ann->idempotent_hint = json_object_get_boolean(v) != 0;
	if (json_object_object_get_ex(o, "openWorldHint", &v) && v)
		ann->open_world_hint = json_object_get_boolean(v) != 0;
}

/* Mutable lookup used while merging files; the public API exposes const
 * pointers only, so the cast would otherwise be needed (and -Wcast-qual flags
 * it). 内部可变查找:公开 API 只暴露 const 指针,否则就得强转(会被
 * -Wcast-qual 抓到)。 */
static struct mcp_hint_method *method_find_mut(struct mcp_hint_object *o,
					      const char *name)
{
	struct mcp_hint_method *m;

	for (m = o->methods; m; m = m->next) {
		if (strcmp(m->name, name) == 0)
			return m;
	}

	return NULL;
}

static void methods_load(struct mcp_hint_table *t, struct mcp_hint_object *obj,
			 json_object *methods)
{
	json_object_iter it;

	if (!methods || !json_object_is_type(methods, json_type_object))
		return;

	json_object_object_foreachC(methods, it) {
		json_object *m = it.val, *v = NULL;
		struct mcp_hint_method *hm;

		if (!m || !json_object_is_type(m, json_type_object))
			continue;

		/* Merge by name so an auto file can refine one method without
		 * restating the whole object.
		 * 按名字合并,让 auto 文件能只细化一个方法而不必重述整个对象。 */
		hm = method_find_mut(obj, it.key);
		if (!hm) {
			hm = calloc(1, sizeof(*hm));
			if (!hm)
				continue;
			hm->name = strdup(it.key);
			if (!hm->name) {
				free(hm);
				continue;
			}
			hm->next = obj->methods;
			obj->methods = hm;
			t->methods++;
		}

		if (json_object_object_get_ex(m, "summary", &v) && v &&
		    json_object_is_type(v, json_type_string))
			replace_str(&hm->summary, json_object_get_string(v));

		if (json_object_object_get_ex(m, "readonly", &v) && v) {
			hm->has_readonly = true;
			hm->readonly = json_object_get_boolean(v) != 0;
		}

		if (json_object_object_get_ex(m, "annotations", &v) && v)
			annotations_read(&hm->ann, v);
	}
}

static void load_file(struct mcp_hint_table *t, const char *path,
		      enum mcp_source source, char *errbuf, size_t errlen)
{
	char *text;
	json_object *root = NULL, *name_obj = NULL, *summary = NULL, *methods = NULL;
	struct mcp_hint_object *obj;
	const char *name;

	text = mcp_read_file(path, MCP_MAX_CONFIG_FILE, NULL);
	if (!text) {
		MCP_WARN("cannot read hint file %s: %s", path, strerror(errno));
		t->parse_errors++;
		if (errbuf && errlen)
			snprintf(errbuf, errlen, "cannot read %s", path);
		return;
	}

	root = json_tokener_parse(text);
	free(text);

	if (!root || !json_object_is_type(root, json_type_object)) {
		MCP_WARN("hint file %s is not a JSON object, skipped", path);
		t->parse_errors++;
		if (errbuf && errlen)
			snprintf(errbuf, errlen, "%s is not a JSON object", path);
		if (root)
			json_object_put(root);
		return;
	}

	if (!json_object_object_get_ex(root, "ubus_object", &name_obj) ||
	    !name_obj || !json_object_is_type(name_obj, json_type_string)) {
		MCP_WARN("hint file %s has no \"ubus_object\" string, skipped", path);
		t->parse_errors++;
		if (errbuf && errlen)
			snprintf(errbuf, errlen, "%s has no ubus_object", path);
		json_object_put(root);
		return;
	}

	name = json_object_get_string(name_obj);

	obj = object_get_or_add(t, name, source, path);
	if (!obj) {
		json_object_put(root);
		return;
	}

	if (json_object_object_get_ex(root, "summary", &summary) && summary &&
	    json_object_is_type(summary, json_type_string))
		replace_str(&obj->summary, json_object_get_string(summary));

	if (json_object_object_get_ex(root, "methods", &methods) && methods)
		methods_load(t, obj, methods);

	json_object_put(root);
}

static bool name_is_json(const char *name)
{
	size_t n = strlen(name);

	return n > 5 && strcmp(name + n - 5, ".json") == 0;
}

static int hint_name_cmp(const void *a, const void *b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void load_dir(struct mcp_hint_table *t, const char *dir,
		     enum mcp_source source, int depth, char *errbuf, size_t errlen)
{
	struct dirent *de;
	DIR *d = opendir(dir);
	char **names = NULL;
	size_t n = 0, cap = 0, i;

	if (!d) {
		if (errno != ENOENT)
			MCP_WARN("cannot open hints directory %s: %s", dir,
				 strerror(errno));
		return;
	}

	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		if (n == cap) {
			size_t ncap = cap ? cap * 2 : 16;
			char **tmp = realloc(names, ncap * sizeof(*names));

			if (!tmp)
				break;
			names = tmp;
			cap = ncap;
		}
		names[n] = strdup(de->d_name);
		if (names[n])
			n++;
	}
	closedir(d);

	/* Sorted order keeps hint merging deterministic across filesystems. */
	if (n > 0)
		qsort(names, n, sizeof(*names), hint_name_cmp);

	for (i = 0; i < n; i++) {
		char *path = mcp_path_join(dir, names[i]);

		if (path) {
			struct stat st;

			if (name_is_json(names[i]))
				load_file(t, path, source, errbuf, errlen);
			else if (depth < HINTS_DIR_MAX_DEPTH &&
				 stat(path, &st) == 0 && S_ISDIR(st.st_mode))
				/* hints/auto/<library> holds nested hint json files */
				load_dir(t, path, source, depth + 1, errbuf,
					 errlen);
			free(path);
		}
		free(names[i]);
	}
	free(names);
}

struct mcp_hint_table *mcp_hints_load(const char *core_dir, const char *auto_dir,
				      char *errbuf, size_t errlen)
{
	static unsigned int generation_seq;
	struct mcp_hint_table *t;

	if (errbuf && errlen)
		errbuf[0] = '\0';

	t = calloc(1, sizeof(*t));
	if (!t)
		return NULL;

	/* core first, then auto, so auto's refinements win by being applied last.
	 * 先 core 后 auto,让 auto 的细化因"最后应用"而胜出。 */
	if (core_dir)
		load_dir(t, core_dir, MCP_SOURCE_CORE, 0, errbuf, errlen);
	if (auto_dir)
		load_dir(t, auto_dir, MCP_SOURCE_AUTO, 0, errbuf, errlen);

	t->generation = ++generation_seq;

	MCP_DBG("hints generation %u: %u object(s), %u method(s)", t->generation,
		t->objects, t->methods);

	return t;
}

void mcp_hints_print(const struct mcp_hint_table *t, FILE *out)
{
	const struct mcp_hint_object *o;

	if (!t || !out)
		return;
	for (o = t->head; o; o = o->next) {
		const struct mcp_hint_method *m;

		fprintf(out, "  %-6s %-40s %s\n",
			o->source == MCP_SOURCE_CORE ? "core" : "auto",
			o->object, o->summary ? o->summary : "");
		for (m = o->methods; m; m = m->next)
			fprintf(out, "         %-36s %s\n", m->name,
				m->summary ? m->summary : "");
	}
}

/* ---------------------------------------------------------------- */
/* Annotation rendering / 标注渲染                                     */
/* ---------------------------------------------------------------- */

static void annotations_to_json(json_object *dst, const struct mcp_annotations *ann)
{
	if (!ann || !ann->valid)
		return;

	json_object_object_add(dst, "readOnlyHint",
			       json_object_new_boolean(ann->read_only_hint));
	json_object_object_add(dst, "destructiveHint",
			       json_object_new_boolean(ann->destructive_hint));
	json_object_object_add(dst, "idempotentHint",
			       json_object_new_boolean(ann->idempotent_hint));
	json_object_object_add(dst, "openWorldHint",
			       json_object_new_boolean(ann->open_world_hint));
}

json_object *mcp_hints_map_for_objects(const struct mcp_hint_table *t,
				       json_object *object_names)
{
	json_object *map;
	size_t i, n;

	if (!t || !object_names || !json_object_is_type(object_names, json_type_array))
		return NULL;

	map = json_object_new_object();
	n = (size_t)json_object_array_length(object_names);

	for (i = 0; i < n; i++) {
		json_object *name_obj = json_object_array_get_idx(object_names, i);
		const struct mcp_hint_object *o;
		json_object *entry, *s;
		const char *name;

		if (!json_object_is_type(name_obj, json_type_string))
			continue;

		name = json_object_get_string(name_obj);
		o = mcp_hints_find_object(t, name);
		if (!o)
			continue;

		/* An object with neither summary nor methods adds no
		 * information; omit it so the map stays signal-dense.
		 * 既无 summary 又无方法说明的对象不提供任何信息,省略它,
		 * 让这个映射保持信息密度。 */
		s = o->summary ? json_object_new_string(o->summary) : NULL;
		if (!s && !o->methods) {
			continue;
		}

		entry = json_object_new_object();
		if (s)
			json_object_object_add(entry, "summary", s);
		json_object_object_add(entry, "source",
				       json_object_new_string(mcp_source_name(o->source)));
		json_object_object_add(map, name, entry);
	}

	if (json_object_object_length(map) == 0) {
		json_object_put(map);
		return NULL;
	}

	return map;
}

json_object *mcp_hints_object_annotation(const struct mcp_hint_table *t,
					 const char *object)
{
	const struct mcp_hint_object *o = mcp_hints_find_object(t, object);
	json_object *out, *methods;
	const struct mcp_hint_method *m;

	if (!o)
		return NULL;

	out = json_object_new_object();

	if (o->summary)
		json_object_object_add(out, "summary",
				       json_object_new_string(o->summary));
	json_object_object_add(out, "source",
			       json_object_new_string(mcp_source_name(o->source)));

	if (o->methods) {
		methods = json_object_new_object();

		for (m = o->methods; m; m = m->next) {
			json_object *me = json_object_new_object();

			if (m->summary)
				json_object_object_add(me, "summary",
						       json_object_new_string(m->summary));
			if (m->has_readonly)
				json_object_object_add(me, "readonly",
						       json_object_new_boolean(m->readonly));
			annotations_to_json(me, &m->ann);

			json_object_object_add(methods, m->name, me);
		}

		json_object_object_add(out, "methods", methods);
	}

	return out;
}
