#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"
#include "util.h"

struct parser {
	const char *p;
	const char *end;
	const char *err;
	int depth;
};

static struct json *parse_value(struct parser *ps);

static struct json *
json_new(enum json_type type)
{
	struct json *j;

	j = xcalloc(1, sizeof(*j));
	j->type = type;
	return j;
}

void
json_free(struct json *j)
{
	size_t i;

	if (j == NULL)
		return;
	for (i = 0; i < j->nkids; i++)
		json_free(j->kids[i]);
	free((void *)j->kids);
	free(j->key);
	free(j->str);
	free(j);
}

struct json *
json_new_null(void)
{
	return json_new(JSON_NULL);
}

struct json *
json_new_bool(bool v)
{
	struct json *j;

	j = json_new(JSON_BOOL);
	j->boolean = v;
	return j;
}

struct json *
json_new_int(long long v)
{
	struct json *j;
	char tmp[32];
	int n;

	j = json_new(JSON_NUMBER);
	n = snprintf(tmp, sizeof(tmp), "%lld", v);
	j->str = xstrndup(tmp, (size_t)n);
	j->len = (size_t)n;
	return j;
}

struct json *
json_new_str(const char *s)
{
	return json_new_strn(s, strlen(s));
}

struct json *
json_new_strn(const char *s, size_t len)
{
	struct json *j;

	j = json_new(JSON_STRING);
	j->str = xstrndup(s, len);
	j->len = len;
	return j;
}

struct json *
json_new_array(void)
{
	return json_new(JSON_ARRAY);
}

struct json *
json_new_object(void)
{
	return json_new(JSON_OBJECT);
}

struct json *
json_dup(const struct json *j)
{
	struct json *d;
	size_t i;

	if (j == NULL)
		return NULL;
	d = json_new(j->type);
	d->boolean = j->boolean;
	if (j->str != NULL) {
		d->str = xstrndup(j->str, j->len);
		d->len = j->len;
	}
	if (j->nkids > 0) {
		d->kids = (struct json **)xcalloc(j->nkids, sizeof(*d->kids));
		d->cap = j->nkids;
		for (i = 0; i < j->nkids; i++) {
			d->kids[i] = json_dup(j->kids[i]);
			if (j->kids[i]->key != NULL) {
				d->kids[i]->key = xstrndup(j->kids[i]->key,
				    j->kids[i]->key_len);
				d->kids[i]->key_len = j->kids[i]->key_len;
			}
		}
		d->nkids = j->nkids;
	}
	return d;
}

bool
json_is(const struct json *j, enum json_type type)
{
	return j != NULL && j->type == type;
}

bool
json_is_str(const struct json *j, const char *s)
{
	return json_is(j, JSON_STRING) && strlen(s) == j->len &&
	    memcmp(j->str, s, j->len) == 0;
}

bool
json_is_none(const struct json *j)
{
	return j == NULL || j->type == JSON_NULL;
}

#define NO_MEMBER SIZE_MAX

static size_t
member_index(const struct json *obj, const char *key)
{
	size_t i, klen;

	if (!json_is(obj, JSON_OBJECT))
		return NO_MEMBER;
	klen = strlen(key);
	for (i = obj->nkids; i > 0; i--) {
		const struct json *m = obj->kids[i - 1];

		if (m->key_len == klen && memcmp(m->key, key, klen) == 0)
			return i - 1;
	}
	return NO_MEMBER;
}

struct json *
json_get(const struct json *obj, const char *key)
{
	size_t i;

	if ((i = member_index(obj, key)) == NO_MEMBER)
		return NULL;
	return obj->kids[i];
}

const char *
json_get_str(const struct json *obj, const char *key)
{
	const struct json *v;

	v = json_get(obj, key);
	if (!json_is(v, JSON_STRING))
		return NULL;
	return v->str;
}

bool
json_get_bool(const struct json *obj, const char *key, bool def)
{
	const struct json *v;

	v = json_get(obj, key);
	if (!json_is(v, JSON_BOOL))
		return def;
	return v->boolean;
}

bool
json_int_value(const struct json *j, long long *out)
{
	char *end;
	long long v;
	double d;

	if (!json_is(j, JSON_NUMBER))
		return false;
	if (strpbrk(j->str, ".eE") == NULL) {
		errno = 0;
		v = strtoll(j->str, &end, 10);
		if (*end != '\0' || errno == ERANGE)
			return false;
		*out = v;
		return true;
	}
	/* Accept 1.0 and 1e3, which some clients send for integers. */
	d = strtod(j->str, &end);
	if (*end != '\0' || d != d || d < -9.2e18 || d > 9.2e18)
		return false;
	v = (long long)d;
	if ((double)v != d)
		return false;
	*out = v;
	return true;
}

bool
json_get_int(const struct json *obj, const char *key, long long *out)
{
	return json_int_value(json_get(obj, key), out);
}

double
json_number_value(const struct json *j)
{
	if (!json_is(j, JSON_NUMBER))
		return 0;
	return strtod(j->str, NULL);
}

struct json *
json_at(const struct json *arr, size_t i)
{
	if (arr == NULL ||
	    (arr->type != JSON_ARRAY && arr->type != JSON_OBJECT) ||
	    i >= arr->nkids)
		return NULL;
	return arr->kids[i];
}

size_t
json_len(const struct json *j)
{
	if (j == NULL || (j->type != JSON_ARRAY && j->type != JSON_OBJECT))
		return 0;
	return j->nkids;
}

static void
kids_reserve(struct json *j, size_t n)
{
	size_t cap;

	if (n <= j->cap)
		return;
	cap = j->cap == 0 ? 4 : j->cap;
	while (cap < n)
		cap *= 2;
	j->kids = (struct json **)xrealloc((void *)j->kids,
	    cap * sizeof(*j->kids));
	j->cap = cap;
}

struct json *
json_set(struct json *obj, const char *key, struct json *val)
{
	size_t i;

	if (!json_is(obj, JSON_OBJECT))
		die("json_set on a non-object");
	free(val->key);
	val->key_len = strlen(key);
	val->key = xstrndup(key, val->key_len);
	if ((i = member_index(obj, key)) != NO_MEMBER) {
		json_free(obj->kids[i]);
		obj->kids[i] = val;
		return val;
	}
	kids_reserve(obj, obj->nkids + 1);
	obj->kids[obj->nkids++] = val;
	return val;
}

struct json *
json_set_str(struct json *obj, const char *key, const char *s)
{
	return json_set(obj, key, json_new_str(s));
}

struct json *
json_set_int(struct json *obj, const char *key, long long v)
{
	return json_set(obj, key, json_new_int(v));
}

struct json *
json_set_bool(struct json *obj, const char *key, bool v)
{
	return json_set(obj, key, json_new_bool(v));
}

struct json *
json_insert(struct json *arr, size_t i, struct json *val)
{
	if (!json_is(arr, JSON_ARRAY))
		die("json_insert on a non-array");
	if (i > arr->nkids)
		i = arr->nkids;
	free(val->key);
	val->key = NULL;
	val->key_len = 0;
	kids_reserve(arr, arr->nkids + 1);
	memmove((void *)(arr->kids + i + 1), (void *)(arr->kids + i),
	    (arr->nkids - i) * sizeof(*arr->kids));
	arr->kids[i] = val;
	arr->nkids++;
	return val;
}

struct json *
json_insert_member(struct json *obj, size_t i, const char *key,
    struct json *val)
{
	if (!json_is(obj, JSON_OBJECT))
		die("json_insert_member on a non-object");
	json_del(obj, key);
	if (i > obj->nkids)
		i = obj->nkids;
	free(val->key);
	val->key_len = strlen(key);
	val->key = xstrndup(key, val->key_len);
	kids_reserve(obj, obj->nkids + 1);
	memmove((void *)(obj->kids + i + 1), (void *)(obj->kids + i),
	    (obj->nkids - i) * sizeof(*obj->kids));
	obj->kids[i] = val;
	obj->nkids++;
	return val;
}

struct json *
json_push(struct json *arr, struct json *val)
{
	if (!json_is(arr, JSON_ARRAY))
		die("json_push on a non-array");
	return json_insert(arr, arr->nkids, val);
}

struct json *
json_take_at(struct json *arr, size_t i)
{
	struct json *v;

	if (arr == NULL || i >= arr->nkids)
		return NULL;
	v = arr->kids[i];
	memmove((void *)(arr->kids + i), (void *)(arr->kids + i + 1),
	    (arr->nkids - i - 1) * sizeof(*arr->kids));
	arr->nkids--;
	free(v->key);
	v->key = NULL;
	v->key_len = 0;
	return v;
}

struct json *
json_take(struct json *obj, const char *key)
{
	size_t i;

	if ((i = member_index(obj, key)) == NO_MEMBER)
		return NULL;
	return json_take_at(obj, i);
}

void
json_del(struct json *obj, const char *key)
{
	json_free(json_take(obj, key));
}

/* Parsing. */

static void
skip_ws(struct parser *ps)
{
	while (ps->p < ps->end &&
	    (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' ||
		*ps->p == '\r'))
		ps->p++;
}

static int
hex4(const char *p, uint32_t *out)
{
	uint32_t v;
	int i;

	v = 0;
	for (i = 0; i < 4; i++) {
		char c = p[i];

		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= (uint32_t)(c - '0');
		else if (c >= 'a' && c <= 'f')
			v |= (uint32_t)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F')
			v |= (uint32_t)(c - 'A' + 10);
		else
			return -1;
	}
	*out = v;
	return 0;
}

/* Parses the escape after a backslash; ps->p points past the 'u'. */
static int
parse_unicode_escape(struct parser *ps, struct buf *out)
{
	uint32_t cp, lo;
	char enc[4];

	if (ps->end - ps->p < 4 || hex4(ps->p, &cp) == -1) {
		ps->err = "invalid \\u escape";
		return -1;
	}
	ps->p += 4;
	if (cp >= 0xd800 && cp <= 0xdbff) {
		if (ps->end - ps->p >= 6 && ps->p[0] == '\\' &&
		    ps->p[1] == 'u' && hex4(ps->p + 2, &lo) == 0 &&
		    lo >= 0xdc00 && lo <= 0xdfff) {
			ps->p += 6;
			cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
		} else {
			cp = 0xfffd;
		}
	} else if (cp >= 0xdc00 && cp <= 0xdfff) {
		cp = 0xfffd;
	}
	buf_add(out, enc, utf8_encode(cp, enc));
	return 0;
}

static int
parse_string_raw(struct parser *ps, struct buf *out)
{
	size_t n;

	ps->p++; /* opening quote */
	for (;;) {
		unsigned char c;

		if (ps->p >= ps->end) {
			ps->err = "unterminated string";
			return -1;
		}
		c = (unsigned char)*ps->p;
		if (c == '"') {
			ps->p++;
			return 0;
		}
		if (c < 0x20) {
			ps->err = "control character in string";
			return -1;
		}
		if (c == '\\') {
			char e;

			if (ps->end - ps->p < 2) {
				ps->err = "unterminated escape";
				return -1;
			}
			e = ps->p[1];
			ps->p += 2;
			switch (e) {
			case '"':
			case '\\':
			case '/':
				buf_addc(out, e);
				break;
			case 'b':
				buf_addc(out, '\b');
				break;
			case 'f':
				buf_addc(out, '\f');
				break;
			case 'n':
				buf_addc(out, '\n');
				break;
			case 'r':
				buf_addc(out, '\r');
				break;
			case 't':
				buf_addc(out, '\t');
				break;
			case 'u':
				if (parse_unicode_escape(ps, out) == -1)
					return -1;
				break;
			default:
				ps->err = "invalid escape";
				return -1;
			}
			continue;
		}
		n = utf8_seq_len((const unsigned char *)ps->p,
		    (size_t)(ps->end - ps->p));
		if (n == 0) {
			ps->err = "invalid UTF-8 in string";
			return -1;
		}
		buf_add(out, ps->p, n);
		ps->p += n;
	}
}

static struct json *
parse_string(struct parser *ps)
{
	struct buf b = BUF_INIT;
	struct json *j;

	if (parse_string_raw(ps, &b) == -1) {
		buf_free(&b);
		return NULL;
	}
	j = json_new(JSON_STRING);
	j->len = b.len;
	j->str = buf_detach(&b);
	return j;
}

static bool
is_digit(char c)
{
	return c >= '0' && c <= '9';
}

static struct json *
parse_number(struct parser *ps)
{
	const char *start;
	struct json *j;

	start = ps->p;
	if (ps->p < ps->end && *ps->p == '-')
		ps->p++;
	if (ps->p >= ps->end || !is_digit(*ps->p)) {
		ps->err = "invalid number";
		return NULL;
	}
	if (*ps->p == '0') {
		ps->p++;
	} else {
		while (ps->p < ps->end && is_digit(*ps->p))
			ps->p++;
	}
	if (ps->p < ps->end && *ps->p == '.') {
		ps->p++;
		if (ps->p >= ps->end || !is_digit(*ps->p)) {
			ps->err = "invalid number";
			return NULL;
		}
		while (ps->p < ps->end && is_digit(*ps->p))
			ps->p++;
	}
	if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E')) {
		ps->p++;
		if (ps->p < ps->end && (*ps->p == '+' || *ps->p == '-'))
			ps->p++;
		if (ps->p >= ps->end || !is_digit(*ps->p)) {
			ps->err = "invalid number";
			return NULL;
		}
		while (ps->p < ps->end && is_digit(*ps->p))
			ps->p++;
	}
	j = json_new(JSON_NUMBER);
	j->len = (size_t)(ps->p - start);
	j->str = xstrndup(start, j->len);
	return j;
}

static bool
match_word(struct parser *ps, const char *word)
{
	size_t n;

	n = strlen(word);
	if ((size_t)(ps->end - ps->p) < n || memcmp(ps->p, word, n) != 0)
		return false;
	ps->p += n;
	return true;
}

static struct json *
parse_array(struct parser *ps)
{
	struct json *arr, *v;

	ps->p++;
	arr = json_new(JSON_ARRAY);
	skip_ws(ps);
	if (ps->p < ps->end && *ps->p == ']') {
		ps->p++;
		return arr;
	}
	for (;;) {
		if ((v = parse_value(ps)) == NULL)
			goto fail;
		kids_reserve(arr, arr->nkids + 1);
		arr->kids[arr->nkids++] = v;
		skip_ws(ps);
		if (ps->p < ps->end && *ps->p == ',') {
			ps->p++;
			continue;
		}
		if (ps->p < ps->end && *ps->p == ']') {
			ps->p++;
			return arr;
		}
		ps->err = "expected ',' or ']'";
		goto fail;
	}
fail:
	json_free(arr);
	return NULL;
}

static struct json *
parse_object(struct parser *ps)
{
	struct buf key = BUF_INIT;
	struct json *obj, *v;

	ps->p++;
	obj = json_new(JSON_OBJECT);
	skip_ws(ps);
	if (ps->p < ps->end && *ps->p == '}') {
		ps->p++;
		return obj;
	}
	for (;;) {
		skip_ws(ps);
		if (ps->p >= ps->end || *ps->p != '"') {
			ps->err = "expected member name";
			goto fail;
		}
		buf_reset(&key);
		if (parse_string_raw(ps, &key) == -1)
			goto fail;
		skip_ws(ps);
		if (ps->p >= ps->end || *ps->p != ':') {
			ps->err = "expected ':'";
			goto fail;
		}
		ps->p++;
		if ((v = parse_value(ps)) == NULL)
			goto fail;
		v->key = xstrndup(buf_str(&key), key.len);
		v->key_len = key.len;
		kids_reserve(obj, obj->nkids + 1);
		obj->kids[obj->nkids++] = v;
		skip_ws(ps);
		if (ps->p < ps->end && *ps->p == ',') {
			ps->p++;
			continue;
		}
		if (ps->p < ps->end && *ps->p == '}') {
			ps->p++;
			buf_free(&key);
			return obj;
		}
		ps->err = "expected ',' or '}'";
		goto fail;
	}
fail:
	buf_free(&key);
	json_free(obj);
	return NULL;
}

static struct json *
parse_value(struct parser *ps)
{
	struct json *v;

	skip_ws(ps);
	if (ps->p >= ps->end) {
		ps->err = "unexpected end of input";
		return NULL;
	}
	switch (*ps->p) {
	case '{':
	case '[':
		if (++ps->depth > JSON_MAX_DEPTH) {
			ps->err = "nesting too deep";
			return NULL;
		}
		v = *ps->p == '{' ? parse_object(ps) : parse_array(ps);
		ps->depth--;
		return v;
	case '"':
		return parse_string(ps);
	case 't':
		if (match_word(ps, "true"))
			return json_new_bool(true);
		break;
	case 'f':
		if (match_word(ps, "false"))
			return json_new_bool(false);
		break;
	case 'n':
		if (match_word(ps, "null"))
			return json_new_null();
		break;
	default:
		return parse_number(ps);
	}
	ps->err = "invalid literal";
	return NULL;
}

struct json *
json_parse(const char *text, size_t len, char *err, size_t errlen)
{
	struct parser ps;
	struct json *v;

	ps.p = text;
	ps.end = text + len;
	ps.err = NULL;
	ps.depth = 0;
	v = parse_value(&ps);
	if (v != NULL) {
		skip_ws(&ps);
		if (ps.p != ps.end) {
			ps.err = "trailing characters";
			json_free(v);
			v = NULL;
		}
	}
	if (v == NULL && err != NULL && errlen > 0) {
		snprintf(err, errlen, "%s at offset %zu",
		    ps.err != NULL ? ps.err : "parse error",
		    (size_t)(ps.p - text));
	}
	return v;
}

/* Serialization. */

void
json_quote(struct buf *out, const char *s, size_t len)
{
	static const char hex[] = "0123456789abcdef";
	size_t i, run;

	buf_addc(out, '"');
	run = 0;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		const char *esc;

		if (c >= 0x20 && c != '"' && c != '\\')
			continue;
		buf_add(out, s + run, i - run);
		run = i + 1;
		switch (c) {
		case '"':
			esc = "\\\"";
			break;
		case '\\':
			esc = "\\\\";
			break;
		case '\n':
			esc = "\\n";
			break;
		case '\r':
			esc = "\\r";
			break;
		case '\t':
			esc = "\\t";
			break;
		case '\b':
			esc = "\\b";
			break;
		case '\f':
			esc = "\\f";
			break;
		default:
			esc = NULL;
			break;
		}
		if (esc != NULL) {
			buf_adds(out, esc);
		} else {
			buf_adds(out, "\\u00");
			buf_addc(out, hex[c >> 4]);
			buf_addc(out, hex[c & 0xf]);
		}
	}
	buf_add(out, s + run, len - run);
	buf_addc(out, '"');
}

void
json_dump(const struct json *j, struct buf *out)
{
	size_t i;

	if (j == NULL) {
		buf_adds(out, "null");
		return;
	}
	switch (j->type) {
	case JSON_NULL:
		buf_adds(out, "null");
		break;
	case JSON_BOOL:
		buf_adds(out, j->boolean ? "true" : "false");
		break;
	case JSON_NUMBER:
		buf_add(out, j->str, j->len);
		break;
	case JSON_STRING:
		json_quote(out, j->str, j->len);
		break;
	case JSON_ARRAY:
		buf_addc(out, '[');
		for (i = 0; i < j->nkids; i++) {
			if (i > 0)
				buf_addc(out, ',');
			json_dump(j->kids[i], out);
		}
		buf_addc(out, ']');
		break;
	case JSON_OBJECT:
		buf_addc(out, '{');
		for (i = 0; i < j->nkids; i++) {
			if (i > 0)
				buf_addc(out, ',');
			json_quote(out, j->kids[i]->key, j->kids[i]->key_len);
			buf_addc(out, ':');
			json_dump(j->kids[i], out);
		}
		buf_addc(out, '}');
		break;
	}
}

char *
json_dumps(const struct json *j)
{
	struct buf b = BUF_INIT;

	json_dump(j, &b);
	return buf_detach(&b);
}
