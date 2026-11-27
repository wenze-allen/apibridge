/*
 * POST, GET, and DELETE /v1/responses: direction 2, a Responses
 * client in front of a Messages backend.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "responses.h"
#include "server.h"
#include "sse.h"
#include "upstream.h"
#include "usage.h"
#include "util.h"

struct stream_state {
	struct http_conn *c;
	struct responses_stream *adapter;
	struct sse_parser parser;
	struct buf out;
	const char *headers;
	long long last_write;
	long long ping_ms;
	bool started;
	bool gone;
};

struct turn {
	struct app *app;
	struct http_conn *c;
	const struct route *route;
	struct json *converted;
	struct json *base_messages; /* the request's messages, as sent */
	struct stored_history history;
	struct responses_ctx ctx;
	struct degrade d;
	struct buf headers;
	char *key;
};

static void
send_error(struct http_conn *c, int status, const char *type,
    const char *message, const char *param, const char *code)
{
	struct json *e;

	e = responses_error(type, message, param, code);
	http_respond_json(c, status, NULL, e);
	json_free(e);
}

static int
flush(struct stream_state *st)
{
	if (st->out.len == 0)
		return st->gone ? -1 : 0;
	if (!st->started) {
		st->started = true;
		if (http_stream_begin(st->c, 200, "text/event-stream",
			st->headers) == -1)
			st->gone = true;
	}
	if (!st->gone &&
	    http_stream_write(st->c, st->out.data, st->out.len) == -1)
		st->gone = true;
	buf_reset(&st->out);
	st->last_write = mono_ms();
	return st->gone ? -1 : 0;
}

static int
on_event(void *arg, const char *type, const char *data, size_t len)
{
	struct stream_state *st = arg;
	struct json *ev;
	char err[128];

	(void)type;
	if ((ev = json_parse(data, len, err, sizeof(err))) == NULL) {
		log_warn("skipping a backend event that is not JSON: %s", err);
		return 0;
	}
	responses_stream_feed(st->adapter, ev, &st->out);
	json_free(ev);
	return flush(st) == -1 ? 1 : 0;
}

static int
on_data(void *arg, const char *data, size_t len)
{
	struct stream_state *st = arg;

	return sse_feed(&st->parser, data, len) != 0 || st->gone ? 1 : 0;
}

static int
on_tick(void *arg)
{
	struct stream_state *st = arg;

	/* While the backend is silent, keep the connection alive. */
	if (st->ping_ms > 0 && mono_ms() - st->last_write >= st->ping_ms) {
		responses_stream_keepalive(&st->out);
		flush(st);
	}
	return st->gone ? 1 : 0;
}

static struct json *
lookup_item(void *arg, const char *id)
{
	return store_find_item(arg, id);
}

static void
backend_error(struct http_conn *c, const struct upstream_response *resp)
{
	struct json *e;
	int status;

	if (resp->status == 0) {
		send_error(c, 502, "server_error", resp->error, NULL, NULL);
		return;
	}
	e = responses_error_from_backend(resp->status, buf_str(&resp->body),
	    resp->body.len, &status);
	http_respond_json(c, status, NULL, e);
	json_free(e);
}

/* Maps a failed backend call to a Responses error code and message. */
static const char *
failure_code(const struct upstream_response *resp, char *msg, size_t len)
{
	struct json *parsed;
	const char *type, *m;
	const char *code;

	if (resp->status == 0) {
		snprintf(msg, len, "%s", resp->error);
		return "server_error";
	}
	parsed = json_parse(buf_str(&resp->body), resp->body.len, NULL, 0);
	type = json_get_str(json_get(parsed, "error"), "type");
	m = json_get_str(json_get(parsed, "error"), "message");
	snprintf(msg, len, "%s",
	    m != NULL ? m : "the backend returned an error");
	if (resp->status == 429 || str_eq(type, "rate_limit_error"))
		code = "rate_limit_exceeded";
	else if (resp->status == 400 || str_eq(type, "invalid_request_error"))
		code = "invalid_prompt";
	else
		code = "server_error";
	json_free(parsed);
	return code;
}

static void
call_backend(struct turn *t, struct upstream_response *resp,
    struct stream_state *st)
{
	struct upstream_request req;
	struct buf text = BUF_INIT;

	json_dump(t->converted, &text);
	memset(&req, 0, sizeof(req));
	req.backend = t->route->backend;
	req.path = "/messages";
	req.body = buf_str(&text);
	req.body_len = text.len;
	req.client_key = t->key;
	req.stream = t->ctx.stream;
	if (st != NULL) {
		sse_init(&st->parser, on_event, st);
		req.on_data = on_data;
		req.on_tick = on_tick;
		req.arg = st;
	}
	upstream_post(&req, resp);
	if (st != NULL)
		sse_free(&st->parser);
	buf_free(&text);
}

/* Sets messages to the request's messages plus the paused content. */
static void
set_continuation(struct turn *t, const struct json *content)
{
	struct json *messages, *m;

	messages = json_dup(t->base_messages);
	m = json_push(messages, json_new_object());
	json_set_str(m, "role", "assistant");
	json_set(m, "content", json_dup(content));
	json_set(t->converted, "messages", messages);
}

static void
save(struct turn *t, const struct json *response, const struct json *content)
{
	struct json *items, *messages, *m;
	const struct json *out;
	size_t i;

	if (!t->ctx.store ||
	    json_is_str(json_get(response, "status"), "failed"))
		return;
	items = json_new_array();
	for (i = 0; i < json_len(t->history.items); i++)
		json_push(items, json_dup(t->history.items->kids[i]));
	for (i = 0; i < json_len(t->ctx.input_items); i++)
		json_push(items, json_dup(t->ctx.input_items->kids[i]));
	out = json_get(response, "output");
	for (i = 0; i < json_len(out); i++)
		json_push(items, json_dup(out->kids[i]));
	messages = json_dup(t->base_messages);
	m = json_push(messages, json_new_object());
	json_set_str(m, "role", "assistant");
	json_set(m, "content", json_dup(content));
	store_put(t->app->store, t->ctx.response_id, response, items, messages,
	    t->ctx.system_items);
	json_free(items);
	json_free(messages);
}

static void
run_stream(struct turn *t)
{
	struct upstream_response resp;
	struct stream_state st;
	const struct json *content;
	const char *code;
	int continuations;
	char msg[320];

	memset(&st, 0, sizeof(st));
	st.c = t->c;
	st.adapter = responses_stream_new(&t->ctx, &t->d);
	st.headers = buf_str(&t->headers);
	st.ping_ms = (long long)t->app->cfg->ping_interval * 1000;
	st.last_write = mono_ms();
	continuations = 0;
	for (;;) {
		call_backend(t, &resp, &st);
		if (resp.status == 0 || resp.status < 200 ||
		    resp.status >= 300) {
			if (!st.started) {
				backend_error(t->c, &resp);
				upstream_response_free(&resp);
				goto out;
			}
			/*
			 * The response is already streaming, from an earlier
			 * call or a keep-alive, so the error goes into it.
			 */
			code = failure_code(&resp, msg, sizeof(msg));
			responses_stream_fail(st.adapter, code, msg, &st.out);
			upstream_response_free(&resp);
			break;
		}
		upstream_response_free(&resp);
		if (responses_stream_state(st.adapter) !=
		    RESPONSES_STREAM_PAUSED)
			break;
		if (continuations >= t->app->cfg->pause_turn_limit) {
			responses_stream_end_paused(st.adapter, &st.out);
			break;
		}
		continuations++;
		log_info("pause_turn: continuing (%d)", continuations);
		content = json_get(responses_stream_message(st.adapter),
		    "content");
		set_continuation(t, content);
		responses_stream_resume(st.adapter);
	}
	responses_stream_finish(st.adapter, &st.out);
	flush(&st);
	http_stream_end(t->c);
	save(t, responses_stream_response(st.adapter),
	    json_get(responses_stream_message(st.adapter), "content"));
out:
	responses_stream_free(st.adapter);
	buf_free(&st.out);
}

static void
run_plain(struct turn *t)
{
	struct upstream_response resp;
	struct json *merged, *usage, *msg, *response;
	const struct json *content, *v;
	const char *stop;
	int continuations;
	size_t i;

	merged = json_new_object();
	json_set_str(merged, "role", "assistant");
	json_set(merged, "content", json_new_array());
	usage = json_new_object();
	msg = NULL;
	continuations = 0;
	for (;;) {
		call_backend(t, &resp, NULL);
		if (resp.status < 200 || resp.status >= 300) {
			backend_error(t->c, &resp);
			upstream_response_free(&resp);
			goto out;
		}
		json_free(msg);
		msg = json_parse(buf_str(&resp.body), resp.body.len, NULL, 0);
		upstream_response_free(&resp);
		if (!json_is(msg, JSON_OBJECT)) {
			send_error(t->c, 502, "server_error",
			    "the backend returned a body that is not JSON",
			    NULL, NULL);
			goto out;
		}
		content = json_get(msg, "content");
		for (i = 0; i < json_len(content); i++)
			json_push(json_get(merged, "content"),
			    json_dup(content->kids[i]));
		usage_add(usage, json_get(msg, "usage"));
		stop = json_get_str(msg, "stop_reason");
		if (!str_eq(stop, "pause_turn") ||
		    continuations >= t->app->cfg->pause_turn_limit)
			break;
		continuations++;
		log_info("pause_turn: continuing (%d)", continuations);
		set_continuation(t, json_get(merged, "content"));
	}
	v = json_get(msg, "stop_reason");
	json_set(merged, "stop_reason",
	    v != NULL ? json_dup(v) : json_new_null());
	json_set(merged, "usage", usage);
	usage = NULL;
	response = responses_convert_message(merged, &t->ctx, &t->d);
	buf_reset(&t->headers);
	degrade_headers(&t->d, &t->headers);
	http_respond_json(t->c, 200, buf_str(&t->headers), response);
	save(t, response, json_get(merged, "content"));
	json_free(response);
out:
	json_free(msg);
	json_free(merged);
	json_free(usage);
}

void
responses_handle(struct app *app, struct http_conn *c,
    const struct http_request *r)
{
	struct responses_opts opts;
	const struct model_caps *caps;
	struct turn t;
	struct json *body;
	const char *model, *prev;
	char err[128], msg[256];

	body = json_parse(r->body, r->body_len, err, sizeof(err));
	if (!json_is(body, JSON_OBJECT)) {
		snprintf(msg, sizeof(msg),
		    "the request body is not a JSON object: %s",
		    body == NULL ? err : "wrong type");
		send_error(c, 400, "invalid_request_error", msg, NULL, NULL);
		json_free(body);
		return;
	}
	memset(&t, 0, sizeof(t));
	t.app = app;
	t.c = c;
	degrade_init(&t.d, app->cfg->strict);
	if ((model = json_get_str(body, "model")) == NULL) {
		send_error(c, 400, "invalid_request_error",
		    "model: field required", "model", NULL);
		goto out;
	}
	if ((t.route = config_route(app->cfg, API_RESPONSES, model)) == NULL) {
		snprintf(msg, sizeof(msg), "no route for model %s", model);
		send_error(c, 404, "invalid_request_error", msg, "model",
		    "model_not_found");
		goto out;
	}
	if (t.route->backend->protocol == API_RESPONSES) {
		passthrough(app, c, r, t.route, "/responses", body);
		goto out;
	}
	prev = json_get_str(body, "previous_response_id");
	if (prev != NULL && !store_get_history(app->store, prev, &t.history)) {
		snprintf(msg, sizeof(msg),
		    "Previous response with id '%s' not found.", prev);
		send_error(c, 400, "invalid_request_error", msg,
		    "previous_response_id", "previous_response_not_found");
		goto out;
	}
	memset(&opts, 0, sizeof(opts));
	opts.history_messages = t.history.messages;
	opts.history_system = t.history.system;
	opts.lookup = lookup_item;
	opts.lookup_arg = app->store;
	opts.reject_forced_tool = app->cfg->reject_forced_tool;
	model = t.route->target != NULL ? t.route->target : model;
	caps = config_caps(app->cfg, model);
	t.ctx.response_id = id_new("resp_");
	t.ctx.created_at = unix_time();
	t.converted = responses_convert_request(body, model, caps, &opts,
	    &t.ctx, &t.d);
	if (t.converted == NULL) {
		send_error(c, t.d.status != 0 ? t.d.status : 400,
		    "invalid_request_error", t.d.message, t.d.param, t.d.code);
		goto out;
	}
	t.base_messages = json_dup(json_get(t.converted, "messages"));
	degrade_headers(&t.d, &t.headers);
	t.key = client_credential(r);
	if (t.ctx.stream)
		run_stream(&t);
	else
		run_plain(&t);
out:
	json_free(body);
	json_free(t.converted);
	json_free(t.base_messages);
	stored_history_free(&t.history);
	responses_ctx_free(&t.ctx);
	degrade_free(&t.d);
	buf_free(&t.headers);
	free(t.key);
}

static void
not_found(struct http_conn *c, const char *id)
{
	char msg[256];

	snprintf(msg, sizeof(msg), "No response found with id '%s'.", id);
	send_error(c, 404, "invalid_request_error", msg, NULL, NULL);
}

void
responses_handle_get(struct app *app, struct http_conn *c, const char *id)
{
	struct json *resp;

	if ((resp = store_get_response(app->store, id)) == NULL) {
		not_found(c, id);
		return;
	}
	http_respond_json(c, 200, NULL, resp);
	json_free(resp);
}

void
responses_handle_delete(struct app *app, struct http_conn *c, const char *id)
{
	struct json *r;

	if (!store_delete(app->store, id)) {
		not_found(c, id);
		return;
	}
	r = json_new_object();
	json_set_str(r, "id", id);
	json_set_str(r, "object", "response");
	json_set_bool(r, "deleted", true);
	http_respond_json(c, 200, NULL, r);
	json_free(r);
}
