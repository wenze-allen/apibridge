/*
 * HTTP/1.1 server (RFC 9112) on POSIX sockets, one thread per
 * connection. Requests may carry a Content-Length or a chunked body;
 * connections are kept alive. A streaming response uses chunked
 * transfer coding, or a close-delimited body for HTTP/1.0 clients.
 */
#ifndef HTTP_H
#define HTTP_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

#include "buf.h"
#include "json.h"

struct http_header {
	char *name;
	char *value;
};

struct http_request {
	char *method;
	char *path;
	char *query;
	struct http_header *headers;
	size_t nheaders;
	char *body;
	size_t body_len;
	int minor_version;
	bool keep_alive;
};

struct http_conn {
	struct buf in;
	size_t max_body;
	int fd;
	bool responded;
	bool streaming;
	bool chunked;
	bool broken; /* a write failed; the peer is gone */
	bool close;
};

typedef void http_handler_fn(void *arg, struct http_conn *c,
    const struct http_request *r);

struct http_server {
	pthread_mutex_t lock;
	pthread_cond_t idle;
	http_handler_fn *handler;
	void *arg;
	/* Runs in each connection thread before it counts as finished. */
	void (*thread_exit)(void);
	size_t max_body;
	int fd;
	int port;
	int active;
	bool stopping;
};

/* Case-insensitive header lookup; NULL when absent. */
const char *http_header(const struct http_request *r, const char *name);

/* extra_headers holds complete "Name: value\r\n" lines, or is NULL. */
int http_respond(struct http_conn *c, int status, const char *content_type,
    const char *extra_headers, const char *body, size_t len);
int http_respond_json(struct http_conn *c, int status,
    const char *extra_headers, const struct json *body);
int http_stream_begin(struct http_conn *c, int status, const char *content_type,
    const char *extra_headers);
int http_stream_write(struct http_conn *c, const char *data, size_t len);
int http_stream_end(struct http_conn *c);

int http_server_init(struct http_server *s, http_handler_fn *handler, void *arg,
    size_t max_body);
int http_server_listen(struct http_server *s, const char *host,
    const char *port, char *err, size_t errlen);
/* Accepts connections until http_server_stop() is called. */
void http_server_run(struct http_server *s);
/* Asks http_server_run() to return; does not wait. */
void http_server_shutdown(struct http_server *s);
/* Stops accepting and waits for open connections to finish. */
void http_server_stop(struct http_server *s);
void http_server_destroy(struct http_server *s);

#endif
