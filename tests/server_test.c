/*
 * End-to-end test without a network: the bridge and a scripted mock
 * backend run in this process on ephemeral ports, and a libcurl client
 * drives the bridge. The backend model name selects the mock's script.
 */
#include <sys/socket.h>

#include <arpa/inet.h>
#include <curl/curl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "config.h"
#include "http.h"
#include "log.h"
#include "response_store.h"
#include "server.h"
#include "sse.h"
#include "upstream.h"

struct mock {
	pthread_mutex_t lock;
	struct json *bodies; /* every request body, in order */
};

struct reply {
	struct buf body;
	struct buf headers;
	long status;
};

static struct mock mock;
static int bridge_port;

/* Longer than the bridge's 1-second ping interval in this test. */
static void
slow_backend(void)
{
	struct timespec ts = { 2, 300000000 };

	nanosleep(&ts, NULL);
}

static void
mock_record(const struct json *body)
{
	pthread_mutex_lock(&mock.lock);
	json_push(mock.bodies, json_dup(body));
	pthread_mutex_unlock(&mock.lock);
}

static struct json *
mock_last(void)
{
	struct json *j;

	pthread_mutex_lock(&mock.lock);
	j = json_dup(json_at(mock.bodies, json_len(mock.bodies) - 1));
	pthread_mutex_unlock(&mock.lock);
	return j;
}

static size_t
mock_count(void)
{
	size_t n;

	pthread_mutex_lock(&mock.lock);
	n = json_len(mock.bodies);
	pthread_mutex_unlock(&mock.lock);
	return n;
}

/* Writes SSE text in small, odd-sized pieces to exercise reassembly. */
static void
stream_text(struct http_conn *c, const char *text)
{
	size_t len, off, n;

	http_stream_begin(c, 200, "text/event-stream", NULL);
	len = strlen(text);
	for (off = 0; off < len; off += n) {
		n = len - off < 7 ? len - off : 7;
		http_stream_write(c, text + off, n);
	}
	http_stream_end(c);
}

static const char responses_stream_text[] =
    "event: response.created\n"
    "data: {\"type\":\"response.created\",\"response\":{\"id\":\"resp_m\"}}\n\n"
    "event: response.content_part.added\n"
    "data: {\"type\":\"response.content_part.added\",\"output_index\":0,"
    "\"content_index\":0,\"part\":{\"type\":\"output_text\",\"text\":\"\"}}\n\n"
    ": keep-alive comment\n\n"
    "event: response.output_text.delta\r\n"
    "data: {\"type\":\"response.output_text.delta\",\"output_index\":0,"
    "\"content_index\":0,\"delta\":\"Hi \"}\r\n\r\n"
    "event: response.output_item.added\n"
    "data: {\"type\":\"response.output_item.added\",\"output_index\":1,"
    "\"item\":{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":"
    "\"call_1\",\"name\":\"get_weather\",\"arguments\":\"\"}}\n\n"
    "event: response.function_call_arguments.delta\n"
    "data: {\"type\":\"response.function_call_arguments.delta\","
    "\"output_index\":1,\"item_id\":\"fc_1\",\"delta\":\"{}\"}\n\n"
    "event: response.output_item.done\n"
    "data: {\"type\":\"response.output_item.done\",\"output_index\":1,"
    "\"item\":{\"type\":\"function_call\",\"id\":\"fc_1\",\"call_id\":"
    "\"call_1\",\"name\":\"get_weather\",\"arguments\":\"{}\"}}\n\n"
    "event: response.completed\n"
    "data: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_m\","
    "\"status\":\"completed\",\"usage\":{\"input_tokens\":3,"
    "\"output_tokens\":2}}}\n\n";

static const char responses_basic[] =
    "{\"id\":\"resp_m\",\"object\":\"response\",\"status\":\"completed\","
    "\"output\":[{\"type\":\"reasoning\",\"id\":\"rs_m\",\"summary\":"
    "[{\"type\":\"summary_text\",\"text\":\"think\"}],"
    "\"encrypted_content\":\"ENC\"},{\"type\":\"message\",\"content\":"
    "[{\"type\":\"output_text\",\"text\":\"Hello\"}]}],"
    "\"usage\":{\"input_tokens\":5,\"output_tokens\":7}}";

static bool
has_reasoning_item(const struct json *body)
{
	const struct json *input = json_get(body, "input");
	size_t i;

	for (i = 0; i < json_len(input); i++) {
		if (json_is_str(json_get(input->kids[i], "type"), "reasoning"))
			return true;
	}
	return false;
}

static void
mock_responses(struct http_conn *c, const struct json *body)
{
	const char *model = json_get_str(body, "model");

	if (str_eq(model, "claude-slow-429"))
		slow_backend();
	if (str_eq(model, "claude-429") || str_eq(model, "claude-slow-429")) {
		const char *e = "{\"error\":{\"message\":\"slow down\","
				"\"type\":\"requests\","
				"\"code\":\"rate_limit_exceeded\"}}";

		http_respond(c, 429, "application/json", NULL, e, strlen(e));
		return;
	}
	if (str_eq(model, "claude-retry") && has_reasoning_item(body)) {
		const char *e =
		    "{\"error\":{\"message\":\"The encrypted_content "
		    "could not be verified.\",\"type\":"
		    "\"invalid_request_error\"}}";

		http_respond(c, 400, "application/json", NULL, e, strlen(e));
		return;
	}
	if (json_get_bool(body, "stream", false)) {
		stream_text(c, responses_stream_text);
		return;
	}
	http_respond(c, 200, "application/json", NULL, responses_basic,
	    strlen(responses_basic));
}

static bool
ends_with_assistant(const struct json *body)
{
	const struct json *m = json_get(body, "messages");

	return json_len(m) > 0 &&
	    json_is_str(json_get(m->kids[json_len(m) - 1], "role"),
		"assistant");
}

static void
message_events(struct buf *out, const char *text, const char *stop)
{
	buf_adds(out,
	    "event: message_start\ndata: {\"type\":\"message_start\","
	    "\"message\":{\"id\":\"msg_m\",\"usage\":{\"input_tokens\":4,"
	    "\"output_tokens\":1}}}\n\n"
	    "event: ping\ndata: {\"type\":\"ping\"}\n\n"
	    "event: content_block_start\ndata: {\"type\":"
	    "\"content_block_start\",\"index\":0,\"content_block\":"
	    "{\"type\":\"text\",\"text\":\"\"}}\n\n");
	buf_addf(out,
	    "event: content_block_delta\ndata: {\"type\":"
	    "\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
	    "\"text_delta\",\"text\":\"%s\"}}\n\n",
	    text);
	buf_addf(out,
	    "event: content_block_stop\ndata: {\"type\":"
	    "\"content_block_stop\",\"index\":0}\n\n"
	    "event: message_delta\ndata: {\"type\":\"message_delta\","
	    "\"delta\":{\"stop_reason\":\"%s\"},\"usage\":{\"output_tokens\":"
	    "2}}\n\n"
	    "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
	    stop);
}

static void
mock_messages(struct http_conn *c, const struct json *body)
{
	const char *model = json_get_str(body, "model");
	struct buf out = BUF_INIT;
	const char *text, *stop;

	if (str_eq(model, "gpt-529")) {
		const char *e = "{\"type\":\"error\",\"error\":{\"type\":"
				"\"overloaded_error\",\"message\":\"busy\"}}";

		http_respond(c, 529, "application/json", NULL, e, strlen(e));
		return;
	}
	if (str_eq(model, "gpt-slow"))
		slow_backend();
	text = "Hello";
	stop = "end_turn";
	if (str_eq(model, "gpt-pause") && !ends_with_assistant(body)) {
		text = "A";
		stop = "pause_turn";
	} else if (str_eq(model, "gpt-pause")) {
		text = "B";
	}
	if (json_get_bool(body, "stream", false)) {
		message_events(&out, text, stop);
		stream_text(c, buf_str(&out));
	} else {
		buf_addf(&out,
		    "{\"id\":\"msg_m\",\"type\":\"message\",\"role\":"
		    "\"assistant\",\"content\":[{\"type\":\"text\",\"text\":"
		    "\"%s\"}],\"stop_reason\":\"%s\",\"usage\":"
		    "{\"input_tokens\":4,\"output_tokens\":2}}",
		    text, stop);
		http_respond(c, 200, "application/json", NULL, buf_str(&out),
		    out.len);
	}
	buf_free(&out);
}

static void
mock_handle(void *arg, struct http_conn *c, const struct http_request *r)
{
	struct json *body;

	(void)arg;
	body = json_parse(r->body, r->body_len, NULL, 0);
	if (body == NULL) {
		http_respond(c, 400, "text/plain", NULL, "bad", 3);
		return;
	}
	mock_record(body);
	if (strcmp(r->path, "/v1/responses") == 0)
		mock_responses(c, body);
	else if (strcmp(r->path, "/v1/messages") == 0)
		mock_messages(c, body);
	else
		http_respond(c, 404, "text/plain", NULL, "no", 2);
	json_free(body);
}

static void *
server_main(void *arg)
{
	http_server_run(arg);
	return NULL;
}

static size_t
collect(char *data, size_t size, size_t nmemb, void *arg)
{
	buf_add(arg, data, size * nmemb);
	return size * nmemb;
}

/* POSTs body (or GETs/DELETEs when body is NULL) to the bridge. */
static void
request(CURL *h, const char *method, const char *path, const char *body,
    const char *auth, struct reply *rep)
{
	struct curl_slist *hdrs = NULL;
	struct buf url = BUF_INIT;

	memset(rep, 0, sizeof(*rep));
	buf_addf(&url, "http://127.0.0.1:%d%s", bridge_port, path);
	curl_easy_reset(h);
	curl_easy_setopt(h, CURLOPT_URL, buf_str(&url));
	curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
	if (body != NULL) {
		curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
		hdrs = curl_slist_append(hdrs,
		    "Content-Type: application/json");
	}
	if (auth != NULL)
		hdrs = curl_slist_append(hdrs, auth);
	curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
	curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, collect);
	curl_easy_setopt(h, CURLOPT_WRITEDATA, &rep->body);
	curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, collect);
	curl_easy_setopt(h, CURLOPT_HEADERDATA, &rep->headers);
	curl_easy_setopt(h, CURLOPT_TIMEOUT, 20L);
	if (!CHECK(curl_easy_perform(h) == CURLE_OK))
		fprintf(stderr, "  request %s %s failed\n", method, path);
	curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &rep->status);
	curl_slist_free_all(hdrs);
	buf_free(&url);
}

static void
reply_free(struct reply *rep)
{
	buf_free(&rep->body);
	buf_free(&rep->headers);
}

static struct json *
reply_json(const struct reply *rep)
{
	struct json *j = json_parse(buf_str(&rep->body), rep->body.len, NULL,
	    0);

	if (!CHECK(j != NULL))
		fprintf(stderr, "  not JSON: %s\n", buf_str(&rep->body));
	return j;
}

static const char *
event_type(const struct json *events, size_t i)
{
	return json_get_str(json_get(json_at(events, i), "data"), "type");
}

static void
test_messages(CURL *h)
{
	struct reply rep;
	struct json *j, *events, *last;
	const char *sig;
	char body[512];

	request(h, "GET", "/health", NULL, NULL, &rep);
	CHECK(rep.status == 200);
	reply_free(&rep);

	request(h, "POST", "/v1/messages?beta=true",
	    "{\"model\":\"claude-basic\",\"max_tokens\":100,\"thinking\":"
	    "{\"type\":\"adaptive\"},\"messages\":[{\"role\":\"user\","
	    "\"content\":\"Hi\"}]}",
	    NULL, &rep);
	CHECK(rep.status == 200);
	j = reply_json(&rep);
	check_str(json_get_str(j, "type"), "message", "message type");
	check_str(json_get_str(j, "stop_reason"), "end_turn", "stop_reason");
	sig = json_get_str(json_at(json_get(j, "content"), 0), "signature");
	CHECK(str_has_prefix(sig, "xlt1:"));
	check_str(json_get_str(json_at(json_get(j, "content"), 1), "text"),
	    "Hello", "text");
	last = mock_last();
	CHECK(json_get_bool(last, "store", true) == false);
	json_free(last);

	/* The carried signature restores the reasoning item next turn. */
	snprintf(body, sizeof(body),
	    "{\"model\":\"claude-retry\",\"max_tokens\":100,\"messages\":["
	    "{\"role\":\"user\",\"content\":\"Hi\"},{\"role\":\"assistant\","
	    "\"content\":[{\"type\":\"thinking\",\"thinking\":\"think\","
	    "\"signature\":\"%s\"},{\"type\":\"text\",\"text\":\"Hello\"}]},"
	    "{\"role\":\"user\",\"content\":\"Again\"}]}",
	    sig);
	json_free(j);
	reply_free(&rep);
	request(h, "POST", "/v1/messages", body, NULL, &rep);
	CHECK(rep.status == 200);
	last = mock_last();
	/* The first attempt carried reasoning; the retry dropped it. */
	CHECK(!has_reasoning_item(last));
	json_free(last);
	pthread_mutex_lock(&mock.lock);
	CHECK(has_reasoning_item(
	    json_at(mock.bodies, json_len(mock.bodies) - 2)));
	pthread_mutex_unlock(&mock.lock);
	reply_free(&rep);

	request(h, "POST", "/v1/messages",
	    "{\"model\":\"claude-basic\",\"max_tokens\":100,\"stream\":true,"
	    "\"top_k\":3,\"messages\":[{\"role\":\"user\",\"content\":"
	    "\"Hi\"}]}",
	    NULL, &rep);
	CHECK(rep.status == 200);
	CHECK(strstr(buf_str(&rep.headers), "x-translator-dropped: top_k") !=
	    NULL);
	events = sse_to_json(buf_str(&rep.body), rep.body.len);
	check_str(event_type(events, 0), "message_start", "first event");
	check_str(event_type(events, json_len(events) - 1), "message_stop",
	    "last event");
	check_str(json_get_str(json_get(json_get(json_at(events,
						     json_len(events) - 2),
					    "data"),
				   "delta"),
		      "stop_reason"),
	    "tool_use", "stream stop_reason");
	json_free(events);
	reply_free(&rep);

	request(h, "POST", "/v1/messages",
	    "{\"model\":\"claude-429\",\"max_tokens\":10,\"messages\":"
	    "[{\"role\":\"user\",\"content\":\"x\"}]}",
	    NULL, &rep);
	CHECK(rep.status == 429);
	j = reply_json(&rep);
	check_str(json_get_str(json_get(j, "error"), "type"),
	    "rate_limit_error", "429 type");
	json_free(j);
	reply_free(&rep);

	request(h, "POST", "/v1/messages",
	    "{\"model\":\"other\",\"max_tokens\":10,\"messages\":[]}", NULL,
	    &rep);
	CHECK(rep.status == 404);
	reply_free(&rep);

	request(h, "POST", "/v1/messages",
	    "{\"model\":\"claude-basic\",\"max_tokens\":10,\"container\":"
	    "\"c\",\"messages\":[]}",
	    NULL, &rep);
	CHECK(rep.status == 400);
	reply_free(&rep);

	request(h, "POST", "/v1/messages/count_tokens",
	    "{\"model\":\"claude-basic\",\"messages\":[{\"role\":\"user\","
	    "\"content\":\"one two three four\"}]}",
	    NULL, &rep);
	CHECK(rep.status == 200);
	j = reply_json(&rep);
	CHECK(json_get(j, "input_tokens") != NULL);
	json_free(j);
	reply_free(&rep);
}

static void
test_responses(CURL *h)
{
	struct reply rep;
	struct json *j, *events, *last;
	struct buf path = BUF_INIT, body = BUF_INIT;
	long long seq, prev;
	size_t i;
	char *id;

	request(h, "POST", "/v1/responses",
	    "{\"model\":\"gpt-basic\",\"input\":\"Hi\",\"instructions\":"
	    "\"Be kind.\"}",
	    "Authorization: Bearer client-key", &rep);
	CHECK(rep.status == 200);
	j = reply_json(&rep);
	check_str(json_get_str(j, "status"), "completed", "status");
	CHECK(str_has_prefix(json_get_str(j, "id"), "resp_"));
	id = xstrdup(
	    json_get_str(j, "id") != NULL ? json_get_str(j, "id") : "");
	json_free(j);
	reply_free(&rep);

	buf_addf(&path, "/v1/responses/%s", id);
	request(h, "GET", buf_str(&path), NULL, NULL, &rep);
	CHECK(rep.status == 200);
	j = reply_json(&rep);
	check_str(json_get_str(j, "id"), id, "stored id");
	json_free(j);
	reply_free(&rep);

	buf_addf(&body,
	    "{\"model\":\"gpt-basic\",\"previous_response_id\":\"%s\","
	    "\"input\":\"Again\"}",
	    id);
	request(h, "POST", "/v1/responses", buf_str(&body), NULL, &rep);
	CHECK(rep.status == 200);
	last = mock_last();
	/* user, assistant (from the store), user */
	CHECK(json_len(json_get(last, "messages")) == 3);
	/* The previous turn's instructions do not carry over. */
	CHECK(json_get(last, "system") == NULL);
	json_free(last);
	reply_free(&rep);

	request(h, "DELETE", buf_str(&path), NULL, NULL, &rep);
	CHECK(rep.status == 200);
	reply_free(&rep);
	request(h, "GET", buf_str(&path), NULL, NULL, &rep);
	CHECK(rep.status == 404);
	reply_free(&rep);
	request(h, "POST", "/v1/responses", buf_str(&body), NULL, &rep);
	CHECK(rep.status == 400);
	j = reply_json(&rep);
	check_str(json_get_str(json_get(j, "error"), "code"),
	    "previous_response_not_found", "missing previous id");
	json_free(j);
	reply_free(&rep);

	request(h, "POST", "/v1/responses",
	    "{\"model\":\"gpt-basic\",\"input\":\"Hi\",\"stream\":true}", NULL,
	    &rep);
	CHECK(rep.status == 200);
	events = sse_to_json(buf_str(&rep.body), rep.body.len);
	check_str(event_type(events, 0), "response.created", "first event");
	check_str(event_type(events, json_len(events) - 1),
	    "response.completed", "last event");
	prev = -1;
	for (i = 0; i < json_len(events); i++) {
		json_get_int(json_get(json_at(events, i), "data"),
		    "sequence_number", &seq);
		CHECK(seq == prev + 1);
		prev = seq;
	}
	json_free(events);
	reply_free(&rep);

	request(h, "POST", "/v1/responses",
	    "{\"model\":\"gpt-pause\",\"input\":\"Hi\",\"store\":false}", NULL,
	    &rep);
	CHECK(rep.status == 200);
	j = reply_json(&rep);
	/* Consecutive text blocks share one message item, a part each. */
	CHECK(json_len(json_get(j, "output")) == 1);
	CHECK(json_len(
		  json_get(json_at(json_get(j, "output"), 0), "content")) == 2);
	json_free(j);
	last = mock_last();
	CHECK(ends_with_assistant(last));
	json_free(last);
	reply_free(&rep);

	i = mock_count();
	request(h, "POST", "/v1/responses",
	    "{\"model\":\"gpt-pause\",\"input\":\"Hi\",\"stream\":true}", NULL,
	    &rep);
	CHECK(mock_count() == i + 2);
	events = sse_to_json(buf_str(&rep.body), rep.body.len);
	check_str(event_type(events, json_len(events) - 1),
	    "response.completed", "paused stream completes");
	json_free(events);
	reply_free(&rep);

	request(h, "POST", "/v1/responses",
	    "{\"model\":\"gpt-529\",\"input\":\"Hi\"}", NULL, &rep);
	CHECK(rep.status == 503);
	j = reply_json(&rep);
	check_str(json_get_str(json_get(j, "error"), "type"), "server_error",
	    "529 type");
	json_free(j);
	reply_free(&rep);

	request(h, "POST", "/v1/responses",
	    "{\"model\":\"gpt-basic\",\"input\":\"x\",\"background\":true}",
	    NULL, &rep);
	CHECK(rep.status == 400);
	reply_free(&rep);
	buf_free(&path);
	buf_free(&body);
	free(id);
}

/* Sends raw bytes on a new connection and returns what comes back. */
static void
raw_exchange(const char *text, struct buf *out)
{
	struct sockaddr_in sa;
	char chunk[4096];
	ssize_t n;
	int fd;

	if (!CHECK((fd = socket(AF_INET, SOCK_STREAM, 0)) >= 0))
		return;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)bridge_port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (!CHECK(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)) {
		close(fd);
		return;
	}
	CHECK(send(fd, text, strlen(text), 0) == (ssize_t)strlen(text));
	shutdown(fd, SHUT_WR);
	while ((n = recv(fd, chunk, sizeof(chunk), 0)) > 0)
		buf_add(out, chunk, (size_t)n);
	close(fd);
}

static size_t
count(const char *hay, const char *needle)
{
	size_t n = 0;

	while ((hay = strstr(hay, needle)) != NULL) {
		n++;
		hay++;
	}
	return n;
}

static void
test_http(void)
{
	struct buf out = BUF_INIT;

	/* Chunked request body and two pipelined requests. */
	raw_exchange("POST /v1/responses HTTP/1.1\r\nHost: t\r\n"
		     "Transfer-Encoding: chunked\r\n\r\n"
		     "10\r\n{\"model\":\"gpt-ba\r\n"
		     "17\r\nsic\",\"input\":\"chunked\"}\r\n0\r\n\r\n"
		     "GET /health HTTP/1.1\r\nHost: t\r\n"
		     "Connection: close\r\n\r\n",
	    &out);
	CHECK(count(buf_str(&out), "HTTP/1.1 200 OK") == 2);
	buf_reset(&out);
	raw_exchange("NONSENSE\r\n\r\n", &out);
	CHECK(str_has_prefix(buf_str(&out), "HTTP/1.1 400"));
	buf_reset(&out);
	raw_exchange("GET /health HTTP/2.0\r\n\r\n", &out);
	CHECK(str_has_prefix(buf_str(&out), "HTTP/1.1 505"));
	buf_reset(&out);
	raw_exchange("POST /v1/messages HTTP/1.1\r\nContent-Length: 999999999"
		     "\r\n\r\n",
	    &out);
	CHECK(str_has_prefix(buf_str(&out), "HTTP/1.1 413"));
	buf_reset(&out);
	raw_exchange("GET /nowhere HTTP/1.0\r\n\r\n", &out);
	CHECK(str_has_prefix(buf_str(&out), "HTTP/1.1 404"));
	CHECK(strstr(buf_str(&out), "Connection: close") != NULL);
	buf_free(&out);
}

/*
 * A backend silent past the ping interval: the bridge commits the
 * stream and keeps it alive, and a later error goes into the stream.
 */
static void
test_keepalive(CURL *h)
{
	struct json *events;
	struct reply rep;
	long long seq, prev;
	size_t i;

	request(h, "POST", "/v1/messages",
	    "{\"model\":\"claude-slow-429\",\"max_tokens\":10,\"stream\":"
	    "true,\"messages\":[{\"role\":\"user\",\"content\":\"x\"}]}",
	    NULL, &rep);
	CHECK(rep.status == 200);
	events = sse_to_json(buf_str(&rep.body), rep.body.len);
	check_str(json_get_str(json_at(events, 0), "event"), "comment",
	    "keep-alive before the first byte");
	check_str(json_get_str(json_at(events, json_len(events) - 1), "event"),
	    "error", "in-stream error");
	check_str(json_get_str(json_get(json_get(json_at(events,
						     json_len(events) - 1),
					    "data"),
				   "error"),
		      "type"),
	    "rate_limit_error", "mapped error type");
	json_free(events);
	reply_free(&rep);

	request(h, "POST", "/v1/responses",
	    "{\"model\":\"gpt-slow\",\"input\":\"x\",\"stream\":true}", NULL,
	    &rep);
	CHECK(rep.status == 200);
	events = sse_to_json(buf_str(&rep.body), rep.body.len);
	check_str(json_get_str(json_at(events, 0), "event"), "comment",
	    "responses keep-alive");
	check_str(json_get_str(json_at(events, json_len(events) - 1), "event"),
	    "response.completed", "slow stream completes");
	prev = -1;
	for (i = 0; i < json_len(events); i++) {
		if (json_is_str(json_get(json_at(events, i), "event"),
			"comment"))
			continue;
		json_get_int(json_get(json_at(events, i), "data"),
		    "sequence_number", &seq);
		CHECK(seq == prev + 1);
		prev = seq;
	}
	json_free(events);
	reply_free(&rep);
}

static void
test_client_keys(CURL *h, struct config *cfg)
{
	struct reply rep;
	char secret[] = "secret";
	char *keys[1];

	keys[0] = secret;
	cfg->client_keys = keys;
	cfg->nclient_keys = 1;
	request(h, "POST", "/v1/messages", "{}", NULL, &rep);
	CHECK(rep.status == 401);
	reply_free(&rep);
	request(h, "POST", "/v1/responses",
	    "{\"model\":\"gpt-basic\",\"input\":\"x\"}",
	    "Authorization: Bearer secret", &rep);
	CHECK(rep.status == 200);
	reply_free(&rep);
	request(h, "POST", "/v1/messages",
	    "{\"model\":\"claude-basic\",\"max_tokens\":9,\"messages\":"
	    "[{\"role\":\"user\",\"content\":\"x\"}]}",
	    "x-api-key: secret", &rep);
	CHECK(rep.status == 200);
	reply_free(&rep);
	cfg->client_keys = NULL;
	cfg->nclient_keys = 0;
}

static int
start(struct http_server *s, http_handler_fn *fn, void *arg, pthread_t *tid)
{
	char err[256];

	if (http_server_init(s, fn, arg, (size_t)1024 * 1024) == -1 ||
	    http_server_listen(s, "127.0.0.1", "0", err, sizeof(err)) == -1) {
		fprintf(stderr, "listen: %s\n", err);
		return -1;
	}
	s->thread_exit = upstream_thread_cleanup;
	pthread_create(tid, NULL, server_main, s);
	return s->port;
}

int
main(void)
{
	struct http_server mock_srv, bridge;
	pthread_t mock_tid, bridge_tid;
	struct config cfg;
	struct json *conf;
	struct buf text = BUF_INIT;
	struct app app;
	char err[256];
	int mock_port;
	CURL *h;

	log_set_level(LOG_LEVEL_ERROR);
	if (upstream_global_init() == -1)
		return 1;
	pthread_mutex_init(&mock.lock, NULL);
	mock.bodies = json_new_array();
	if ((mock_port = start(&mock_srv, mock_handle, NULL, &mock_tid)) < 0)
		return 1;
	buf_addf(&text,
	    "{\"pause_turn_limit\":3,\"ping_interval_seconds\":1,"
	    "\"backends\":{"
	    "\"mr\":{\"protocol\":\"responses\",\"base_url\":"
	    "\"http://127.0.0.1:%d/v1\"},"
	    "\"mm\":{\"protocol\":\"messages\",\"base_url\":"
	    "\"http://127.0.0.1:%d/v1\",\"api_key\":\"k\"}},"
	    "\"routes\":[{\"api\":\"messages\",\"model\":\"claude-*\","
	    "\"backend\":\"mr\"},{\"api\":\"responses\",\"model\":\"*\","
	    "\"backend\":\"mm\"}]}",
	    mock_port, mock_port);
	conf = json_parse(buf_str(&text), text.len, NULL, 0);
	config_init(&cfg);
	if (!CHECK(config_from_json(&cfg, conf, NULL, err, sizeof(err)) == 0))
		fprintf(stderr, "  %s\n", err);
	json_free(conf);
	buf_free(&text);
	app.cfg = &cfg;
	app.store = store_new(NULL, 3600, 100);
	if ((bridge_port = start(&bridge, app_handle, &app, &bridge_tid)) < 0)
		return 1;
	h = curl_easy_init();
	test_messages(h);
	test_responses(h);
	test_keepalive(h);
	test_client_keys(h, &cfg);
	curl_easy_cleanup(h);
	test_http();
	http_server_shutdown(&bridge);
	pthread_join(bridge_tid, NULL);
	http_server_stop(&bridge);
	http_server_shutdown(&mock_srv);
	pthread_join(mock_tid, NULL);
	http_server_stop(&mock_srv);
	http_server_destroy(&bridge);
	http_server_destroy(&mock_srv);
	store_free(app.store);
	config_free(&cfg);
	json_free(mock.bodies);
	pthread_mutex_destroy(&mock.lock);
	upstream_global_cleanup();
	return check_finish("server_test");
}
