/*
 * Direction 2: an OpenAI Responses client in front of an Anthropic
 * Messages backend. On top of format conversion this direction
 * implements Responses' server-side state (previous_response_id) with
 * a local store, and keeps the prefix sent to Anthropic identical in
 * content and order every turn.
 *
 * The conversion functions are pure; store lookups come in through
 * struct responses_opts.
 */
#ifndef RESPONSES_H
#define RESPONSES_H

#include <stdbool.h>
#include <stddef.h>

#include "buf.h"
#include "config.h"
#include "degrade.h"
#include "json.h"
#include "tool_names.h"

/* Client-executed Responses tools that become synthesized custom tools. */
enum tool_kind {
	TOOL_FUNCTION,
	TOOL_CUSTOM,
	TOOL_LOCAL_SHELL,
	TOOL_SHELL,
	TOOL_APPLY_PATCH,
};

struct tool_kind_entry {
	char *backend_name;
	char *client_name; /* the name inside its namespace */
	char *namespace;   /* NULL for a tool outside a namespace */
	enum tool_kind kind;
};

/* What the response path and the store need to know about the request. */
struct responses_ctx {
	struct tool_names names;
	struct tool_kind_entry *kinds;
	size_t nkinds;
	char *client_model;
	char *response_id;
	struct json *echo;	   /* request settings echoed in the Response */
	struct json *input_items;  /* this turn's input as an item array */
	struct json *system_items; /* leading system text, for the store */
	struct json *allowed_tools; /* backend names, or NULL for all */
	long long created_at;
	bool summarized;
	bool stream;
	bool store;
};

void responses_ctx_free(struct responses_ctx *ctx);
enum tool_kind responses_tool_kind(const struct responses_ctx *ctx,
    const char *backend_name);
/* False when tool_choice.allowed_tools excludes the backend name. */
bool responses_tool_allowed(const struct responses_ctx *ctx,
    const char *backend_name);
/* The declared tool behind a backend name, or NULL. */
const struct tool_kind_entry *
responses_tool_entry(const struct responses_ctx *ctx, const char *backend_name);

/* Returns a copy of the stored item with this id, or NULL. */
typedef struct json *responses_item_lookup_fn(void *arg, const char *id);

struct responses_opts {
	/* From previous_response_id; NULL when there is none. */
	const struct json *history_messages;
	const struct json *history_system;
	responses_item_lookup_fn *lookup;
	void *lookup_arg;
	bool reject_forced_tool;
};

/*
 * Converts a Responses request into a Messages request for
 * backend_model. Returns NULL when the request is rejected; d then
 * holds the reason.
 */
struct json *responses_convert_request(const struct json *req,
    const char *backend_model, const struct model_caps *caps,
    const struct responses_opts *opts, struct responses_ctx *ctx,
    struct degrade *d);

/* OpenAI error bodies. */
struct json *responses_error(const char *type, const char *message,
    const char *param, const char *code);
/*
 * Converts an Anthropic error body from the backend. *status_out gets
 * the status for the client: 529 becomes 503 so OpenAI clients retry.
 */
struct json *responses_error_from_backend(long status, const char *body,
    size_t len, int *status_out);

/*
 * Stream adapter: Anthropic message events in, response.* events out.
 * It emits and accumulates at the same time, because .done events
 * carry full content and response.completed carries the whole
 * Response.
 */
struct responses_stream;

enum responses_stream_state {
	RESPONSES_STREAM_RUNNING,
	RESPONSES_STREAM_PAUSED, /* message_stop after pause_turn */
	RESPONSES_STREAM_DONE,
};

struct responses_stream *responses_stream_new(struct responses_ctx *ctx,
    struct degrade *d);
void responses_stream_feed(struct responses_stream *s, const struct json *ev,
    struct buf *out);
enum responses_stream_state responses_stream_state(
    const struct responses_stream *s);
/* Continues after a pause: the next message_start is not re-announced. */
void responses_stream_resume(struct responses_stream *s);
/* Ends a paused response as incomplete when the turn limit is reached. */
void responses_stream_end_paused(struct responses_stream *s, struct buf *out);
/* Ends the stream at EOF; fails it if no message_stop came. */
void responses_stream_finish(struct responses_stream *s, struct buf *out);
void responses_stream_fail(struct responses_stream *s, const char *code,
    const char *message, struct buf *out);
const struct json *responses_stream_response(const struct responses_stream *s);
/* The assistant message rebuilt from the events, in Anthropic form. */
const struct json *responses_stream_message(const struct responses_stream *s);
void responses_stream_free(struct responses_stream *s);
void responses_stream_keepalive(struct buf *out);

/* Converts a complete Message into a Response. */
struct json *responses_convert_message(const struct json *msg,
    struct responses_ctx *ctx, struct degrade *d);

#endif
