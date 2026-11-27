/*
 * Direction 2 golden tests: request conversion, the stream adapter,
 * and Message conversion, driven by the fixtures in
 * tests/fixtures/responses_*.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "config.h"
#include "degrade.h"
#include "log.h"
#include "responses.h"
#include "util.h"

#define DEFAULT_MODEL "claude-test"
#define CREATED_AT    1790000000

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
		if (d->code != NULL)
			json_set_str(n, "reject_code", d->code);
	}
	return n;
}

static struct json *
lookup(void *arg, const char *id)
{
	const struct json *items = arg;
	size_t i;

	for (i = 0; i < json_len(items); i++) {
		if (json_is_str(json_get(items->kids[i], "id"), id))
			return json_dup(items->kids[i]);
	}
	return NULL;
}

static struct json *
convert(const struct json *fx, const struct model_caps *caps,
    struct responses_ctx *ctx, struct degrade *d)
{
	const struct json *history, *opts;
	struct responses_opts o;
	const char *model;

	id_set_deterministic();
	memset(ctx, 0, sizeof(*ctx));
	ctx->response_id = xstrdup("resp_test");
	ctx->created_at = CREATED_AT;
	degrade_init(d, json_get_bool(fx, "strict", false));
	history = json_get(fx, "history");
	opts = json_get(fx, "options");
	memset(&o, 0, sizeof(o));
	o.history_messages = json_get(history, "messages");
	o.history_system = json_get(history, "system");
	o.lookup = lookup;
	o.lookup_arg = (void *)(uintptr_t)json_get(fx, "store_items");
	o.reject_forced_tool = json_get_bool(opts, "reject_forced_tool", false);
	model = json_get_str(fx, "model");
	return responses_convert_request(json_get(fx, "request"),
	    model != NULL ? model : DEFAULT_MODEL, caps, &o, ctx, d);
}

static void
run_request(const char *path, struct json *fx, bool *dirty)
{
	struct model_caps caps;
	struct responses_ctx ctx;
	struct degrade d;
	struct json *out, *store;

	load_caps(fx, &caps);
	out = convert(fx, &caps, &ctx, &d);
	check_expect(path, fx, "expect", out, dirty);
	check_expect(path, fx, "expect_notes", notes(&d), dirty);
	if (out != NULL) {
		/* What the store would keep for the next turn. */
		store = json_new_object();
		json_set(store, "input_items", json_dup(ctx.input_items));
		json_set(store, "system_items", json_dup(ctx.system_items));
		check_expect(path, fx, "expect_store", store, dirty);
	}
	responses_ctx_free(&ctx);
	degrade_free(&d);
	caps_free(&caps);
}

static void
feed_all(struct responses_stream *s, const struct json *events, struct buf *out)
{
	size_t i;

	for (i = 0; i < json_len(events); i++)
		responses_stream_feed(s, events->kids[i], out);
}

static struct json *
user_item(const char *text)
{
	struct json *m;

	m = json_new_object();
	json_set_str(m, "type", "message");
	json_set_str(m, "role", "user");
	json_set_str(m, "content", text);
	return m;
}

/*
 * A stateless client resends the output items it received. Converting
 * them back must give exactly the assistant blocks the backend
 * produced, or the prefix check of models that keep earlier thinking
 * would fail.
 */
static void
check_roundtrip(const char *path, const struct json *fx,
    const struct model_caps *caps, const struct json *response,
    const struct json *message)
{
	struct responses_ctx ctx;
	struct responses_opts o;
	struct degrade d;
	struct json *req, *input, *out, *got;
	const struct json *msgs, *output;
	struct buf what = BUF_INIT;
	size_t i, j;

	req = json_dup(json_get(fx, "request"));
	json_del(req, "stream");
	input = json_set(req, "input", json_new_array());
	json_push(input, user_item("x"));
	output = json_get(response, "output");
	for (i = 0; i < json_len(output); i++)
		json_push(input, json_dup(output->kids[i]));
	json_push(input, user_item("next"));
	memset(&ctx, 0, sizeof(ctx));
	memset(&o, 0, sizeof(o));
	degrade_init(&d, false);
	out = responses_convert_request(req, DEFAULT_MODEL, caps, &o, &ctx, &d);
	got = json_new_array();
	msgs = json_get(out, "messages");
	for (i = 0; i < json_len(msgs); i++) {
		const struct json *c = json_get(msgs->kids[i], "content");

		if (!json_is_str(json_get(msgs->kids[i], "role"), "assistant"))
			continue;
		for (j = 0; j < json_len(c); j++)
			json_push(got, json_dup(c->kids[j]));
	}
	buf_addf(&what, "%s [roundtrip]", path);
	check_json(buf_str(&what), got, json_get(message, "content"));
	buf_free(&what);
	json_free(got);
	json_free(out);
	json_free(req);
	responses_ctx_free(&ctx);
	degrade_free(&d);
}

static void
run_stream(const char *path, struct json *fx, bool *dirty)
{
	struct responses_stream *s;
	struct model_caps caps;
	struct responses_ctx ctx;
	struct degrade d;
	const struct json *more;
	struct json *req, *events;
	struct buf out = BUF_INIT;
	size_t i;

	load_caps(fx, &caps);
	req = convert(fx, &caps, &ctx, &d);
	if (!CHECK(req != NULL))
		fprintf(stderr, "  %s: request rejected: %s\n", path,
		    d.message);
	s = responses_stream_new(&ctx, &d);
	events = fixture_events(fx, "sse", "events");
	feed_all(s, events, &out);
	json_free(events);
	more = json_get(fx, "continuations");
	for (i = 0; i < json_len(more); i++) {
		if (responses_stream_state(s) != RESPONSES_STREAM_PAUSED)
			break;
		responses_stream_resume(s);
		feed_all(s, more->kids[i], &out);
	}
	if (json_get_bool(fx, "end_paused", false))
		responses_stream_end_paused(s, &out);
	responses_stream_finish(s, &out);
	check_expect(path, fx, "expect", sse_to_json(buf_str(&out), out.len),
	    dirty);
	check_expect(path, fx, "expect_message",
	    json_dup(responses_stream_message(s)), dirty);
	if (json_get_bool(fx, "roundtrip", false))
		check_roundtrip(path, fx, &caps, responses_stream_response(s),
		    responses_stream_message(s));
	check_expect(path, fx, "expect_notes", notes(&d), dirty);
	responses_stream_free(s);
	buf_free(&out);
	json_free(req);
	responses_ctx_free(&ctx);
	degrade_free(&d);
	caps_free(&caps);
}

static void
run_message(const char *path, struct json *fx, bool *dirty)
{
	struct model_caps caps;
	struct responses_ctx ctx;
	struct degrade d;
	struct json *req, *out;

	load_caps(fx, &caps);
	req = convert(fx, &caps, &ctx, &d);
	if (!CHECK(req != NULL))
		fprintf(stderr, "  %s: request rejected: %s\n", path,
		    d.message);
	out = responses_convert_message(json_get(fx, "message"), &ctx, &d);
	check_expect(path, fx, "expect", out, dirty);
	check_expect(path, fx, "expect_notes", notes(&d), dirty);
	json_free(req);
	responses_ctx_free(&ctx);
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
	run_suite("tests/fixtures/responses_request", run_request);
	run_suite("tests/fixtures/responses_stream", run_stream);
	run_suite("tests/fixtures/responses_message", run_message);
	return check_finish("responses_test");
}
