/*
 * Direction 1 golden tests: request conversion, response conversion,
 * and the stream adapter, driven by the fixtures in
 * tests/fixtures/messages_*.
 */
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "config.h"
#include "degrade.h"
#include "log.h"
#include "messages.h"
#include "sse.h"

#define DEFAULT_MODEL "gpt-test"

static void
load_caps(const struct json *fx, struct model_caps *caps)
{
	char err[128];

	caps_defaults(caps);
	if (json_get(fx, "caps") != NULL &&
	    caps_from_json(caps, json_get(fx, "caps"), err, sizeof(err)) ==
		-1) {
		fprintf(stderr, "caps: %s\n", err);
		check_failures++;
	}
}

static const char *
backend_model(const struct json *fx)
{
	const char *m = json_get_str(fx, "model");

	return m != NULL ? m : DEFAULT_MODEL;
}

static struct json *
notes(const struct degrade *d)
{
	struct json *n;

	n = json_new_object();
	if (d->dropped.len > 0)
		json_set_str(n, "dropped", buf_str(&d->dropped));
	if (d->approx.len > 0)
		json_set_str(n, "approx", buf_str(&d->approx));
	if (d->rejected) {
		json_set(n, "reject_param",
		    d->param != NULL ? json_new_str(d->param) :
				       json_new_null());
		json_set_str(n, "reject_message", d->message);
	}
	return n;
}

/* Converts the fixture's request; the caller frees ctx and d. */
static struct json *
convert(const struct json *fx, const struct model_caps *caps,
    struct messages_ctx *ctx, struct degrade *d)
{
	memset(ctx, 0, sizeof(*ctx));
	degrade_init(d, json_get_bool(fx, "strict", false));
	return messages_convert_request(json_get(fx, "request"),
	    backend_model(fx), caps, ctx, d);
}

static void
run_request(const char *path, struct json *fx, bool *dirty)
{
	struct model_caps caps;
	struct messages_ctx ctx;
	struct degrade d;
	struct json *out;

	load_caps(fx, &caps);
	out = convert(fx, &caps, &ctx, &d);
	check_expect(path, fx, "expect", out, dirty);
	check_expect(path, fx, "expect_notes", notes(&d), dirty);
	messages_ctx_free(&ctx);
	degrade_free(&d);
	caps_free(&caps);
}

static void
run_response(const char *path, struct json *fx, bool *dirty)
{
	struct model_caps caps;
	struct messages_ctx ctx;
	struct degrade d;
	struct json *req, *out;
	int status;

	load_caps(fx, &caps);
	req = convert(fx, &caps, &ctx, &d);
	if (!CHECK(req != NULL))
		fprintf(stderr, "  %s: request rejected: %s\n", path,
		    d.message);
	out = messages_convert_response(json_get(fx, "response"), &ctx, &d,
	    &status);
	check_expect(path, fx, "expect", out, dirty);
	check_expect(path, fx, "expect_status", json_new_int(status), dirty);
	check_expect(path, fx, "expect_notes", notes(&d), dirty);
	json_free(req);
	messages_ctx_free(&ctx);
	degrade_free(&d);
	caps_free(&caps);
}

static void
run_stream(const char *path, struct json *fx, bool *dirty)
{
	struct messages_stream *s;
	struct model_caps caps;
	struct messages_ctx ctx;
	struct degrade d;
	struct json *req, *events;
	struct buf out = BUF_INIT;
	size_t i;

	load_caps(fx, &caps);
	req = convert(fx, &caps, &ctx, &d);
	if (!CHECK(req != NULL))
		fprintf(stderr, "  %s: request rejected: %s\n", path,
		    d.message);
	s = messages_stream_new(&ctx, &d);
	events = fixture_events(fx, "sse", "events");
	for (i = 0; i < json_len(events); i++)
		messages_stream_feed(s, events->kids[i], &out);
	json_free(events);
	messages_stream_finish(s, &out);
	check_expect(path, fx, "expect", sse_to_json(buf_str(&out), out.len),
	    dirty);
	check_expect(path, fx, "expect_notes", notes(&d), dirty);
	messages_stream_free(s);
	buf_free(&out);
	json_free(req);
	messages_ctx_free(&ctx);
	degrade_free(&d);
	caps_free(&caps);
}

static void
run_suite(const char *dir, void (*run)(const char *, struct json *, bool *))
{
	struct json *fx;
	char **paths;
	size_t i, n;
	bool dirty;

	paths = fixture_files(dir, &n);
	CHECK(n > 0);
	for (i = 0; i < n; i++) {
		if ((fx = load_json(paths[i])) == NULL)
			continue;
		dirty = false;
		run(paths[i], fx, &dirty);
		if (dirty) {
			write_fixture(paths[i], fx);
			fprintf(stderr, "updated %s\n", paths[i]);
		}
		json_free(fx);
	}
	free_paths(paths, n);
}

int
main(void)
{
	log_set_level(LOG_LEVEL_ERROR);
	run_suite("tests/fixtures/messages_request", run_request);
	run_suite("tests/fixtures/messages_response", run_response);
	run_suite("tests/fixtures/messages_stream", run_stream);
	return check_finish("messages_test");
}
