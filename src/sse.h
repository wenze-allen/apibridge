/*
 * Server-sent events, as specified by the WHATWG HTML standard. The
 * parser takes network reads of any size, which need not line up with
 * events, and dispatches each complete event to a callback.
 */
#ifndef SSE_H
#define SSE_H

#include <stdbool.h>
#include <stddef.h>

#include "buf.h"
#include "json.h"

/*
 * Receives one event. type is "message" when the event has no event
 * field. A nonzero return stops the parser, and sse_feed() returns it.
 */
typedef int sse_event_fn(void *arg, const char *type, const char *data,
    size_t len);

struct sse_parser {
	struct buf line;
	struct buf data;
	struct buf type;
	sse_event_fn *fn;
	void *arg;
	bool seen_first_line;
	bool after_cr;
	bool has_data;
};

void sse_init(struct sse_parser *p, sse_event_fn *fn, void *arg);
int sse_feed(struct sse_parser *p, const char *bytes, size_t len);
void sse_free(struct sse_parser *p);

/* Appends one event with an event field and a JSON data field. */
void sse_write(struct buf *out, const char *type, const struct json *data);
/* Appends a comment line, which keeps a connection alive. */
void sse_write_comment(struct buf *out, const char *text);

#endif
