/*
 * Live test against a running bridge and a real backend. It is skipped
 * unless APIBRIDGE_LIVE_URL is set, so make test stays offline:
 *
 *	APIBRIDGE_LIVE_URL=http://127.0.0.1:8787 build/cc/tests/live_test
 *
 * APIBRIDGE_LIVE_MESSAGES_MODEL and APIBRIDGE_LIVE_RESPONSES_MODEL pick
 * the client-side model names. Model output varies, so the checks look
 * at protocol structure, stop reasons, and round trips rather than at
 * exact text.
 */
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "sse.h"

struct reply {
	struct buf body;
	struct buf headers;
	long status;
};

static char stop_buf[64];
static const char *base_url;
static const char *messages_model;
static const char *responses_model;

static const char weather_tool_messages[] =
    "{\"name\":\"get_weather\",\"description\":\"Get the current weather "
    "for one city.\",\"input_schema\":{\"type\":\"object\",\"properties\":"
    "{\"city\":{\"type\":\"string\"}},\"required\":[\"city\"]}}";

static const char weather_tool_responses[] =
    "{\"type\":\"function\",\"name\":\"get_weather\",\"description\":\"Get "
    "the current weather for one city.\",\"parameters\":{\"type\":"
    "\"object\",\"properties\":{\"city\":{\"type\":\"string\"}},"
    "\"required\":[\"city\"]},\"strict\":false}";

static size_t
collect(char *data, size_t size, size_t nmemb, void *arg)
{
	buf_add(arg, data, size * nmemb);
	return size * nmemb;
}

static bool
post(const char *method, const char *path, const struct json *body,
    struct reply *rep)
{
	struct curl_slist *hdrs;
	struct buf url = BUF_INIT, text = BUF_INIT;
	CURLcode rc;
	CURL *h;

	memset(rep, 0, sizeof(*rep));
	h = curl_easy_init();
	buf_addf(&url, "%s%s", base_url, path);
	hdrs = curl_slist_append(NULL, "Content-Type: application/json");
	hdrs = curl_slist_append(hdrs, "anthropic-version: 2023-06-01");
	curl_easy_setopt(h, CURLOPT_URL, buf_str(&url));
	curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
	if (body != NULL) {
		json_dump(body, &text);
		curl_easy_setopt(h, CURLOPT_POSTFIELDS, buf_str(&text));
	}
	curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
	curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, collect);
	curl_easy_setopt(h, CURLOPT_WRITEDATA, &rep->body);
	curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, collect);
	curl_easy_setopt(h, CURLOPT_HEADERDATA, &rep->headers);
	curl_easy_setopt(h, CURLOPT_TIMEOUT, 300L);
	rc = curl_easy_perform(h);
	curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &rep->status);
	curl_slist_free_all(hdrs);
	curl_easy_cleanup(h);
	buf_free(&url);
	buf_free(&text);
	if (rc != CURLE_OK) {
		fprintf(stderr, "%s %s: %s\n", method, path,
		    curl_easy_strerror(rc));
		check_failures++;
		return false;
	}
	return true;
}

static void
reply_free(struct reply *rep)
{
	buf_free(&rep->body);
	buf_free(&rep->headers);
}

static struct json *
parse_or_null(const char *s)
{
	return json_parse(s, strlen(s), NULL, 0);
}

static struct json *
reply_json(const struct reply *rep, const char *what)
{
	struct json *j;

	j = json_parse(buf_str(&rep->body), rep->body.len, NULL, 0);
	if (j == NULL || rep->status != 200) {
		fprintf(stderr, "%s: HTTP %ld: %.400s\n", what, rep->status,
		    buf_str(&rep->body));
		check_failures++;
	}
	return j;
}

static void
note(const char *what)
{
	fprintf(stderr, "live: %s\n", what);
}

/* Messages request skeleton. */
static struct json *
messages_request(const char *user_text, long long max_tokens, bool stream)
{
	struct json *req, *msgs, *m;

	req = json_new_object();
	json_set_str(req, "model", messages_model);
	json_set_int(req, "max_tokens", max_tokens);
	if (stream)
		json_set_bool(req, "stream", true);
	msgs = json_set(req, "messages", json_new_array());
	m = json_push(msgs, json_new_object());
	json_set_str(m, "role", "user");
	json_set_str(m, "content", user_text);
	return req;
}

/*
 * Validates an Anthropic event sequence and rebuilds the message:
 * message_start first, blocks opened and closed one at a time with
 * increasing indexes, message_delta then message_stop last.
 */
static struct json *
accumulate_messages(const struct json *events, const char **stop_reason)
{
	struct json *msg, *content, *block;
	struct buf partial = BUF_INIT;
	long long index, expect;
	bool open;
	size_t i;

	msg = json_new_object();
	json_set_str(msg, "role", "assistant");
	content = json_set(msg, "content", json_new_array());
	*stop_reason = NULL;
	block = NULL;
	open = false;
	expect = 0;
	for (i = 0; i < json_len(events); i++) {
		const struct json *d = json_get(events->kids[i], "data");
		const char *type = json_get_str(d, "type");
		const struct json *delta = json_get(d, "delta");
		const char *dt = json_get_str(delta, "type");

		if (i == 0)
			check_str(type, "message_start", "first event");
		if (str_eq(type, "content_block_start")) {
			CHECK(!open);
			CHECK(json_get_int(d, "index", &index) &&
			    index == expect);
			block = json_push(content,
			    json_dup(json_get(d, "content_block")));
			buf_reset(&partial);
			open = true;
		} else if (str_eq(type, "content_block_delta")) {
			CHECK(open && json_get_int(d, "index", &index) &&
			    index == expect);
			if (block == NULL)
				continue;
			if (str_eq(dt, "text_delta")) {
				struct buf t = BUF_INIT;

				buf_adds(&t, json_get_str(block, "text"));
				buf_adds(&t, json_get_str(delta, "text"));
				json_set_str(block, "text", buf_str(&t));
				buf_free(&t);
			} else if (str_eq(dt, "thinking_delta")) {
				struct buf t = BUF_INIT;

				buf_adds(&t, json_get_str(block, "thinking"));
				buf_adds(&t, json_get_str(delta, "thinking"));
				json_set_str(block, "thinking", buf_str(&t));
				buf_free(&t);
			} else if (str_eq(dt, "signature_delta")) {
				json_set_str(block, "signature",
				    json_get_str(delta, "signature"));
			} else if (str_eq(dt, "input_json_delta")) {
				buf_adds(&partial,
				    json_get_str(delta, "partial_json"));
			}
		} else if (str_eq(type, "content_block_stop")) {
			CHECK(open);
			if (block != NULL &&
			    json_is_str(json_get(block, "type"), "tool_use")) {
				struct json *in = json_parse(buf_str(&partial),
				    partial.len, NULL, 0);

				CHECK(partial.len == 0 ||
				    json_is(in, JSON_OBJECT));
				json_set(block, "input",
				    in != NULL ? in : json_new_object());
			}
			open = false;
			expect++;
		} else if (str_eq(type, "message_delta")) {
			const char *sr = json_get_str(delta, "stop_reason");

			/* Outlives the events, which the caller frees. */
			snprintf(stop_buf, sizeof(stop_buf), "%s",
			    sr != NULL ? sr : "");
			*stop_reason = stop_buf;
			CHECK(json_get(json_get(d, "usage"), "output_tokens") !=
			    NULL);
		} else if (str_eq(type, "error")) {
			fprintf(stderr, "stream error: %s\n",
			    json_get_str(json_get(d, "error"), "message"));
			check_failures++;
		}
	}
	CHECK(!open);
	check_str(json_get_str(json_get(json_at(events, json_len(events) - 1),
				   "data"),
		      "type"),
	    "message_stop", "last event");
	buf_free(&partial);
	return msg;
}

static size_t
count_blocks(const struct json *msg, const char *type)
{
	const struct json *c = json_get(msg, "content");
	size_t i, n = 0;

	for (i = 0; i < json_len(c); i++) {
		if (json_is_str(json_get(c->kids[i], "type"), type))
			n++;
	}
	return n;
}

static void
live_messages_basic(void)
{
	struct json *req, *j;
	struct reply rep;

	note("messages: non-streaming text");
	req = messages_request("Reply with exactly: pong", 200, false);
	post("POST", "/v1/messages", req, &rep);
	j = reply_json(&rep, "messages basic");
	check_str(json_get_str(j, "type"), "message", "type");
	CHECK(count_blocks(j, "text") >= 1);
	check_str(json_get_str(j, "stop_reason"), "end_turn", "stop_reason");
	/* Thinking was not requested, so none comes back. */
	CHECK(count_blocks(j, "thinking") == 0);
	CHECK(json_get(json_get(j, "usage"), "input_tokens") != NULL);
	json_free(j);
	json_free(req);
	reply_free(&rep);

	note("messages: max_tokens cut-off");
	req = messages_request("Write a 500-word essay about rivers.", 16,
	    false);
	post("POST", "/v1/messages", req, &rep);
	j = reply_json(&rep, "messages max_tokens");
	check_str(json_get_str(j, "stop_reason"), "max_tokens",
	    "max_tokens stop_reason");
	json_free(j);
	json_free(req);
	reply_free(&rep);

	note("messages: stop sequence");
	req = messages_request(
	    "Print the integers from 1 to 12 separated by single spaces, "
	    "nothing else.",
	    200, true);
	json_push(json_set(req, "stop_sequences", json_new_array()),
	    json_new_str(" 7"));
	post("POST", "/v1/messages", req, &rep);
	{
		struct json *events = sse_to_json(buf_str(&rep.body),
		    rep.body.len);
		const char *stop;
		struct json *msg = accumulate_messages(events, &stop);
		const char *text =
		    json_get_str(json_at(json_get(msg, "content"), 0), "text");

		check_str(stop, "stop_sequence", "stop sequence");
		CHECK(text != NULL && strstr(text, " 7") == NULL &&
		    strstr(text, "6") != NULL);
		json_free(msg);
		json_free(events);
	}
	json_free(req);
	reply_free(&rep);

	note("messages: count_tokens");
	req = messages_request("How many tokens is this?", 1, false);
	json_del(req, "max_tokens");
	post("POST", "/v1/messages/count_tokens", req, &rep);
	j = reply_json(&rep, "count_tokens");
	{
		long long n = 0;

		CHECK(json_get_int(j, "input_tokens", &n) && n > 0);
	}
	json_free(j);
	json_free(req);
	reply_free(&rep);
}

static struct json *
stream_messages(struct json *req, const char **stop, struct reply *rep)
{
	struct json *events, *msg;

	post("POST", "/v1/messages", req, rep);
	if (rep->status != 200) {
		fprintf(stderr, "HTTP %ld: %.300s\n", rep->status,
		    buf_str(&rep->body));
		check_failures++;
	}
	events = sse_to_json(buf_str(&rep->body), rep->body.len);
	msg = accumulate_messages(events, stop);
	json_free(events);
	return msg;
}

/* A two-turn tool loop with thinking; the carrier must round-trip. */
static void
live_messages_tool_loop(void)
{
	struct json *req, *msg, *msgs, *user, *content, *r, *thinking;
	const char *stop;
	struct reply rep;
	size_t i;

	note("messages: streaming tool loop with thinking");
	req = messages_request("What is the weather in Paris and in Rome? "
			       "Call the tool once per city, in parallel.",
	    2000, true);
	json_push(json_set(req, "tools", json_new_array()),
	    parse_or_null(weather_tool_messages));
	thinking = json_set(req, "thinking", json_new_object());
	json_set_str(thinking, "type", "adaptive");
	json_set_str(json_set(req, "output_config", json_new_object()),
	    "effort", "low");
	msg = stream_messages(req, &stop, &rep);
	reply_free(&rep);
	check_str(stop, "tool_use", "tool loop stop_reason");
	CHECK(count_blocks(msg, "tool_use") >= 1);
	if (count_blocks(msg, "tool_use") < 2)
		note("  (the model made one call; parallel calls not shown)");
	for (i = 0; i < json_len(json_get(msg, "content")); i++) {
		const struct json *b = json_get(msg, "content")->kids[i];

		if (json_is_str(json_get(b, "type"), "thinking"))
			CHECK(str_has_prefix(json_get_str(b, "signature"),
			    "xlt1:"));
	}
	/* Second turn: send the assistant turn back with tool results. */
	msgs = json_get(req, "messages");
	json_push(msgs, json_dup(msg));
	user = json_push(msgs, json_new_object());
	json_set_str(user, "role", "user");
	content = json_set(user, "content", json_new_array());
	for (i = 0; i < json_len(json_get(msg, "content")); i++) {
		const struct json *b = json_get(msg, "content")->kids[i];

		if (!json_is_str(json_get(b, "type"), "tool_use"))
			continue;
		r = json_push(content, json_new_object());
		json_set_str(r, "type", "tool_result");
		json_set_str(r, "tool_use_id", json_get_str(b, "id"));
		json_set_str(r, "content", "Sunny, 21 degrees Celsius.");
	}
	json_free(msg);
	msg = stream_messages(req, &stop, &rep);
	check_str(stop, "end_turn", "second turn stop_reason");
	CHECK(count_blocks(msg, "text") >= 1);
	json_free(msg);
	json_free(req);
	reply_free(&rep);
}

/*
 * Validates a Responses event sequence: sequence numbers from 0 without
 * gaps, every output_item.added matched by output_item.done, and a
 * terminal event last. Returns the final Response.
 */
static struct json *
check_responses_stream(const struct reply *rep)
{
	struct json *events, *final;
	long long seq, added, done;
	size_t i;

	events = sse_to_json(buf_str(&rep->body), rep->body.len);
	final = NULL;
	added = 0;
	done = 0;
	for (i = 0; i < json_len(events); i++) {
		const struct json *d = json_get(events->kids[i], "data");
		const char *type = json_get_str(d, "type");

		if (!json_get_int(d, "sequence_number", &seq) ||
		    seq != (long long)i) {
			fprintf(stderr, "event %zu: bad sequence_number\n", i);
			check_failures++;
		}
		if (str_eq(type, "response.output_item.added"))
			added++;
		if (str_eq(type, "response.output_item.done"))
			done++;
		if (str_eq(type, "response.completed") ||
		    str_eq(type, "response.incomplete") ||
		    str_eq(type, "response.failed")) {
			CHECK(i + 1 == json_len(events));
			final = json_dup(json_get(d, "response"));
		}
	}
	CHECK(added == done);
	CHECK(final != NULL);
	json_free(events);
	return final;
}

static struct json *
responses_request(const char *input, bool stream)
{
	struct json *req;

	req = json_new_object();
	json_set_str(req, "model", responses_model);
	json_set_str(req, "input", input);
	json_set_int(req, "max_output_tokens", 2000);
	if (stream)
		json_set_bool(req, "stream", true);
	return req;
}

static const struct json *
find_item(const struct json *resp, const char *type)
{
	const struct json *out = json_get(resp, "output");
	size_t i;

	for (i = 0; i < json_len(out); i++) {
		if (json_is_str(json_get(out->kids[i], "type"), type))
			return out->kids[i];
	}
	return NULL;
}

static void
live_responses_basic(void)
{
	struct json *req, *j, *g;
	struct reply rep;
	struct buf path = BUF_INIT;

	note("responses: non-streaming text, store, GET");
	req = responses_request("Reply with exactly: pong", false);
	json_set_str(req, "instructions", "You answer tersely.");
	post("POST", "/v1/responses", req, &rep);
	j = reply_json(&rep, "responses basic");
	check_str(json_get_str(j, "status"), "completed", "status");
	CHECK(find_item(j, "message") != NULL);
	CHECK(json_get(json_get(j, "usage"), "total_tokens") != NULL);
	buf_addf(&path, "/v1/responses/%s", json_get_str(j, "id"));
	reply_free(&rep);
	post("GET", buf_str(&path), NULL, &rep);
	g = reply_json(&rep, "GET stored response");
	check_str(json_get_str(g, "id"), json_get_str(j, "id"), "stored id");
	json_free(g);
	json_free(j);
	json_free(req);
	reply_free(&rep);
	buf_free(&path);
}

/* Tool loop through previous_response_id, then a stateless resend. */
static void
live_responses_tool_loop(void)
{
	struct json *req, *resp, *input, *item, *out, *resp2, *full;
	const struct json *call;
	struct reply rep;
	size_t i;

	note("responses: streaming tool loop via previous_response_id");
	req = responses_request("What is the weather in Oslo? Use the tool.",
	    true);
	json_push(json_set(req, "tools", json_new_array()),
	    parse_or_null(weather_tool_responses));
	json_set_str(json_set(req, "reasoning", json_new_object()), "effort",
	    "low");
	json_set_str(json_get(req, "reasoning"), "summary", "auto");
	post("POST", "/v1/responses", req, &rep);
	resp = check_responses_stream(&rep);
	reply_free(&rep);
	call = find_item(resp, "function_call");
	if (!CHECK(call != NULL)) {
		json_free(resp);
		json_free(req);
		return;
	}
	CHECK(find_item(resp, "reasoning") == NULL ||
	    str_has_prefix(json_get_str(find_item(resp, "reasoning"),
			       "encrypted_content"),
		"xlt1:"));
	/* Turn two through the store. */
	json_set_str(req, "previous_response_id", json_get_str(resp, "id"));
	input = json_set(req, "input", json_new_array());
	item = json_push(input, json_new_object());
	json_set_str(item, "type", "function_call_output");
	json_set_str(item, "call_id", json_get_str(call, "call_id"));
	json_set_str(item, "output", "Snow, -3 degrees Celsius.");
	post("POST", "/v1/responses", req, &rep);
	resp2 = check_responses_stream(&rep);
	check_str(json_get_str(resp2, "status"), "completed",
	    "turn two status");
	CHECK(find_item(resp2, "message") != NULL);
	reply_free(&rep);

	note("responses: stateless resend of the full history");
	json_del(req, "previous_response_id");
	json_set_bool(req, "store", false);
	json_set_bool(req, "stream", false);
	full = json_new_array();
	item = json_push(full, json_new_object());
	json_set_str(item, "role", "user");
	json_set_str(item, "content",
	    "What is the weather in Oslo? Use the tool.");
	out = json_get(resp, "output");
	for (i = 0; i < json_len(out); i++)
		json_push(full, json_dup(out->kids[i]));
	item = json_push(full, json_new_object());
	json_set_str(item, "type", "function_call_output");
	json_set_str(item, "call_id", json_get_str(call, "call_id"));
	json_set_str(item, "output", "Snow, -3 degrees Celsius.");
	json_set(req, "input", full);
	post("POST", "/v1/responses", req, &rep);
	json_free(resp2);
	resp2 = reply_json(&rep, "stateless resend");
	check_str(json_get_str(resp2, "status"), "completed",
	    "stateless status");
	json_free(resp2);
	json_free(resp);
	json_free(req);
	reply_free(&rep);
}

int
main(void)
{
	base_url = getenv("APIBRIDGE_LIVE_URL");
	if (base_url == NULL || base_url[0] == '\0') {
		fprintf(stderr,
		    "live_test: skipped (APIBRIDGE_LIVE_URL is not "
		    "set)\n");
		return 0;
	}
	messages_model = getenv("APIBRIDGE_LIVE_MESSAGES_MODEL");
	if (messages_model == NULL)
		messages_model = "claude-haiku-5-5";
	responses_model = getenv("APIBRIDGE_LIVE_RESPONSES_MODEL");
	if (responses_model == NULL)
		responses_model = "deepseek-flash";
	curl_global_init(CURL_GLOBAL_DEFAULT);
	live_messages_basic();
	live_messages_tool_loop();
	live_responses_basic();
	live_responses_tool_loop();
	curl_global_cleanup();
	return check_finish("live_test");
}
