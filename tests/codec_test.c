/* Base64, SHA-256, the reasoning carrier, and the tool name table. */
#include <stdlib.h>
#include <string.h>

#include "carrier.h"
#include "check.h"
#include "codec.h"
#include "tool_names.h"
#include "util.h"

static void
test_base64(void)
{
	static const char *const plain[] = { "", "f", "fo", "foo", "foob",
		"fooba", "foobar" };
	static const char *const coded[] = { "", "Zg==", "Zm8=", "Zm9v",
		"Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy" };
	struct buf b = BUF_INIT;
	size_t i;

	for (i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
		buf_reset(&b);
		base64_encode(&b, plain[i], strlen(plain[i]));
		check_str(buf_str(&b), coded[i], "base64 encode");
		buf_reset(&b);
		CHECK(base64_decode(&b, coded[i], strlen(coded[i])));
		check_str(buf_str(&b), plain[i], "base64 decode");
	}
	buf_reset(&b);
	CHECK(!base64_decode(&b, "Zm9", 3));
	CHECK(!base64_decode(&b, "Zm9*", 4));
	buf_free(&b);
}

static void
hex(const unsigned char *d, size_t n, char *out)
{
	static const char digits[] = "0123456789abcdef";
	size_t i;

	for (i = 0; i < n; i++) {
		out[2 * i] = digits[d[i] >> 4];
		out[2 * i + 1] = digits[d[i] & 0xf];
	}
	out[2 * n] = '\0';
}

static void
test_sha256(void)
{
	unsigned char d[SHA256_LEN];
	char h[2 * SHA256_LEN + 1];
	char *million;

	sha256("", 0, d);
	hex(d, sizeof(d), h);
	check_str(h,
	    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
	    "sha256 empty");
	sha256("abc", 3, d);
	hex(d, sizeof(d), h);
	check_str(h,
	    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
	    "sha256 abc");
	sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
	    d);
	hex(d, sizeof(d), h);
	check_str(h,
	    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
	    "sha256 two blocks");
	million = xmalloc(1000000);
	memset(million, 'a', 1000000);
	sha256(million, 1000000, d);
	hex(d, sizeof(d), h);
	check_str(h,
	    "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
	    "sha256 million a");
	free(million);
}

static void
test_carrier(void)
{
	struct json *obj, *back;
	char *s;

	obj = json_new_object();
	json_set_str(obj, "id", "rs_1");
	json_set_str(obj, "encrypted_content", "gAAA==");
	s = carrier_encode(obj);
	CHECK(str_has_prefix(s, CARRIER_PREFIX));
	back = carrier_decode(s);
	CHECK(back != NULL && json_same(back, obj));
	json_free(back);
	free(s);
	json_free(obj);
	CHECK(carrier_decode("EqQBCkYI") == NULL);
	CHECK(carrier_decode("xlt1:!!!!") == NULL);
	/* Valid base64 of a JSON array is not a carrier. */
	CHECK(carrier_decode("xlt1:WzFd") == NULL);
	CHECK(carrier_decode(NULL) == NULL);
}

static void
test_tool_names(void)
{
	struct tool_names t;
	const char *a, *b, *c;
	char long_name[100];

	tool_names_init(&t);
	a = tool_names_add(&t, "get_weather");
	check_str(a, "get_weather", "valid name unchanged");
	b = tool_names_add(&t, "mcp.server/tool");
	CHECK(tool_name_valid(b));
	CHECK(str_has_prefix(b, "mcp_server_tool_"));
	CHECK(strlen(b) == strlen("mcp_server_tool_") + 10);
	check_str(tool_names_client(&t, b), "mcp.server/tool", "reverse");
	memset(long_name, 'x', sizeof(long_name) - 1);
	long_name[sizeof(long_name) - 1] = '\0';
	c = tool_names_add(&t, long_name);
	CHECK(strlen(c) == 64 && tool_name_valid(c));
	/* The mapping depends only on the name. */
	{
		struct tool_names u;

		tool_names_init(&u);
		check_str(tool_names_add(&u, long_name), c, "deterministic");
		tool_names_free(&u);
	}
	check_str(tool_names_client(&t, "unknown"), "unknown",
	    "unknown passes through");
	tool_names_free(&t);
}

static void
test_utf8(void)
{
	/* "a" + U+00E9 + U+1F600 */
	const char *s = "a\xc3\xa9\xf0\x9f\x98\x80";

	CHECK(utf8_count(s, 7) == 3);
	CHECK(utf8_floor(s, 7) == 7);
	CHECK(utf8_floor(s, 6) == 3);
	CHECK(utf8_floor(s, 2) == 1);
	CHECK(utf8_floor(s, 1) == 1);
}

int
main(void)
{
	test_base64();
	test_sha256();
	test_carrier();
	test_tool_names();
	test_utf8();
	return check_finish("codec_test");
}
