/*
 * Direction 2 stream adapter: Anthropic message events in, response.*
 * events out, each numbered by sequence_number from 0.
 *
 * The adapter accumulates three things while it emits: the output
 * items, for the final response.completed; the usage; and the
 * assistant message in Anthropic form, which the store keeps so the
 * next turn sends the same blocks, and which a pause_turn continuation
 * sends back.
 *
 * A message item's phase depends on what follows it: text followed by
 * a tool call in the same turn is commentary, the last text is the
 * final answer. The adapter therefore holds a message item's
 * output_item.done until a tool call starts or message_delta arrives.
 */
#include <stdlib.h>
#include <string.h>

#include "carrier.h"
#include "log.h"
#include "responses.h"
#include "sse.h"
#include "usage.h"
#include "util.h"

enum block_kind {
	BLOCK_IGNORED,
	BLOCK_THINKING,
	BLOCK_REDACTED,
	BLOCK_TEXT,
	BLOCK_TOOL,
	BLOCK_SERVER_TOOL,
	BLOCK_SEARCH_RESULT,
};

struct block {
	struct buf text; /* thinking, text, or tool input JSON */
	struct buf sig;
	struct json *citations;
	struct json *raw; /* the content_block_start block */
	char *item_id;
	long long index;
	long long output_index;
	long long content_index;
	enum block_kind kind;
	enum tool_kind tool;
	bool summary_open;
};

struct search_call {
	char *tool_use_id;
	long long output_index;
};

struct responses_stream {
	struct responses_ctx *ctx;
	struct degrade *d;
	struct json *response;
	struct json *message;
	struct json *usage;	  /* this backend call */
	struct json *usage_total; /* every call so far */
	struct block **blocks;
	size_t nblocks;
	size_t capblocks;
	long long *held; /* message items awaiting output_item.done */
	size_t nheld;
	size_t capheld;
	struct search_call *searches;
	size_t nsearches;
	char *stop_reason;
	long long seq;
	long long msg_item; /* message item taking new parts, or -1 */
	enum responses_stream_state state;
	bool created;
};

static void
free_blocks(struct responses_stream *s)
{
	size_t i;

	for (i = 0; i < s->nblocks; i++) {
		struct block *b = s->blocks[i];

		buf_free(&b->text);
		buf_free(&b->sig);
		json_free(b->citations);
		json_free(b->raw);
		free(b->item_id);
		free(b);
	}
	s->nblocks = 0;
}

static struct json *
or_default(const struct json *echo, const char *key, struct json *def)
{
	const struct json *v;

	v = json_get(echo, key);
	if (json_is_none(v))
		return def;
	json_free(def);
	return json_dup(v);
}

static struct json *
new_skeleton(const struct responses_ctx *ctx)
{
	const struct json *echo = ctx->echo;
	struct json *r, *v;

	r = json_new_object();
	json_set_str(r, "id", ctx->response_id);
	json_set_str(r, "object", "response");
	json_set_int(r, "created_at", ctx->created_at);
	json_set_str(r, "status", "in_progress");
	json_set_bool(r, "background", false);
	json_set(r, "error", json_new_null());
	json_set(r, "incomplete_details", json_new_null());
	json_set(r, "instructions",
	    or_default(echo, "instructions", json_new_null()));
	json_set(r, "max_output_tokens",
	    or_default(echo, "max_output_tokens", json_new_null()));
	json_set(r, "max_tool_calls",
	    or_default(echo, "max_tool_calls", json_new_null()));
	json_set_str(r, "model", ctx->client_model);
	json_set(r, "output", json_new_array());
	json_set(r, "parallel_tool_calls",
	    or_default(echo, "parallel_tool_calls", json_new_bool(true)));
	json_set(r, "previous_response_id",
	    or_default(echo, "previous_response_id", json_new_null()));
	json_set(r, "prompt_cache_key",
	    or_default(echo, "prompt_cache_key", json_new_null()));
	v = json_new_object();
	json_set(v, "effort", json_new_null());
	json_set(v, "summary", json_new_null());
	json_set(r, "reasoning", or_default(echo, "reasoning", v));
	json_set(r, "safety_identifier",
	    or_default(echo, "safety_identifier", json_new_null()));
	json_set(r, "service_tier",
	    or_default(echo, "service_tier", json_new_str("default")));
	json_set(r, "store", or_default(echo, "store", json_new_bool(true)));
	json_set(r, "temperature",
	    or_default(echo, "temperature", json_new_int(1)));
	v = json_new_object();
	json_set_str(json_set(v, "format", json_new_object()), "type", "text");
	json_set(r, "text", or_default(echo, "text", v));
	json_set(r, "tool_choice",
	    or_default(echo, "tool_choice", json_new_str("auto")));
	json_set(r, "tools", or_default(echo, "tools", json_new_array()));
	json_set_int(r, "top_logprobs", 0);
	json_set(r, "top_p", or_default(echo, "top_p", json_new_int(1)));
	json_set(r, "truncation",
	    or_default(echo, "truncation", json_new_str("disabled")));
	json_set(r, "usage", json_new_null());
	json_set(r, "user", or_default(echo, "user", json_new_null()));
	json_set(r, "metadata",
	    or_default(echo, "metadata", json_new_object()));
	return r;
}

struct responses_stream *
responses_stream_new(struct responses_ctx *ctx, struct degrade *d)
{
	struct responses_stream *s;

	s = xcalloc(1, sizeof(*s));
	s->ctx = ctx;
	s->d = d;
	d->response_side = true;
	s->response = new_skeleton(ctx);
	s->message = json_new_object();
	json_set_str(s->message, "role", "assistant");
	json_set(s->message, "content", json_new_array());
	s->usage = json_new_object();
	s->usage_total = json_new_object();
	s->msg_item = -1;
	s->state = RESPONSES_STREAM_RUNNING;
	return s;
}

void
responses_stream_free(struct responses_stream *s)
{
	size_t i;

	if (s == NULL)
		return;
	free_blocks(s);
	free((void *)s->blocks);
	free(s->held);
	for (i = 0; i < s->nsearches; i++)
		free(s->searches[i].tool_use_id);
	free(s->searches);
	json_free(s->response);
	json_free(s->message);
	json_free(s->usage);
	json_free(s->usage_total);
	free(s->stop_reason);
	free(s);
}

enum responses_stream_state
responses_stream_state(const struct responses_stream *s)
{
	return s->state;
}

const struct json *
responses_stream_response(const struct responses_stream *s)
{
	return s->response;
}

const struct json *
responses_stream_message(const struct responses_stream *s)
{
	return s->message;
}

void
responses_stream_keepalive(struct buf *out)
{
	sse_write_comment(out, "keep-alive");
}

static struct json *
event_new(const char *type)
{
	struct json *ev;

	ev = json_new_object();
	json_set_str(ev, "type", type);
	return ev;
}

static void
emit(struct responses_stream *s, struct json *ev, struct buf *out)
{
	json_set_int(ev, "sequence_number", s->seq++);
	sse_write(out, json_get_str(ev, "type"), ev);
	json_free(ev);
}

static struct json *
output(struct responses_stream *s)
{
	return json_get(s->response, "output");
}

static struct json *
item_at(struct responses_stream *s, long long oi)
{
	return json_at(output(s), (size_t)oi);
}

static long long
push_item(struct responses_stream *s, struct json *item)
{
	json_push(output(s), item);
	return (long long)json_len(output(s)) - 1;
}

static void
emit_item_event(struct responses_stream *s, const char *type, long long oi,
    struct buf *out)
{
	struct json *ev;

	ev = event_new(type);
	json_set_int(ev, "output_index", oi);
	json_set(ev, "item", json_dup(item_at(s, oi)));
	emit(s, ev, out);
}

/* An event that names an item and its output index. */
static struct json *
item_ref_event(const char *type, const char *item_id, long long oi)
{
	struct json *ev;

	ev = event_new(type);
	json_set_str(ev, "item_id", item_id);
	json_set_int(ev, "output_index", oi);
	return ev;
}

static void
resolve_held(struct responses_stream *s, const char *phase, struct buf *out)
{
	struct json *item;
	size_t i;

	for (i = 0; i < s->nheld; i++) {
		item = item_at(s, s->held[i]);
		json_set_str(item, "status", "completed");
		json_set_str(item, "phase", phase);
		emit_item_event(s, "response.output_item.done", s->held[i],
		    out);
	}
	s->nheld = 0;
}

static void
hold(struct responses_stream *s, long long oi)
{
	if (s->nheld == s->capheld) {
		s->capheld = s->capheld == 0 ? 4 : s->capheld * 2;
		s->held = xrealloc(s->held, s->capheld * sizeof(*s->held));
	}
	s->held[s->nheld++] = oi;
}

static struct block *
find_block(struct responses_stream *s, const struct json *ev)
{
	long long index;
	size_t i;

	if (!json_get_int(ev, "index", &index))
		return NULL;
	for (i = 0; i < s->nblocks; i++) {
		if (s->blocks[i]->index == index)
			return s->blocks[i];
	}
	return NULL;
}

static struct block *
new_block(struct responses_stream *s, long long index, enum block_kind kind)
{
	struct block *b;

	if (s->nblocks == s->capblocks) {
		s->capblocks = s->capblocks == 0 ? 8 : s->capblocks * 2;
		s->blocks = (struct block **)xrealloc((void *)s->blocks,
		    s->capblocks * sizeof(*s->blocks));
	}
	b = xcalloc(1, sizeof(*b));
	b->index = index;
	b->kind = kind;
	b->output_index = -1;
	s->blocks[s->nblocks++] = b;
	return b;
}

static void
push_message_block(struct responses_stream *s, struct json *block)
{
	json_push(json_get(s->message, "content"), block);
}

/*
 * Anthropic blocks with no Responses counterpart (server tool calls and
 * their results, MCP blocks, citations) travel to the client inside a
 * reasoning item's encrypted_content. A client that resends its history
 * sends them back, and the request side restores them in place, so the
 * prefix sent to Anthropic matches what the model produced. part >= 0
 * names the text part, in the preceding message item, that citations
 * belong to.
 */
static void
emit_carrier(struct responses_stream *s, const char *key, struct json *value,
    long long part, struct buf *out)
{
	struct json *obj, *item;
	long long oi;
	char *enc, *id;

	obj = json_new_object();
	json_set(obj, key, value);
	if (part >= 0)
		json_set_int(obj, "part", part);
	enc = carrier_encode(obj);
	json_free(obj);
	id = id_new("rs_");
	item = json_new_object();
	json_set_str(item, "id", id);
	json_set_str(item, "type", "reasoning");
	json_set(item, "summary", json_new_array());
	oi = push_item(s, item);
	emit_item_event(s, "response.output_item.added", oi, out);
	json_set_str(item, "encrypted_content", enc);
	emit_item_event(s, "response.output_item.done", oi, out);
	free(enc);
	free(id);
}

static void
carry_block(struct responses_stream *s, const struct json *block,
    struct buf *out)
{
	struct json *blocks;

	blocks = json_new_array();
	json_push(blocks, json_dup(block));
	emit_carrier(s, "blocks", blocks, -1, out);
}

static void
open_summary(struct responses_stream *s, struct block *b, struct buf *out)
{
	struct json *ev, *part;

	if (b->summary_open)
		return;
	b->summary_open = true;
	ev = item_ref_event("response.reasoning_summary_part.added", b->item_id,
	    b->output_index);
	json_set_int(ev, "summary_index", 0);
	part = json_set(ev, "part", json_new_object());
	json_set_str(part, "type", "summary_text");
	json_set_str(part, "text", "");
	emit(s, ev, out);
}

static char *
carrier_with(const char *key, const char *value)
{
	struct json *obj;
	char *c;

	obj = json_new_object();
	json_set_str(obj, key, value);
	c = carrier_encode(obj);
	json_free(obj);
	return c;
}

static void
start_reasoning(struct responses_stream *s, struct block *b,
    const struct json *cb, struct buf *out)
{
	struct json *item;
	char *enc;

	s->msg_item = -1;
	b->item_id = id_new("rs_");
	item = json_new_object();
	json_set_str(item, "id", b->item_id);
	json_set_str(item, "type", "reasoning");
	json_set(item, "summary", json_new_array());
	b->output_index = push_item(s, item);
	if (b->kind == BLOCK_REDACTED) {
		const char *data = json_get_str(cb, "data");

		emit_item_event(s, "response.output_item.added",
		    b->output_index, out);
		enc = carrier_with("data", data != NULL ? data : "");
		json_set_str(item, "encrypted_content", enc);
		free(enc);
		emit_item_event(s, "response.output_item.done", b->output_index,
		    out);
		push_message_block(s, json_dup(cb));
		return;
	}
	emit_item_event(s, "response.output_item.added", b->output_index, out);
	if (s->ctx->summarized)
		open_summary(s, b, out);
}

static void
start_text(struct responses_stream *s, struct block *b, const struct json *cb,
    struct buf *out)
{
	struct json *item, *part, *ev;
	const struct json *cites;
	const char *id;

	if (s->msg_item < 0) {
		b->item_id = id_new("msg_");
		item = json_new_object();
		json_set_str(item, "id", b->item_id);
		json_set_str(item, "type", "message");
		json_set_str(item, "status", "in_progress");
		json_set(item, "content", json_new_array());
		json_set_str(item, "role", "assistant");
		s->msg_item = push_item(s, item);
		emit_item_event(s, "response.output_item.added", s->msg_item,
		    out);
		hold(s, s->msg_item);
	}
	item = item_at(s, s->msg_item);
	id = json_get_str(item, "id");
	if (b->item_id == NULL)
		b->item_id = xstrdup(id);
	b->output_index = s->msg_item;
	b->content_index = (long long)json_len(json_get(item, "content"));
	part = json_push(json_get(item, "content"), json_new_object());
	json_set_str(part, "type", "output_text");
	json_set(part, "annotations", json_new_array());
	json_set(part, "logprobs", json_new_array());
	json_set_str(part, "text", "");
	ev = item_ref_event("response.content_part.added", b->item_id,
	    b->output_index);
	json_set_int(ev, "content_index", b->content_index);
	json_set(ev, "part", json_dup(part));
	emit(s, ev, out);
	cites = json_get(cb, "citations");
	b->citations = json_is(cites, JSON_ARRAY) ? json_dup(cites) :
						    json_new_array();
}

/*
 * tool_choice.allowed_tools keeps the full tool list in the request, so
 * a call outside the allowed set is flagged here.
 */
static void
check_allowed(struct responses_stream *s, const char *backend_name)
{
	if (backend_name == NULL ||
	    responses_tool_allowed(s->ctx, backend_name))
		return;
	log_warn("the model called %s, which allowed_tools excludes",
	    backend_name);
	degrade_approx(s->d, "tool_choice.allowed_tools.violation",
	    "the model called a tool outside allowed_tools");
}

/* Sets the client's name, and namespace, for a backend tool name. */
static void
set_client_name(struct responses_stream *s, struct json *item,
    const char *backend_name)
{
	const struct tool_kind_entry *e;

	if (backend_name == NULL)
		backend_name = "";
	e = responses_tool_entry(s->ctx, backend_name);
	if (e != NULL && e->client_name != NULL) {
		json_set_str(item, "name", e->client_name);
		if (e->namespace != NULL)
			json_set_str(item, "namespace", e->namespace);
		return;
	}
	json_set_str(item, "name",
	    tool_names_client(&s->ctx->names, backend_name));
}

static void
start_tool(struct responses_stream *s, struct block *b, const struct json *cb,
    struct buf *out)
{
	const char *id, *name;
	struct json *item;

	/* A tool call follows the held text, so that text is commentary. */
	resolve_held(s, "commentary", out);
	s->msg_item = -1;
	id = json_get_str(cb, "id");
	name = json_get_str(cb, "name");
	check_allowed(s, name);
	b->tool = responses_tool_kind(s->ctx, name);
	b->raw = json_dup(cb);
	item = json_new_object();
	switch (b->tool) {
	case TOOL_FUNCTION:
		b->item_id = id_new("fc_");
		json_set_str(item, "id", b->item_id);
		json_set_str(item, "type", "function_call");
		json_set_str(item, "status", "in_progress");
		json_set_str(item, "arguments", "");
		json_set_str(item, "call_id", id != NULL ? id : "");
		set_client_name(s, item, name);
		b->output_index = push_item(s, item);
		emit_item_event(s, "response.output_item.added",
		    b->output_index, out);
		return;
	case TOOL_CUSTOM:
		b->item_id = id_new("ctc_");
		break;
	case TOOL_LOCAL_SHELL:
		b->item_id = id_new("lsh_");
		break;
	case TOOL_SHELL:
		b->item_id = id_new("sh_");
		break;
	case TOOL_APPLY_PATCH:
		b->item_id = id_new("apc_");
		break;
	}
	/* Synthesized tools are announced once their input is complete. */
	json_set_str(item, "id", b->item_id);
	b->output_index = push_item(s, item);
}

static void
start_server_tool(struct responses_stream *s, struct block *b,
    const struct json *cb, struct buf *out)
{
	struct json *item, *action;
	const char *id;

	resolve_held(s, "commentary", out);
	s->msg_item = -1;
	b->raw = json_dup(cb);
	check_allowed(s, json_get_str(cb, "name"));
	if (!json_is_str(json_get(cb, "name"), "web_search")) {
		b->kind = BLOCK_IGNORED;
		degrade_approx(s->d, "server_tool_use",
		    "only web search has a Responses item; the block travels "
		    "in a carrier reasoning item");
		return;
	}
	b->item_id = id_new("ws_");
	item = json_new_object();
	json_set_str(item, "id", b->item_id);
	json_set_str(item, "type", "web_search_call");
	json_set_str(item, "status", "in_progress");
	action = json_set(item, "action", json_new_object());
	json_set_str(action, "type", "search");
	b->output_index = push_item(s, item);
	id = json_get_str(cb, "id");
	s->searches = xrealloc(s->searches,
	    (s->nsearches + 1) * sizeof(*s->searches));
	s->searches[s->nsearches].tool_use_id = xstrdup(id != NULL ? id : "");
	s->searches[s->nsearches].output_index = b->output_index;
	s->nsearches++;
}

static void
start_search_result(struct responses_stream *s, const struct json *cb,
    struct buf *out)
{
	const struct json *content;
	struct json *item, *action, *sources, *src, *ev;
	const char *id, *item_id;
	long long oi;
	size_t i;

	push_message_block(s, json_dup(cb));
	id = json_get_str(cb, "tool_use_id");
	oi = -1;
	for (i = 0; i < s->nsearches; i++) {
		if (str_eq(s->searches[i].tool_use_id, id))
			oi = s->searches[i].output_index;
	}
	if (oi < 0) {
		carry_block(s, cb, out);
		return;
	}
	item = item_at(s, oi);
	item_id = json_get_str(item, "id");
	action = json_get(item, "action");
	sources = json_set(action, "sources", json_new_array());
	content = json_get(cb, "content");
	for (i = 0; i < json_len(content); i++) {
		const char *url = json_get_str(content->kids[i], "url");
		const char *title = json_get_str(content->kids[i], "title");

		if (url == NULL)
			continue;
		src = json_push(sources, json_new_object());
		json_set_str(src, "type", "url");
		json_set_str(src, "url", url);
		if (title != NULL)
			json_set_str(src, "title", title);
	}
	json_set_str(item, "status", "completed");
	ev = item_ref_event("response.web_search_call.completed", item_id, oi);
	emit(s, ev, out);
	emit_item_event(s, "response.output_item.done", oi, out);
	carry_block(s, cb, out);
}

static void
handle_block_start(struct responses_stream *s, const struct json *ev,
    struct buf *out)
{
	const struct json *cb;
	const char *type;
	struct block *b;
	long long index;

	if (!json_get_int(ev, "index", &index))
		return;
	cb = json_get(ev, "content_block");
	type = json_get_str(cb, "type");
	if (str_eq(type, "thinking")) {
		b = new_block(s, index, BLOCK_THINKING);
		start_reasoning(s, b, cb, out);
	} else if (str_eq(type, "redacted_thinking")) {
		b = new_block(s, index, BLOCK_REDACTED);
		start_reasoning(s, b, cb, out);
	} else if (str_eq(type, "text")) {
		b = new_block(s, index, BLOCK_TEXT);
		start_text(s, b, cb, out);
	} else if (str_eq(type, "tool_use")) {
		b = new_block(s, index, BLOCK_TOOL);
		start_tool(s, b, cb, out);
	} else if (str_eq(type, "server_tool_use")) {
		b = new_block(s, index, BLOCK_SERVER_TOOL);
		start_server_tool(s, b, cb, out);
	} else if (str_eq(type, "web_search_tool_result")) {
		new_block(s, index, BLOCK_SEARCH_RESULT);
		start_search_result(s, cb, out);
	} else {
		b = new_block(s, index, BLOCK_IGNORED);
		b->raw = json_dup(cb);
		degrade_approx(s->d, type != NULL ? type : "content_block",
		    "no Responses item; the block travels in a carrier "
		    "reasoning item");
	}
}

static void
handle_block_delta(struct responses_stream *s, const struct json *ev,
    struct buf *out)
{
	const struct json *delta;
	struct json *e;
	const char *type, *v;
	struct block *b;

	if ((b = find_block(s, ev)) == NULL)
		return;
	delta = json_get(ev, "delta");
	type = json_get_str(delta, "type");
	if (str_eq(type, "thinking_delta")) {
		v = json_get_str(delta, "thinking");
		if (v == NULL || v[0] == '\0' || b->kind != BLOCK_THINKING)
			return;
		open_summary(s, b, out);
		buf_adds(&b->text, v);
		e = item_ref_event("response.reasoning_summary_text.delta",
		    b->item_id, b->output_index);
		json_set_int(e, "summary_index", 0);
		json_set_str(e, "delta", v);
		emit(s, e, out);
	} else if (str_eq(type, "signature_delta")) {
		if ((v = json_get_str(delta, "signature")) != NULL)
			buf_adds(&b->sig, v);
	} else if (str_eq(type, "text_delta")) {
		v = json_get_str(delta, "text");
		if (v == NULL || v[0] == '\0' || b->kind != BLOCK_TEXT)
			return;
		buf_adds(&b->text, v);
		e = item_ref_event("response.output_text.delta", b->item_id,
		    b->output_index);
		json_set_int(e, "content_index", b->content_index);
		json_set_str(e, "delta", v);
		json_set(e, "logprobs", json_new_array());
		emit(s, e, out);
	} else if (str_eq(type, "citations_delta")) {
		if (b->citations != NULL && json_get(delta, "citation") != NULL)
			json_push(b->citations,
			    json_dup(json_get(delta, "citation")));
	} else if (str_eq(type, "input_json_delta")) {
		v = json_get_str(delta, "partial_json");
		if (v == NULL || v[0] == '\0')
			return;
		buf_adds(&b->text, v);
		if (b->kind == BLOCK_TOOL && b->tool == TOOL_FUNCTION) {
			e = item_ref_event(
			    "response.function_call_arguments.delta",
			    b->item_id, b->output_index);
			json_set_str(e, "delta", v);
			emit(s, e, out);
		}
	}
}

static void
stop_thinking(struct responses_stream *s, struct block *b, struct buf *out)
{
	struct json *item, *summary, *part, *e, *mb;
	char *enc;

	item = item_at(s, b->output_index);
	summary = json_set(item, "summary", json_new_array());
	if (b->text.len > 0) {
		part = json_push(summary, json_new_object());
		json_set_str(part, "type", "summary_text");
		json_set(part, "text",
		    json_new_strn(b->text.data, b->text.len));
	}
	enc = carrier_with("signature", buf_str(&b->sig));
	json_set_str(item, "encrypted_content", enc);
	free(enc);
	if (b->summary_open) {
		e = item_ref_event("response.reasoning_summary_text.done",
		    b->item_id, b->output_index);
		json_set_int(e, "summary_index", 0);
		json_set_str(e, "text", buf_str(&b->text));
		emit(s, e, out);
		e = item_ref_event("response.reasoning_summary_part.done",
		    b->item_id, b->output_index);
		json_set_int(e, "summary_index", 0);
		part = json_set(e, "part", json_new_object());
		json_set_str(part, "type", "summary_text");
		json_set_str(part, "text", buf_str(&b->text));
		emit(s, e, out);
	}
	emit_item_event(s, "response.output_item.done", b->output_index, out);
	mb = json_new_object();
	json_set_str(mb, "type", "thinking");
	json_set(mb, "thinking", json_new_strn(buf_str(&b->text), b->text.len));
	json_set_str(mb, "signature", buf_str(&b->sig));
	push_message_block(s, mb);
}

static void
stop_text(struct responses_stream *s, struct block *b, struct buf *out)
{
	struct json *item, *part, *annotations, *a, *e, *mb;
	size_t i, n, chars;

	item = item_at(s, b->output_index);
	part = json_at(json_get(item, "content"), (size_t)b->content_index);
	json_set(part, "text", json_new_strn(buf_str(&b->text), b->text.len));
	annotations = json_get(part, "annotations");
	chars = utf8_count(buf_str(&b->text), b->text.len);
	n = 0;
	for (i = 0; i < json_len(b->citations); i++) {
		const struct json *c = b->citations->kids[i];
		const char *url = json_get_str(c, "url");
		const char *title = json_get_str(c, "title");

		if (!json_is_str(json_get(c, "type"),
			"web_search_result_location") ||
		    url == NULL) {
			degrade_approx(s->d, "citations",
			    "only web search citations map to url_citation; all "
			    "of them travel in a carrier reasoning item");
			continue;
		}
		/* A citation covers its whole text block. */
		a = json_push(annotations, json_new_object());
		json_set_str(a, "type", "url_citation");
		json_set_int(a, "start_index", 0);
		json_set_int(a, "end_index", (long long)chars);
		json_set_str(a, "url", url);
		json_set_str(a, "title", title != NULL ? title : "");
		e = item_ref_event("response.output_text.annotation.added",
		    b->item_id, b->output_index);
		json_set_int(e, "content_index", b->content_index);
		json_set_int(e, "annotation_index", (long long)n++);
		json_set(e, "annotation", json_dup(a));
		emit(s, e, out);
	}
	e = item_ref_event("response.output_text.done", b->item_id,
	    b->output_index);
	json_set_int(e, "content_index", b->content_index);
	json_set_str(e, "text", buf_str(&b->text));
	json_set(e, "logprobs", json_new_array());
	emit(s, e, out);
	e = item_ref_event("response.content_part.done", b->item_id,
	    b->output_index);
	json_set_int(e, "content_index", b->content_index);
	json_set(e, "part", json_dup(part));
	emit(s, e, out);
	mb = json_new_object();
	json_set_str(mb, "type", "text");
	json_set(mb, "text", json_new_strn(buf_str(&b->text), b->text.len));
	if (json_len(b->citations) > 0) {
		json_set(mb, "citations", json_dup(b->citations));
		emit_carrier(s, "citations", json_dup(b->citations),
		    b->content_index, out);
	}
	push_message_block(s, mb);
}

static struct json *
parse_input(const struct block *b)
{
	struct json *v;

	if (b->text.len == 0)
		return json_new_object();
	v = json_parse(b->text.data, b->text.len, NULL, 0);
	if (!json_is(v, JSON_OBJECT)) {
		log_warn("tool input is not a JSON object; using {}");
		json_free(v);
		return json_new_object();
	}
	return v;
}

static void
copy_member(struct json *dst, const char *dkey, const struct json *src,
    const char *skey)
{
	const struct json *v;

	if (!json_is_none(v = json_get(src, skey)))
		json_set(dst, dkey, json_dup(v));
}

/* Builds the native call item; returns false for an invalid call. */
static bool
fill_synthesized(struct responses_stream *s, struct block *b, struct json *item,
    const struct json *input, const char *call_id)
{
	struct json *action, *cmds;
	const struct json *v;
	const char *op;

	json_set_str(item, "call_id", call_id);
	switch (b->tool) {
	case TOOL_CUSTOM:
		json_set_str(item, "type", "custom_tool_call");
		json_set_str(item, "status", "completed");
		set_client_name(s, item, json_get_str(b->raw, "name"));
		v = json_get(input, "input");
		if (json_is(v, JSON_STRING)) {
			json_set(item, "input", json_dup(v));
		} else {
			char *raw = json_dumps(input);

			json_set_str(item, "input", raw);
			free(raw);
		}
		break;
	case TOOL_LOCAL_SHELL:
		json_set_str(item, "type", "local_shell_call");
		json_set_str(item, "status", "completed");
		action = json_set(item, "action", json_new_object());
		json_set_str(action, "type", "exec");
		v = json_get(input, "command");
		if (json_is(v, JSON_STRING)) {
			cmds = json_set(action, "command", json_new_array());
			json_push(cmds, json_dup(v));
		} else {
			json_set(action, "command",
			    json_is(v, JSON_ARRAY) ? json_dup(v) :
						     json_new_array());
		}
		copy_member(action, "working_directory", input, "workdir");
		copy_member(action, "timeout_ms", input, "timeout_ms");
		json_set(action, "env",
		    json_is(json_get(input, "env"), JSON_OBJECT) ?
			json_dup(json_get(input, "env")) :
			json_new_object());
		break;
	case TOOL_SHELL:
		json_set_str(item, "type", "shell_call");
		json_set_str(item, "status", "completed");
		action = json_set(item, "action", json_new_object());
		v = json_get(input, "commands");
		json_set(action, "commands",
		    json_is(v, JSON_ARRAY) ? json_dup(v) : json_new_array());
		copy_member(action, "timeout_ms", input, "timeout_ms");
		copy_member(action, "max_output_length", input,
		    "max_output_length");
		break;
	case TOOL_APPLY_PATCH:
		json_set_str(item, "type", "apply_patch_call");
		json_set_str(item, "status", "completed");
		action = json_set(item, "operation", json_new_object());
		op = json_get_str(input, "type");
		copy_member(action, "type", input, "type");
		copy_member(action, "path", input, "path");
		copy_member(action, "diff", input, "diff");
		/* End validation, as CLIProxyAPI does for apply_patch. */
		if ((!str_eq(op, "create_file") && !str_eq(op, "update_file") &&
			!str_eq(op, "delete_file")) ||
		    json_get_str(input, "path") == NULL ||
		    (!str_eq(op, "delete_file") &&
			json_get_str(input, "diff") == NULL)) {
			log_warn("apply_patch call %s has an invalid operation",
			    call_id);
			degrade_approx(s->d, "apply_patch",
			    "the call's operation is invalid; it is marked "
			    "incomplete");
			return false;
		}
		break;
	case TOOL_FUNCTION:
		break;
	}
	return true;
}

static void
stop_tool(struct responses_stream *s, struct block *b, struct buf *out)
{
	struct json *item, *input, *mb, *e;
	const char *id, *name;
	bool valid;

	id = json_get_str(b->raw, "id");
	name = json_get_str(b->raw, "name");
	if (id == NULL)
		id = "";
	input = parse_input(b);
	item = item_at(s, b->output_index);
	if (b->tool == TOOL_FUNCTION) {
		/* Fine-grained streaming may leave partial JSON; pass it on. */
		const char *args = b->text.len > 0 ? b->text.data : "{}";

		json_set_str(item, "status", "completed");
		json_set_str(item, "arguments", args);
		e = item_ref_event("response.function_call_arguments.done",
		    b->item_id, b->output_index);
		json_set_str(e, "arguments", args);
		emit(s, e, out);
		emit_item_event(s, "response.output_item.done", b->output_index,
		    out);
	} else {
		valid = fill_synthesized(s, b, item, input, id);
		json_set_str(item, "status", "in_progress");
		emit_item_event(s, "response.output_item.added",
		    b->output_index, out);
		/* The client treats an incomplete call as failed. */
		json_set_str(item, "status",
		    valid ? "completed" : "incomplete");
		emit_item_event(s, "response.output_item.done", b->output_index,
		    out);
	}
	mb = json_new_object();
	json_set_str(mb, "type", "tool_use");
	json_set_str(mb, "id", id);
	json_set_str(mb, "name", name != NULL ? name : "");
	json_set(mb, "input", input);
	push_message_block(s, mb);
}

static void
stop_server_tool(struct responses_stream *s, struct block *b, struct buf *out)
{
	struct json *input, *item, *mb;
	const char *query;

	input = parse_input(b);
	mb = json_dup(b->raw);
	json_set(mb, "input", input);
	push_message_block(s, mb);
	if (b->kind == BLOCK_IGNORED) {
		carry_block(s, mb, out);
		return;
	}
	item = item_at(s, b->output_index);
	query = json_get_str(input, "query");
	json_set_str(json_get(item, "action"), "query",
	    query != NULL ? query : "");
	emit_item_event(s, "response.output_item.added", b->output_index, out);
	emit(s,
	    item_ref_event("response.web_search_call.in_progress", b->item_id,
		b->output_index),
	    out);
	emit(s,
	    item_ref_event("response.web_search_call.searching", b->item_id,
		b->output_index),
	    out);
	carry_block(s, mb, out);
}

static void
handle_block_stop(struct responses_stream *s, const struct json *ev,
    struct buf *out)
{
	struct block *b;
	struct json *mb;

	if ((b = find_block(s, ev)) == NULL)
		return;
	switch (b->kind) {
	case BLOCK_THINKING:
		stop_thinking(s, b, out);
		break;
	case BLOCK_TEXT:
		stop_text(s, b, out);
		break;
	case BLOCK_TOOL:
		stop_tool(s, b, out);
		break;
	case BLOCK_SERVER_TOOL:
		stop_server_tool(s, b, out);
		break;
	case BLOCK_IGNORED:
		if (json_is_str(json_get(b->raw, "type"), "server_tool_use") ||
		    json_get(b->raw, "input") != NULL) {
			stop_server_tool(s, b, out);
		} else if (b->raw != NULL) {
			mb = b->raw;
			b->raw = NULL;
			push_message_block(s, mb);
			carry_block(s, mb, out);
		}
		break;
	case BLOCK_REDACTED:
	case BLOCK_SEARCH_RESULT:
		break;
	}
}

static void
finalize(struct responses_stream *s, struct buf *out)
{
	const char *reason, *status;
	struct json *details, *ev;

	reason = s->stop_reason;
	status = "completed";
	details = json_new_null();
	if (str_eq(reason, "max_tokens") ||
	    str_eq(reason, "model_context_window_exceeded") ||
	    str_eq(reason, "pause_turn")) {
		/* OpenAI uses max_output_tokens when the context runs out. */
		status = "incomplete";
		json_free(details);
		details = json_new_object();
		json_set_str(details, "reason", "max_output_tokens");
	} else if (str_eq(reason, "refusal")) {
		status = "incomplete";
		json_free(details);
		details = json_new_object();
		json_set_str(details, "reason", "content_filter");
	} else if (reason != NULL && !str_eq(reason, "end_turn") &&
	    !str_eq(reason, "tool_use") && !str_eq(reason, "stop_sequence")) {
		log_info("stop_reason %s mapped to completed", reason);
	}
	resolve_held(s, "final_answer", out);
	json_set_str(s->response, "status", status);
	json_set(s->response, "incomplete_details", details);
	json_set(s->response, "usage", usage_to_responses(s->usage_total));
	ev = event_new(str_eq(status, "completed") ? "response.completed" :
						     "response.incomplete");
	json_set(ev, "response", json_dup(s->response));
	emit(s, ev, out);
	s->state = RESPONSES_STREAM_DONE;
}

static const char *
error_code_for_type(const char *type)
{
	if (str_eq(type, "rate_limit_error"))
		return "rate_limit_exceeded";
	if (str_eq(type, "invalid_request_error"))
		return "invalid_prompt";
	return "server_error";
}

void
responses_stream_fail(struct responses_stream *s, const char *code,
    const char *message, struct buf *out)
{
	struct json *err, *ev;

	if (s->state == RESPONSES_STREAM_DONE)
		return;
	if (!s->created) {
		s->created = true;
		ev = event_new("response.created");
		json_set(ev, "response", json_dup(s->response));
		emit(s, ev, out);
	}
	/* Report what the failed call used so far. */
	usage_add(s->usage_total, s->usage);
	json_free(s->usage);
	s->usage = json_new_object();
	json_set_str(s->response, "status", "failed");
	err = json_set(s->response, "error", json_new_object());
	json_set_str(err, "code", code);
	json_set_str(err, "message", message);
	json_set(s->response, "usage", usage_to_responses(s->usage_total));
	ev = event_new("response.failed");
	json_set(ev, "response", json_dup(s->response));
	emit(s, ev, out);
	s->state = RESPONSES_STREAM_DONE;
}

void
responses_stream_feed(struct responses_stream *s, const struct json *ev,
    struct buf *out)
{
	const struct json *msg, *delta, *err;
	struct json *e;
	const char *type, *v;

	if (s->state != RESPONSES_STREAM_RUNNING)
		return;
	type = json_get_str(ev, "type");
	if (str_eq(type, "message_start")) {
		msg = json_get(ev, "message");
		free_blocks(s);
		json_free(s->usage);
		s->usage = json_new_object();
		usage_merge(s->usage, json_get(msg, "usage"));
		if (!s->created) {
			s->created = true;
			e = event_new("response.created");
			json_set(e, "response", json_dup(s->response));
			emit(s, e, out);
			e = event_new("response.in_progress");
			json_set(e, "response", json_dup(s->response));
			emit(s, e, out);
		}
	} else if (str_eq(type, "content_block_start")) {
		handle_block_start(s, ev, out);
	} else if (str_eq(type, "content_block_delta")) {
		handle_block_delta(s, ev, out);
	} else if (str_eq(type, "content_block_stop")) {
		handle_block_stop(s, ev, out);
	} else if (str_eq(type, "message_delta")) {
		delta = json_get(ev, "delta");
		if ((v = json_get_str(delta, "stop_reason")) != NULL) {
			free(s->stop_reason);
			s->stop_reason = xstrdup(v);
		}
		usage_merge(s->usage, json_get(ev, "usage"));
		s->msg_item = -1;
	} else if (str_eq(type, "message_stop")) {
		usage_add(s->usage_total, s->usage);
		json_free(s->usage);
		s->usage = json_new_object();
		if (str_eq(s->stop_reason, "pause_turn")) {
			s->state = RESPONSES_STREAM_PAUSED;
			return;
		}
		finalize(s, out);
	} else if (str_eq(type, "error")) {
		err = json_get(ev, "error");
		v = json_get_str(err, "message");
		responses_stream_fail(s,
		    error_code_for_type(json_get_str(err, "type")),
		    v != NULL ? v : "the backend reported an error", out);
	}
	/* ping and unknown events are not forwarded. */
}

void
responses_stream_resume(struct responses_stream *s)
{
	if (s->state == RESPONSES_STREAM_PAUSED)
		s->state = RESPONSES_STREAM_RUNNING;
	free(s->stop_reason);
	s->stop_reason = NULL;
}

void
responses_stream_end_paused(struct responses_stream *s, struct buf *out)
{
	if (s->state != RESPONSES_STREAM_PAUSED)
		return;
	log_info("pause_turn limit reached; ending the response as "
		 "incomplete");
	finalize(s, out);
}

void
responses_stream_finish(struct responses_stream *s, struct buf *out)
{
	if (s->state == RESPONSES_STREAM_RUNNING)
		responses_stream_fail(s, "server_error",
		    "the backend stream ended before message_stop", out);
}

/* Non-streaming: replays a complete Message as events. */

static void
feed_owned(struct responses_stream *s, struct json *ev, struct buf *out)
{
	responses_stream_feed(s, ev, out);
	json_free(ev);
}

static void
feed_delta(struct responses_stream *s, long long index, const char *type,
    const char *field, struct json *value, struct buf *out)
{
	struct json *ev, *delta;

	ev = event_new("content_block_delta");
	json_set_int(ev, "index", index);
	delta = json_set(ev, "delta", json_new_object());
	json_set_str(delta, "type", type);
	json_set(delta, field, value);
	feed_owned(s, ev, out);
}

static void
feed_block(struct responses_stream *s, long long index,
    const struct json *block, struct buf *out)
{
	const struct json *v, *cites;
	struct json *ev, *start;
	const char *type;
	size_t i;

	type = json_get_str(block, "type");
	ev = event_new("content_block_start");
	json_set_int(ev, "index", index);
	if (str_eq(type, "thinking")) {
		start = json_set(ev, "content_block", json_new_object());
		json_set_str(start, "type", "thinking");
		json_set_str(start, "thinking", "");
		json_set_str(start, "signature", "");
		feed_owned(s, ev, out);
		if (json_is(v = json_get(block, "thinking"), JSON_STRING))
			feed_delta(s, index, "thinking_delta", "thinking",
			    json_dup(v), out);
		if (json_is(v = json_get(block, "signature"), JSON_STRING))
			feed_delta(s, index, "signature_delta", "signature",
			    json_dup(v), out);
	} else if (str_eq(type, "text")) {
		start = json_set(ev, "content_block", json_new_object());
		json_set_str(start, "type", "text");
		json_set_str(start, "text", "");
		feed_owned(s, ev, out);
		cites = json_get(block, "citations");
		for (i = 0; i < json_len(cites); i++)
			feed_delta(s, index, "citations_delta", "citation",
			    json_dup(cites->kids[i]), out);
		if (json_is(v = json_get(block, "text"), JSON_STRING))
			feed_delta(s, index, "text_delta", "text", json_dup(v),
			    out);
	} else if (str_eq(type, "tool_use") ||
	    str_eq(type, "server_tool_use") || str_eq(type, "mcp_tool_use")) {
		start = json_set(ev, "content_block", json_dup(block));
		json_set(start, "input", json_new_object());
		feed_owned(s, ev, out);
		v = json_get(block, "input");
		if (json_len(v) > 0) {
			char *text = json_dumps(v);

			feed_delta(s, index, "input_json_delta", "partial_json",
			    json_new_str(text), out);
			free(text);
		}
	} else {
		json_set(ev, "content_block", json_dup(block));
		feed_owned(s, ev, out);
	}
	ev = event_new("content_block_stop");
	json_set_int(ev, "index", index);
	feed_owned(s, ev, out);
}

struct json *
responses_convert_message(const struct json *msg, struct responses_ctx *ctx,
    struct degrade *d)
{
	struct responses_stream *s;
	struct buf out = BUF_INIT;
	const struct json *content, *v;
	struct json *ev, *m, *delta, *resp;
	size_t i;

	s = responses_stream_new(ctx, d);
	ev = event_new("message_start");
	m = json_set(ev, "message", json_new_object());
	if (!json_is_none(v = json_get(msg, "usage")))
		json_set(m, "usage", json_dup(v));
	feed_owned(s, ev, &out);
	content = json_get(msg, "content");
	for (i = 0; i < json_len(content); i++)
		feed_block(s, (long long)i, content->kids[i], &out);
	ev = event_new("message_delta");
	delta = json_set(ev, "delta", json_new_object());
	json_set(delta, "stop_reason",
	    json_is(v = json_get(msg, "stop_reason"), JSON_STRING) ?
		json_dup(v) :
		json_new_null());
	if (!json_is_none(v = json_get(msg, "usage")))
		json_set(ev, "usage", json_dup(v));
	feed_owned(s, ev, &out);
	feed_owned(s, event_new("message_stop"), &out);
	responses_stream_end_paused(s, &out);
	resp = json_dup(responses_stream_response(s));
	responses_stream_free(s);
	buf_free(&out);
	return resp;
}
