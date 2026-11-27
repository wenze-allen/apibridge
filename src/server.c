#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "log.h"
#include "messages.h"
#include "responses.h"
#include "server.h"
#include "upstream.h"
#include "util.h"

#define RESPONSES_PREFIX "/v1/responses/"

char *
client_credential(const struct http_request *r)
{
	const char *v;

	if ((v = http_header(r, "x-api-key")) != NULL && v[0] != '\0')
		return xstrdup(v);
	v = http_header(r, "authorization");
	if (v != NULL && strncasecmp(v, "Bearer ", 7) == 0) {
		v += 7;
		while (*v == ' ')
			v++;
		if (*v != '\0')
			return xstrdup(v);
	}
	return NULL;
}

static bool
client_allowed(const struct config *cfg, const struct http_request *r)
{
	char *key;
	size_t i;
	bool ok;

	if (cfg->nclient_keys == 0)
		return true;
	if ((key = client_credential(r)) == NULL)
		return false;
	ok = false;
	for (i = 0; i < cfg->nclient_keys; i++) {
		if (strcmp(cfg->client_keys[i], key) == 0)
			ok = true;
	}
	free(key);
	return ok;
}

static void
not_found(struct http_conn *c, const struct http_request *r)
{
	struct json *e;

	if (str_has_prefix(r->path, "/v1/messages"))
		e = messages_error("not_found_error", "no such endpoint");
	else
		e = responses_error("invalid_request_error", "no such endpoint",
		    NULL, NULL);
	http_respond_json(c, 404, NULL, e);
	json_free(e);
}

void
app_handle(void *arg, struct http_conn *c, const struct http_request *r)
{
	struct app *app = arg;
	struct json *e;
	long long start;
	const char *id;

	start = mono_ms();
	if (strcmp(r->path, "/health") == 0 || strcmp(r->path, "/") == 0) {
		http_respond(c, 200, "application/json", NULL,
		    "{\"status\":\"ok\"}", 15);
		return;
	}
	if (!client_allowed(app->cfg, r)) {
		if (str_has_prefix(r->path, "/v1/messages"))
			e = messages_error("authentication_error",
			    "invalid x-api-key");
		else
			e = responses_error("invalid_request_error",
			    "Incorrect API key provided", NULL,
			    "invalid_api_key");
		http_respond_json(c, 401, NULL, e);
		json_free(e);
		return;
	}
	if (strcmp(r->method, "POST") == 0 &&
	    strcmp(r->path, "/v1/messages") == 0)
		messages_handle(app, c, r);
	else if (strcmp(r->method, "POST") == 0 &&
	    strcmp(r->path, "/v1/messages/count_tokens") == 0)
		messages_handle_count_tokens(app, c, r);
	else if (strcmp(r->method, "POST") == 0 &&
	    strcmp(r->path, "/v1/responses") == 0)
		responses_handle(app, c, r);
	else if (str_has_prefix(r->path, RESPONSES_PREFIX) &&
	    strchr(id = r->path + strlen(RESPONSES_PREFIX), '/') == NULL &&
	    strcmp(r->method, "GET") == 0)
		responses_handle_get(app, c, id);
	else if (str_has_prefix(r->path, RESPONSES_PREFIX) &&
	    strchr(id = r->path + strlen(RESPONSES_PREFIX), '/') == NULL &&
	    strcmp(r->method, "DELETE") == 0)
		responses_handle_delete(app, c, id);
	else
		not_found(c, r);
	log_info("%s %s -> %s in %lld ms", r->method, r->path,
	    c->broken ? "client gone" : "done", mono_ms() - start);
}

struct passthrough_state {
	struct http_conn *c;
	bool started;
};

static int
passthrough_data(void *arg, const char *data, size_t len)
{
	struct passthrough_state *ps = arg;

	if (!ps->started) {
		ps->started = true;
		if (http_stream_begin(ps->c, 200, "text/event-stream", NULL) ==
		    -1)
			return 1;
	}
	return http_stream_write(ps->c, data, len) == -1 ? 1 : 0;
}

void
passthrough(struct app *app, struct http_conn *c, const struct http_request *r,
    const struct route *route, const char *path, struct json *body)
{
	struct upstream_request req;
	struct upstream_response resp;
	struct passthrough_state ps;
	struct buf text = BUF_INIT;
	char *key;

	(void)app;
	if (route->target != NULL)
		json_set_str(body, "model", route->target);
	json_dump(body, &text);
	key = client_credential(r);
	memset(&req, 0, sizeof(req));
	req.backend = route->backend;
	req.path = path;
	req.body = buf_str(&text);
	req.body_len = text.len;
	req.client_key = key;
	/* The same API on both sides: the client's betas still apply. */
	req.anthropic_beta = http_header(r, "anthropic-beta");
	req.stream = json_get_bool(body, "stream", false);
	req.on_data = passthrough_data;
	ps.c = c;
	ps.started = false;
	req.arg = &ps;
	upstream_post(&req, &resp);
	if (ps.started) {
		http_stream_end(c);
	} else if (resp.status == 0) {
		struct json *e = route->api == API_MESSAGES ?
		    messages_error("api_error", resp.error) :
		    responses_error("server_error", resp.error, NULL, NULL);

		http_respond_json(c, 502, NULL, e);
		json_free(e);
	} else {
		http_respond(c, (int)resp.status, "application/json", NULL,
		    buf_str(&resp.body), resp.body.len);
	}
	upstream_response_free(&resp);
	buf_free(&text);
	free(key);
}
