/*
 * Test helpers: assertions, fixture files, and JSON comparison.
 *
 * Fixture-driven tests read the JSON files in tests/fixtures/<suite>/ from the
 * project root, where make test runs them. With UPDATE_FIXTURES=1 a
 * test rewrites each fixture's expected output with what the code
 * produced; review the diff before committing it.
 */
#ifndef CHECK_H
#define CHECK_H

#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buf.h"
#include "json.h"
#include "sse.h"
#include "util.h"

static int check_failures;
static int check_count;

#define CHECK(cond) check_true((cond), #cond, __FILE__, __LINE__)

static inline bool
check_true(bool ok, const char *what, const char *file, int line)
{
	check_count++;
	if (!ok) {
		check_failures++;
		fprintf(stderr, "%s:%d: check failed: %s\n", file, line, what);
	}
	return ok;
}

static inline bool
check_str(const char *got, const char *want, const char *what)
{
	check_count++;
	if (str_eq(got, want))
		return true;
	check_failures++;
	fprintf(stderr, "%s: got \"%s\", want \"%s\"\n", what,
	    got != NULL ? got : "(null)", want != NULL ? want : "(null)");
	return false;
}

static inline char *
read_text(const char *path, size_t *len)
{
	struct buf b = BUF_INIT;
	FILE *fp;

	if ((fp = fopen(path, "r")) == NULL)
		return NULL;
	buf_read_file(&b, fp);
	fclose(fp);
	*len = b.len;
	return buf_detach(&b);
}

static inline struct json *
load_json(const char *path)
{
	struct json *j;
	char err[128];
	size_t len;
	char *text;

	if ((text = read_text(path, &len)) == NULL) {
		fprintf(stderr, "%s: cannot read\n", path);
		check_failures++;
		return NULL;
	}
	if ((j = json_parse(text, len, err, sizeof(err))) == NULL) {
		fprintf(stderr, "%s: %s\n", path, err);
		check_failures++;
	}
	free(text);
	return j;
}

static inline void
pretty_indent(struct buf *out, int depth)
{
	int i;

	for (i = 0; i < depth; i++)
		buf_adds(out, "  ");
}

static inline bool
is_flat(const struct json *j)
{
	size_t i;

	if (j->nkids > 6)
		return false;
	for (i = 0; i < j->nkids; i++) {
		if (j->kids[i]->type == JSON_ARRAY ||
		    j->kids[i]->type == JSON_OBJECT ||
		    (j->kids[i]->type == JSON_STRING && j->kids[i]->len > 40))
			return false;
	}
	return true;
}

static inline void
pretty(const struct json *j, struct buf *out, int depth)
{
	size_t i;

	if ((j->type != JSON_ARRAY && j->type != JSON_OBJECT) ||
	    j->nkids == 0 || (j->type == JSON_ARRAY && is_flat(j))) {
		json_dump(j, out);
		return;
	}
	buf_addc(out, j->type == JSON_ARRAY ? '[' : '{');
	for (i = 0; i < j->nkids; i++) {
		buf_adds(out, i == 0 ? "\n" : ",\n");
		pretty_indent(out, depth + 1);
		if (j->type == JSON_OBJECT) {
			json_quote(out, j->kids[i]->key, j->kids[i]->key_len);
			buf_adds(out, ": ");
		}
		pretty(j->kids[i], out, depth + 1);
	}
	buf_addc(out, '\n');
	pretty_indent(out, depth);
	buf_addc(out, j->type == JSON_ARRAY ? ']' : '}');
}

static inline bool
json_same(const struct json *a, const struct json *b)
{
	char *x, *y;
	bool same;

	x = json_dumps(a);
	y = json_dumps(b);
	same = strcmp(x, y) == 0;
	free(x);
	free(y);
	return same;
}

static inline bool
check_json(const char *what, const struct json *got, const struct json *want)
{
	struct buf g = BUF_INIT, w = BUF_INIT;

	check_count++;
	if (json_same(got, want))
		return true;
	check_failures++;
	if (got != NULL)
		pretty(got, &g, 0);
	if (want != NULL)
		pretty(want, &w, 0);
	fprintf(stderr, "%s: output differs\n--- want\n%s\n--- got\n%s\n", what,
	    want != NULL ? buf_str(&w) : "(none)",
	    got != NULL ? buf_str(&g) : "(none)");
	buf_free(&g);
	buf_free(&w);
	return false;
}

static inline bool
update_mode(void)
{
	const char *v = getenv("UPDATE_FIXTURES");

	return v != NULL && strcmp(v, "1") == 0;
}

static inline void
write_fixture(const char *path, const struct json *fixture)
{
	struct buf b = BUF_INIT;
	FILE *fp;

	pretty(fixture, &b, 0);
	buf_addc(&b, '\n');
	if ((fp = fopen(path, "w")) == NULL) {
		fprintf(stderr, "%s: cannot write\n", path);
		check_failures++;
	} else {
		fwrite(b.data, 1, b.len, fp);
		fclose(fp);
	}
	buf_free(&b);
}

/*
 * Compares got with fixture[key]. In update mode stores got instead.
 * Takes ownership of got.
 */
static inline void
check_expect(const char *path, struct json *fixture, const char *key,
    struct json *got, bool *dirty)
{
	struct buf what = BUF_INIT;

	if (got == NULL)
		got = json_new_null();
	if (update_mode()) {
		if (!json_same(json_get(fixture, key), got)) {
			json_set(fixture, key, got);
			*dirty = true;
			return;
		}
		json_free(got);
		return;
	}
	buf_addf(&what, "%s [%s]", path, key);
	check_json(buf_str(&what), got, json_get(fixture, key));
	buf_free(&what);
	json_free(got);
}

static inline int
compare_names(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Returns the sorted fixture paths in dir; the caller frees them. */
static inline char **
fixture_files(const char *dir, size_t *n)
{
	struct dirent *de;
	char **paths;
	size_t cap;
	DIR *d;

	*n = 0;
	cap = 16;
	paths = (char **)xcalloc(cap, sizeof(*paths));
	if ((d = opendir(dir)) == NULL) {
		fprintf(stderr, "%s: cannot open\n", dir);
		check_failures++;
		return paths;
	}
	while ((de = readdir(d)) != NULL) {
		struct buf p = BUF_INIT;
		size_t len = strlen(de->d_name);

		if (len < 6 || strcmp(de->d_name + len - 5, ".json") != 0)
			continue;
		if (*n == cap) {
			cap *= 2;
			paths = (char **)xrealloc((void *)paths,
			    cap * sizeof(*paths));
		}
		buf_addf(&p, "%s/%s", dir, de->d_name);
		paths[(*n)++] = buf_detach(&p);
	}
	closedir(d);
	qsort((void *)paths, *n, sizeof(*paths), compare_names);
	return paths;
}

static inline void
free_paths(char **paths, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		free(paths[i]);
	free((void *)paths);
}

/* Parses an SSE text into [{event, data}] for comparison. */
static inline struct json *
sse_to_json(const char *text, size_t len)
{
	struct json *arr, *ev, *parsed;
	const char *p, *end, *sep;

	arr = json_new_array();
	p = text;
	end = text + len;
	while (p < end) {
		const char *name, *data, *nl;
		size_t name_len, data_len;

		sep = mem_find(p, (size_t)(end - p), "\n\n", 2);
		if (sep == NULL)
			sep = end;
		name = NULL;
		data = NULL;
		name_len = 0;
		data_len = 0;
		while (p < sep) {
			nl = memchr(p, '\n', (size_t)(sep - p));
			if (nl == NULL)
				nl = sep;
			if (strncmp(p, "event: ", 7) == 0) {
				name = p + 7;
				name_len = (size_t)(nl - name);
			} else if (strncmp(p, "data: ", 6) == 0) {
				data = p + 6;
				data_len = (size_t)(nl - data);
			} else if (strncmp(p, ": ", 2) == 0) {
				name = "comment";
				name_len = 7;
			}
			p = nl + 1;
		}
		p = sep + 2;
		if (name == NULL && data == NULL)
			continue;
		ev = json_push(arr, json_new_object());
		json_set(ev, "event",
		    name != NULL ? json_new_strn(name, name_len) :
				   json_new_null());
		parsed = data != NULL ? json_parse(data, data_len, NULL, 0) :
					NULL;
		if (parsed == NULL)
			parsed = data != NULL ? json_new_strn(data, data_len) :
						json_new_null();
		json_set(ev, "data", parsed);
	}
	return arr;
}

static inline int
collect_event(void *arg, const char *type, const char *data, size_t len)
{
	struct json *ev;

	(void)type;
	if ((ev = json_parse(data, len, NULL, 0)) == NULL) {
		fprintf(stderr, "recorded event is not JSON\n");
		check_failures++;
		return 0;
	}
	json_push(arg, ev);
	return 0;
}

/*
 * Returns the events of a fixture: "events" as given, or "sse", raw
 * recorded SSE text, parsed by the real parser in 7-byte pieces.
 */
static inline struct json *
fixture_events(const struct json *fx, const char *sse_key,
    const char *events_key)
{
	const struct json *sse;
	struct sse_parser p;
	struct json *events;
	size_t off, n;

	sse = json_get(fx, sse_key);
	if (!json_is(sse, JSON_STRING))
		return json_dup(json_get(fx, events_key));
	events = json_new_array();
	sse_init(&p, collect_event, events);
	for (off = 0; off < sse->len; off += n) {
		n = sse->len - off < 7 ? sse->len - off : 7;
		sse_feed(&p, sse->str + off, n);
	}
	sse_free(&p);
	return events;
}

static inline int
check_finish(const char *name)
{
	if (check_failures > 0) {
		fprintf(stderr, "%s: %d of %d checks failed\n", name,
		    check_failures, check_count);
		return 1;
	}
	return 0;
}

#endif
