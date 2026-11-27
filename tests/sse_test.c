/*
 * SSE parser: line endings, comments, BOM, multi-line data, and input
 * split at every byte boundary.
 */
#include <string.h>

#include "buf.h"
#include "check.h"
#include "sse.h"

struct collected {
	struct buf text;
	int count;
};

static int
collect(void *arg, const char *type, const char *data, size_t len)
{
	struct collected *c = arg;

	buf_addf(&c->text, "[%s|", type);
	buf_add(&c->text, data, len);
	buf_addc(&c->text, ']');
	c->count++;
	return 0;
}

static void
parse_split(const char *input, size_t len, size_t step, const char *want)
{
	struct sse_parser p;
	struct collected c;
	size_t off, n;

	memset(&c, 0, sizeof(c));
	sse_init(&p, collect, &c);
	for (off = 0; off < len; off += n) {
		n = len - off < step ? len - off : step;
		sse_feed(&p, input + off, n);
	}
	if (!check_str(buf_str(&c.text), want, "sse events"))
		fprintf(stderr, "  step %zu\n", step);
	sse_free(&p);
	buf_free(&c.text);
}

static void
parse_all_splits(const char *input, const char *want)
{
	size_t len, step;

	len = strlen(input);
	for (step = 1; step <= len; step++)
		parse_split(input, len, step, want);
}

static int
stop_after_one(void *arg, const char *type, const char *data, size_t len)
{
	(void)type;
	(void)data;
	(void)len;
	(*(int *)arg)++;
	return 7;
}

int
main(void)
{
	struct sse_parser p;
	struct buf out = BUF_INIT;
	struct json *j;
	int n;

	parse_all_splits("event: a\ndata: 1\n\n", "[a|1]");
	parse_all_splits("data: x\r\n\r\ndata: y\r\r",
	    "[message|x][message|y]");
	parse_all_splits("\xef\xbb\xbf"
			 "data: bom\n\n",
	    "[message|bom]");
	parse_all_splits(": comment\nevent: e\ndata: l1\ndata: l2\n\n",
	    "[e|l1\nl2]");
	/* Exactly one leading space is stripped. */
	parse_all_splits("data:  two\ndata:none\n\n", "[message| two\nnone]");
	/* No data field: nothing is dispatched; event name resets. */
	parse_all_splits("event: x\n\ndata: d\n\n", "[message|d]");
	/* An incomplete event at the end is not dispatched. */
	parse_all_splits("data: done\n\ndata: partial", "[message|done]");
	/* A field with no colon has an empty value. */
	parse_all_splits("data\n\n", "[message|]");
	parse_all_splits("id: 3\nretry: 10\ndata: z\n\n", "[message|z]");

	n = 0;
	sse_init(&p, stop_after_one, &n);
	CHECK(sse_feed(&p, "data: a\n\ndata: b\n\n", 18) == 7);
	CHECK(n == 1);
	sse_free(&p);

	j = json_new_object();
	json_set_str(j, "type", "ping");
	sse_write(&out, "ping", j);
	check_str(buf_str(&out), "event: ping\ndata: {\"type\":\"ping\"}\n\n",
	    "sse_write");
	json_free(j);
	buf_free(&out);
	return check_finish("sse_test");
}
