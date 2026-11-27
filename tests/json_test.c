/* JSON parser and serializer. */
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "json.h"

static void
roundtrip(const char *in, const char *want)
{
	struct json *j;
	char err[128];
	char *out;

	j = json_parse(in, strlen(in), err, sizeof(err));
	if (!CHECK(j != NULL)) {
		fprintf(stderr, "  input %s: %s\n", in, err);
		return;
	}
	out = json_dumps(j);
	check_str(out, want, in);
	free(out);
	json_free(j);
}

static void
rejects(const char *in, size_t len)
{
	struct json *j;

	j = json_parse(in, len, NULL, 0);
	if (!CHECK(j == NULL))
		fprintf(stderr, "  accepted invalid input %.*s\n", (int)len,
		    in);
	json_free(j);
}

static void
test_roundtrip(void)
{
	roundtrip("{}", "{}");
	roundtrip(" [ 1 , 2.5e3 , -0 , true , false , null ] ",
	    "[1,2.5e3,-0,true,false,null]");
	roundtrip("{\"b\":1,\"a\":{\"c\":[]}}", "{\"b\":1,\"a\":{\"c\":[]}}");
	/* Big integers keep their text. */
	roundtrip("123456789012345678901234567890",
	    "123456789012345678901234567890");
	roundtrip("\"tab\\there\\n\\u0001\"", "\"tab\\there\\n\\u0001\"");
	roundtrip("\"\\u00e9\\ud83d\\ude00\"", "\"\xc3\xa9\xf0\x9f\x98\x80\"");
	/* A lone surrogate becomes U+FFFD. */
	roundtrip("\"\\ud800x\"", "\"\xef\xbf\xbdx\"");
	roundtrip("\"a\\/b\"", "\"a/b\"");
}

static void
test_rejects(void)
{
	static const char *const bad[] = { "", "{", "[1,]", "{\"a\"}",
		"{\"a\":1,}", "01", "1.", "-", "tru", "\"\\x\"", "\"a", "[1] 2",
		"{'a':1}", "\"\x01\"", "nan", "1e" };
	char deep[JSON_MAX_DEPTH + 2];
	size_t i;

	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		rejects(bad[i], strlen(bad[i]));
	/* Invalid UTF-8: overlong, surrogate, truncated. */
	rejects("\"\xc0\xaf\"", 4);
	rejects("\"\xed\xa0\x80\"", 5);
	rejects("\"\xe2\x82\"", 4);
	memset(deep, '[', sizeof(deep));
	rejects(deep, sizeof(deep));
}

static void
test_nul_in_string(void)
{
	struct json *j;
	char *out;

	j = json_parse("\"a\\u0000b\"", 10, NULL, 0);
	if (!CHECK(j != NULL))
		return;
	CHECK(j->len == 3 && j->str[1] == '\0');
	out = json_dumps(j);
	check_str(out, "\"a\\u0000b\"", "NUL round trip");
	free(out);
	json_free(j);
}

static void
test_tree_ops(void)
{
	struct json *o, *a, *v;
	long long n;
	char *out;

	o = json_new_object();
	json_set_str(o, "x", "1");
	json_set_int(o, "y", 2);
	json_set_bool(o, "z", true);
	/* Replacing keeps the position. */
	json_set_int(o, "x", 3);
	out = json_dumps(o);
	check_str(out, "{\"x\":3,\"y\":2,\"z\":true}", "set keeps order");
	free(out);
	CHECK(json_get_int(o, "y", &n) && n == 2);
	CHECK(json_get_str(o, "y") == NULL);
	CHECK(json_get_bool(o, "z", false));
	v = json_take(o, "y");
	CHECK(v != NULL && v->key == NULL);
	a = json_new_array();
	json_push(a, v);
	json_insert(a, 0, json_new_str("first"));
	out = json_dumps(a);
	check_str(out, "[\"first\",2]", "array insert");
	free(out);
	json_del(o, "z");
	CHECK(json_len(o) == 1);
	v = json_dup(o);
	out = json_dumps(v);
	check_str(out, "{\"x\":3}", "dup");
	free(out);
	json_free(v);
	json_free(o);
	json_free(a);
}

static void
test_numbers(void)
{
	struct json *j;
	long long n;

	j = json_parse("[1.0, 1e3, 1.5, 9223372036854775808]", 36, NULL, 0);
	if (!CHECK(j != NULL))
		return;
	CHECK(json_int_value(j->kids[0], &n) && n == 1);
	CHECK(json_int_value(j->kids[1], &n) && n == 1000);
	CHECK(!json_int_value(j->kids[2], &n));
	CHECK(!json_int_value(j->kids[3], &n));
	json_free(j);
}

static void
test_duplicate_keys(void)
{
	struct json *j;
	long long n;

	j = json_parse("{\"a\":1,\"a\":2}", 13, NULL, 0);
	if (!CHECK(j != NULL))
		return;
	/* The last member wins, as in most JSON parsers. */
	CHECK(json_get_int(j, "a", &n) && n == 2);
	json_free(j);
}

int
main(void)
{
	test_roundtrip();
	test_rejects();
	test_nul_in_string();
	test_tree_ops();
	test_numbers();
	test_duplicate_keys();
	return check_finish("json_test");
}
