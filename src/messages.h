/*
 * Direction 1: an Anthropic Messages client in front of an OpenAI
 * Responses backend. The client sends the whole history each turn, so
 * every backend call is stateless (store: false) and reasoning state
 * travels inside thinking block signatures.
 *
 * The functions here are pure: they take and return JSON and never
 * perform I/O.
 */
#ifndef MESSAGES_H
#define MESSAGES_H

#include <stdbool.h>
#include <stddef.h>

#include "buf.h"
#include "config.h"
#include "degrade.h"
#include "json.h"

/* What the response path needs to know about the request. */
struct messages_ctx {
	char *client_model;
	char **stop_seqs;
	size_t nstop;
	bool stream;
	bool thinking_omitted;
	bool thinking_off; /* the client did not enable thinking */
	/*
	 * Commentary messages become thinking blocks. Without
	 * phase_at_start, message text is held until the item ends,
	 * because only then is its phase final.
	 */
	bool commentary_as_thinking;
	bool phase_at_start;
	bool count_only; /* count_tokens: max_tokens is optional */
};

void messages_ctx_free(struct messages_ctx *ctx);

/*
 * Converts a Messages request into a Responses request for
 * backend_model. Returns NULL when the request is rejected; d then
 * holds the reason.
 */
struct json *messages_convert_request(const struct json *req,
    const char *backend_model, const struct model_caps *caps,
    struct messages_ctx *ctx, struct degrade *d);
/* Removes every reasoning item from a converted request. */
size_t messages_strip_reasoning(struct json *converted);

/*
 * Converts a Responses Response into a Message. A failed response
 * becomes an Anthropic error object, and *status is set to the HTTP
 * status to return; otherwise *status is 200.
 */
struct json *messages_convert_response(const struct json *resp,
    const struct messages_ctx *ctx, struct degrade *d, int *status);

/*
 * The signature of a thinking block that shows a commentary message:
 * a carrier of the text, so the next turn can restore the message.
 */
char *messages_commentary_signature(const char *text, size_t len);

/* Anthropic error bodies. */
struct json *messages_error(const char *type, const char *message);
const char *messages_error_type_for_status(long status);
/* Maps a Responses error code to an Anthropic error type and status. */
const char *messages_error_type_for_code(const char *code, int *status);
/* Converts an OpenAI error body from the backend into an Anthropic one. */
struct json *messages_error_from_backend(long status, const char *body,
    size_t len);

/*
 * Stream adapter: turns response.* events into Anthropic message
 * events. feed() takes one parsed event and appends SSE text to out.
 */
struct messages_stream;

struct messages_stream *messages_stream_new(const struct messages_ctx *ctx,
    struct degrade *d);
void messages_stream_feed(struct messages_stream *s, const struct json *ev,
    struct buf *out);
/* Ends the stream with an Anthropic error event of the given type. */
void messages_stream_fail(struct messages_stream *s, const char *type,
    const char *message, struct buf *out);
/* Ends the stream at EOF; emits an error if no terminal event came. */
void messages_stream_finish(struct messages_stream *s, struct buf *out);
bool messages_stream_done(const struct messages_stream *s);
/* The usage of the backend's terminal event, or NULL. */
const struct json *messages_stream_backend_usage(
    const struct messages_stream *s);
void messages_stream_free(struct messages_stream *s);
void messages_stream_ping(struct buf *out);

#endif
