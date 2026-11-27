/*
 * POST /v1/messages and /v1/messages/count_tokens: direction 1, an
 * Anthropic client in front of a Responses backend.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "messages.h"
#include "server.h"
#include "sse.h"
#include "tokens.h"
#include "upstream.h"
#include "util.h"

struct stream_state {
	struct http_conn *c;
	struct messages_stream *adapter;
	struct sse_parser parser;
	struct buf out;
	const char *headers;
	long long last_write;
	long long ping_ms;
	bool started; /* the HTTP response head is out */
	bool events;  /* the backend has sent an event */
	bool gone;
};

static void
send_error(struct http_conn *c, int status, const char *type,
    const char *message, const char *headers)
{
	struct json *e;

	e = messages_error(type, message);
	http_respond_json(c, status, headers, e);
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
	st->events = true;
	messages_stream_feed(st->adapter, ev, &st->out);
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

	if (st->ping_ms > 0 && mono_ms() - st->last_write >= st->ping_ms) {
		/*
		 * While the backend is silent, keep the client's connection
		 * alive. Before message_start only a comment is valid.
		 */
		if (st->events)
			messages_stream_ping(&st->out);
		else
			sse_write_comment(&st->out, "waiting for the backend");
		flush(st);
	}
	return st->gone ? 1 : 0;
}

/* The backend rejected reasoning it could not decrypt. */
static bool
is_reasoning_rejection(const struct upstream_response *resp)
{
	return resp->status == 400 &&
	    mem_find(buf_str(&resp->body), resp->body.len, "encrypted_content",
		17) != NULL;
}

static struct json *
parse_body(struct http_conn *c, const struct http_request *r)
{
	struct json *body;
	char err[128], msg[192];

	body = json_parse(r->body, r->body_len, err, sizeof(err));
	if (body == NULL || body->type != JSON_OBJECT) {
		snprintf(msg, sizeof(msg),
		    "the request body is not a JSON "
		    "object: %s",
		    body == NULL ? err : "wrong type");
		send_error(c, 400, "invalid_request_error", msg, NULL);
		json_free(body);
		return NULL;
	}
	return body;
}

static const struct route *
route_for(struct app *app, struct http_conn *c, const struct json *body)
{
	const struct route *route;
	const char *model;
	char msg[256];

	model = json_get_str(body, "model");
	if (model == NULL) {
		send_error(c, 400, "invalid_request_error",
		    "model: field required", NULL);
		return NULL;
	}
	if ((route = config_route(app->cfg, API_MESSAGES, model)) == NULL) {
		snprintf(msg, sizeof(msg), "no route for model %s", model);
		send_error(c, 404, "not_found_error", msg, NULL);
	}
	return route;
}

/* The estimated input of a converted request, as count_tokens sees it. */
static long long
estimate_input(const struct json *converted)
{
	return tokens_estimate(json_get(converted, "input")) +
	    tokens_estimate(json_get(converted, "instructions")) +
	    tokens_estimate(json_get(converted, "tools"));
}

/* Calibrates later estimates with the input count the backend reported. */
static void
observe_usage(const char *model, const struct json *converted,
    const struct json *usage)
{
	long long actual;

	if (json_get_int(usage, "input_tokens", &actual))
		tokens_observe(model, estimate_input(converted), actual);
}

static void
reply_converted(struct http_conn *c, const struct upstream_response *resp,
    const struct messages_ctx *ctx, struct degrade *d, const char *model,
    const struct json *converted)
{
	struct json *parsed, *msg;
	struct buf headers = BUF_INIT;
	int status;

	parsed = json_parse(buf_str(&resp->body), resp->body.len, NULL, 0);
	if (parsed == NULL) {
		send_error(c, 502, "api_error",
		    "the backend returned a body that is not JSON", NULL);
		return;
	}
	observe_usage(model, converted, json_get(parsed, "usage"));
	msg = messages_convert_response(parsed, ctx, d, &status);
	degrade_headers(d, &headers);
	http_respond_json(c, status, buf_str(&headers), msg);
	buf_free(&headers);
	json_free(msg);
	json_free(parsed);
}

void
messages_handle(struct app *app, struct http_conn *c,
    const struct http_request *r)
{
	const struct route *route;
	const struct model_caps *caps;
	struct upstream_request req;
	struct upstream_response resp;
	struct stream_state st;
	struct messages_ctx ctx;
	struct degrade d;
	struct buf text = BUF_INIT, headers = BUF_INIT;
	struct json *body, *converted, *e;
	const char *model;
	char *key;
	int attempt;
	bool ok;

	if ((body = parse_body(c, r)) == NULL)
		return;
	if ((route = route_for(app, c, body)) == NULL) {
		json_free(body);
		return;
	}
	if (route->backend->protocol == API_MESSAGES) {
		passthrough(app, c, r, route, "/messages", body);
		json_free(body);
		return;
	}
	model = route->target != NULL ? route->target :
					json_get_str(body, "model");
	caps = config_caps(app->cfg, model);
	memset(&ctx, 0, sizeof(ctx));
	degrade_init(&d, app->cfg->strict);
	converted = messages_convert_request(body, model, caps, &ctx, &d);
	json_free(body);
	if (converted == NULL) {
		send_error(c, d.status != 0 ? d.status : 400,
		    "invalid_request_error", d.message, NULL);
		goto out;
	}
	degrade_headers(&d, &headers);
	key = client_credential(r);
	memset(&st, 0, sizeof(st));
	for (attempt = 0; attempt < 2; attempt++) {
		buf_reset(&text);
		json_dump(converted, &text);
		memset(&req, 0, sizeof(req));
		req.backend = route->backend;
		req.path = "/responses";
		req.body = buf_str(&text);
		req.body_len = text.len;
		req.client_key = key;
		req.stream = ctx.stream;
		if (ctx.stream) {
			st.c = c;
			st.adapter = messages_stream_new(&ctx, &d);
			st.headers = buf_str(&headers);
			st.ping_ms = (long long)app->cfg->ping_interval * 1000;
			st.last_write = mono_ms();
			sse_init(&st.parser, on_event, &st);
			req.on_data = on_data;
			req.on_tick = on_tick;
			req.arg = &st;
		}
		upstream_post(&req, &resp);
		if (attempt == 0 && !st.events &&
		    is_reasoning_rejection(&resp) &&
		    messages_strip_reasoning(converted) > 0) {
			/*
			 * Defensive: OpenAI skips reasoning from another model
			 * family without an error, but a backend may refuse it.
			 */
			log_warn("backend rejected encrypted reasoning; "
				 "retrying once without reasoning items");
			upstream_response_free(&resp);
			if (ctx.stream) {
				messages_stream_free(st.adapter);
				sse_free(&st.parser);
				st.adapter = NULL;
			}
			continue;
		}
		break;
	}
	ok = resp.status >= 200 && resp.status < 300;
	if (ctx.stream && st.started && !ok) {
		/*
		 * A keep-alive already committed the 200, so the backend's
		 * error goes into the stream.
		 */
		e = resp.status == 0 ? messages_error("api_error", resp.error) :
				       messages_error_from_backend(resp.status,
					   buf_str(&resp.body), resp.body.len);
		messages_stream_fail(st.adapter,
		    json_get_str(json_get(e, "error"), "type"),
		    json_get_str(json_get(e, "error"), "message"), &st.out);
		json_free(e);
		flush(&st);
		http_stream_end(c);
	} else if (ctx.stream && (st.started || ok)) {
		/* A started stream, or a 2xx stream with no event at all. */
		messages_stream_finish(st.adapter, &st.out);
		flush(&st);
		http_stream_end(c);
	} else if (resp.status == 0) {
		send_error(c, 502, "api_error", resp.error, buf_str(&headers));
	} else if (!ok) {
		e = messages_error_from_backend(resp.status,
		    buf_str(&resp.body), resp.body.len);
		http_respond_json(c, (int)resp.status, buf_str(&headers), e);
		json_free(e);
	} else {
		reply_converted(c, &resp, &ctx, &d, model, converted);
	}
	upstream_response_free(&resp);
	if (ctx.stream) {
		observe_usage(model, converted,
		    messages_stream_backend_usage(st.adapter));
		messages_stream_free(st.adapter);
		sse_free(&st.parser);
		buf_free(&st.out);
	}
	json_free(converted);
	free(key);
out:
	buf_free(&text);
	buf_free(&headers);
	messages_ctx_free(&ctx);
	degrade_free(&d);
}

/* Keeps only the fields the input_tokens endpoint accepts. */
static void
trim_for_counting(struct json *req)
{
	static const char *const keep[] = { "model", "input", "instructions",
		"tools", "tool_choice", "text", "reasoning",
		"parallel_tool_calls" };
	size_t i, k;
	bool kept;

	for (i = req->nkids; i > 0; i--) {
		kept = false;
		for (k = 0; k < sizeof(keep) / sizeof(keep[0]); k++) {
			if (str_eq(req->kids[i - 1]->key, keep[k]))
				kept = true;
		}
		if (!kept)
			json_free(json_take_at(req, i - 1));
	}
}

void
messages_handle_count_tokens(struct app *app, struct http_conn *c,
    const struct http_request *r)
{
	const struct route *route;
	const struct model_caps *caps;
	struct upstream_request req;
	struct upstream_response resp;
	struct messages_ctx ctx;
	struct degrade d;
	struct buf text = BUF_INIT;
	struct json *body, *converted, *result, *parsed;
	long long n;
	const char *model;
	char *key;

	if ((body = parse_body(c, r)) == NULL)
		return;
	if ((route = route_for(app, c, body)) == NULL) {
		json_free(body);
		return;
	}
	if (route->backend->protocol == API_MESSAGES) {
		passthrough(app, c, r, route, "/messages/count_tokens", body);
		json_free(body);
		return;
	}
	model = route->target != NULL ? route->target :
					json_get_str(body, "model");
	caps = config_caps(app->cfg, model);
	memset(&ctx, 0, sizeof(ctx));
	ctx.count_only = true;
	/* Counting is advisory; never reject over a field. */
	degrade_init(&d, false);
	converted = messages_convert_request(body, model, caps, &ctx, &d);
	json_free(body);
	if (converted == NULL) {
		send_error(c, d.status != 0 ? d.status : 400,
		    "invalid_request_error", d.message, NULL);
		goto out;
	}
	trim_for_counting(converted);
	n = -1;
	if (caps->supports_input_tokens) {
		json_dump(converted, &text);
		key = client_credential(r);
		memset(&req, 0, sizeof(req));
		req.backend = route->backend;
		req.path = "/responses/input_tokens";
		req.body = buf_str(&text);
		req.body_len = text.len;
		req.client_key = key;
		upstream_post(&req, &resp);
		parsed = resp.status == 200 ?
		    json_parse(buf_str(&resp.body), resp.body.len, NULL, 0) :
		    NULL;
		if (!json_get_int(parsed, "input_tokens", &n))
			n = -1;
		json_free(parsed);
		upstream_response_free(&resp);
		free(key);
	}
	if (n < 0)
		n = tokens_calibrated(model, estimate_input(converted));
	result = json_new_object();
	json_set_int(result, "input_tokens", n);
	http_respond_json(c, 200, NULL, result);
	json_free(result);
	json_free(converted);
out:
	buf_free(&text);
	messages_ctx_free(&ctx);
	degrade_free(&d);
}
