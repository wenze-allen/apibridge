/*
 * Backend HTTP client over libcurl. Each thread keeps its own easy
 * handle, so a client connection that makes many requests reuses its
 * backend connection; DNS results and TLS sessions are shared by all
 * threads.
 *
 * The data passed to libcurl's write callback is not NUL-terminated,
 * can be any length, and does not line up with events, so a streaming
 * caller must buffer, as the SSE parser does.
 */
#ifndef UPSTREAM_H
#define UPSTREAM_H

#include <stdbool.h>
#include <stddef.h>

#include "buf.h"
#include "config.h"

/* A nonzero return aborts the transfer. */
typedef int upstream_data_fn(void *arg, const char *data, size_t len);
/* Called about once a second while the transfer runs. */
typedef int upstream_tick_fn(void *arg);

struct upstream_request {
	const struct backend *backend;
	const char *path; /* appended to the backend base_url */
	const char *body;
	size_t body_len;
	const char *client_key;	   /* used when the backend has no key */
	/* Used when the backend sets none; only passthrough sets it. */
	const char *anthropic_beta;
	upstream_data_fn *on_data; /* receives 2xx bodies when stream */
	upstream_tick_fn *on_tick;
	void *arg;
	bool stream;
};

struct upstream_response {
	struct buf body; /* whole body, unless it was streamed */
	char error[256]; /* transport error, when status is 0 */
	long status;
	bool aborted;
};

int upstream_global_init(void);
void upstream_global_cleanup(void);
/* Releases the calling thread's handle and its connections. */
void upstream_thread_cleanup(void);
void upstream_post(const struct upstream_request *req,
    struct upstream_response *resp);
void upstream_response_free(struct upstream_response *resp);

#endif
