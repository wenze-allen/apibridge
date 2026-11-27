/*
 * Request routing and the endpoint handlers. The handlers own the I/O
 * that the conversion modules leave out: they read requests, call the
 * backend, feed the stream adapters, and write responses.
 */
#ifndef SERVER_H
#define SERVER_H

#include "config.h"
#include "http.h"
#include "json.h"
#include "response_store.h"

struct app {
	const struct config *cfg;
	struct response_store *store;
};

/* The http_handler_fn for the whole bridge. */
void app_handle(void *arg, struct http_conn *c, const struct http_request *r);

/* The client's credential from x-api-key or Authorization: Bearer. */
char *client_credential(const struct http_request *r);

/*
 * Forwards a request unchanged except for the model name when the
 * client and the backend speak the same API.
 */
void passthrough(struct app *app, struct http_conn *c,
    const struct http_request *r, const struct route *route, const char *path,
    struct json *body);

void messages_handle(struct app *app, struct http_conn *c,
    const struct http_request *r);
void messages_handle_count_tokens(struct app *app, struct http_conn *c,
    const struct http_request *r);
void responses_handle(struct app *app, struct http_conn *c,
    const struct http_request *r);
void responses_handle_get(struct app *app, struct http_conn *c, const char *id);
void responses_handle_delete(struct app *app, struct http_conn *c,
    const char *id);

#endif
