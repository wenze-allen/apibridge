/*
 * Direction 1 stream adapter: response.* events in, Anthropic message
 * events out.
 *
 * Only one Anthropic content block may be open at a time, and one
 * Responses item can expand into several blocks, so the adapter
 * allocates block indexes itself. Parallel tool calls are serialized:
 * one tool_use block streams input_json_delta at a time, the others
 * buffer their arguments, and text or reasoning events that arrive
 * while a tool block is open wait in a deferred queue that is replayed
 * in order once the tool queue drains. Errors and terminal events are
 * never deferred.
 */
#include <stdlib.h>
#include <string.h>

#include "carrier.h"
#include "log.h"
#include "messages.h"
#include "sse.h"
#include "usage.h"
#include "util.h"

enum open_kind {
	OPEN_NONE,
	OPEN_THINKING,
	OPEN_TEXT,
	OPEN_COMMENTARY, /* a commentary message shown as thinking */
};

/* How a message item's parts are emitted (commentary_as_thinking). */
enum item_mode {
	MODE_TEXT,
	MODE_COMMENTARY,
	MODE_HOLD, /* phase not final yet: keep the text until the item ends */
};

struct item {
	long long output_index;
	enum item_mode mode;
};

struct call {
	struct buf pending; /* arguments not yet sent */
	char *call_id;
	char *item_id;
	char *name;
	long long output_index;
	long long index;
	bool saw_delta;
	bool args_done;
	bool done;
	bool started;
	bool finished;
	bool dropped;
};

struct part {
	struct buf text; /* text received for this part */
	long long output_index;
	long long content_index;
	bool closed;
};

struct messages_stream {
	const struct messages_ctx *ctx;
	struct degrade *d;
	struct call **calls;
	size_t ncalls;
	size_t capcalls;
	struct part **parts;
	size_t nparts;
	size_t capparts;
	struct item *items;
	size_t nitems;
	struct json **deferred;
	size_t ndeferred;
	size_t capdeferred;
	struct buf hold; /* text held back by the stop-sequence scanner */
	struct json *backend_usage;
	char *message_id;
	char *reasoning_id;
	char *reasoning_enc; /* fallback from output_item.added */
	char *stop_hit;
	struct call *active; /* the tool whose block is open */
	struct part *open_part;
	long long next_index;
	long long open_index;
	long long reasoning_output_index;
	size_t max_stop_len;
	enum open_kind open;
	bool started;
	bool terminated;
	bool tool_seen;
	bool refusal_seen;
	bool reasoning_has_text;
	bool reasoning_raw;
	bool replaying;
};

static void finish_part(struct messages_stream *s, long long oi, long long ci,
    const struct json *part, struct buf *out);
static void handle_content(struct messages_stream *s, const char *type,
    const struct json *ev, struct buf *out);

struct messages_stream *
messages_stream_new(const struct messages_ctx *ctx, struct degrade *d)
{
	struct messages_stream *s;
	size_t i, n;

	s = xcalloc(1, sizeof(*s));
	s->ctx = ctx;
	s->d = d;
	d->response_side = true;
	for (i = 0; i < ctx->nstop; i++) {
		n = strlen(ctx->stop_seqs[i]);
		if (n > s->max_stop_len)
			s->max_stop_len = n;
	}
	return s;
}

void
messages_stream_free(struct messages_stream *s)
{
	size_t i;

	if (s == NULL)
		return;
	for (i = 0; i < s->ncalls; i++) {
		buf_free(&s->calls[i]->pending);
		free(s->calls[i]->call_id);
		free(s->calls[i]->item_id);
		free(s->calls[i]->name);
		free(s->calls[i]);
	}
	free((void *)s->calls);
	for (i = 0; i < s->nparts; i++) {
		buf_free(&s->parts[i]->text);
		free(s->parts[i]);
	}
	free((void *)s->parts);
	free(s->items);
	for (i = 0; i < s->ndeferred; i++)
		json_free(s->deferred[i]);
	free((void *)s->deferred);
	buf_free(&s->hold);
	json_free(s->backend_usage);
	free(s->message_id);
	free(s->reasoning_id);
	free(s->reasoning_enc);
	free(s->stop_hit);
	free(s);
}

bool
messages_stream_done(const struct messages_stream *s)
{
	return s->terminated;
}

const struct json *
messages_stream_backend_usage(const struct messages_stream *s)
{
	return s->backend_usage;
}

void
messages_stream_ping(struct buf *out)
{
	struct json *ev;

	ev = json_new_object();
	json_set_str(ev, "type", "ping");
	sse_write(out, "ping", ev);
	json_free(ev);
}

static void
emit(struct buf *out, struct json *data)
{
	sse_write(out, json_get_str(data, "type"), data);
	json_free(data);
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
ensure_started(struct messages_stream *s, const struct json *resp,
    struct buf *out)
{
	struct json *ev, *msg, *usage;
	struct buf id = BUF_INIT;
	const char *rid;

	if (s->started)
		return;
	s->started = true;
	rid = json_get_str(resp, "id");
	if (rid != NULL)
		buf_addf(&id, "msg_%s", rid);
	else
		buf_adds(&id, "msg_unknown");
	s->message_id = buf_detach(&id);
	ev = event_new("message_start");
	msg = json_set(ev, "message", json_new_object());
	json_set_str(msg, "id", s->message_id);
	json_set_str(msg, "type", "message");
	json_set_str(msg, "role", "assistant");
	json_set_str(msg, "model", s->ctx->client_model);
	json_set(msg, "content", json_new_array());
	json_set(msg, "stop_reason", json_new_null());
	json_set(msg, "stop_sequence", json_new_null());
	/* Provisional; the final counts arrive in message_delta. */
	usage = json_set(msg, "usage", json_new_object());
	json_set_int(usage, "input_tokens", 0);
	json_set_int(usage, "output_tokens", 0);
	emit(out, ev);
}

static long long
block_start(struct messages_stream *s, struct json *block, struct buf *out)
{
	struct json *ev;
	long long index;

	index = s->next_index++;
	ev = event_new("content_block_start");
	json_set_int(ev, "index", index);
	json_set(ev, "content_block", block);
	emit(out, ev);
	return index;
}

static void
block_stop(long long index, struct buf *out)
{
	struct json *ev;

	ev = event_new("content_block_stop");
	json_set_int(ev, "index", index);
	emit(out, ev);
}

static void
block_delta(long long index, const char *type, const char *field,
    const char *text, size_t len, struct buf *out)
{
	struct json *ev, *delta;

	if (len == 0)
		return;
	ev = event_new("content_block_delta");
	json_set_int(ev, "index", index);
	delta = json_set(ev, "delta", json_new_object());
	json_set_str(delta, "type", type);
	json_set(delta, field, json_new_strn(text, len));
	emit(out, ev);
}

static void
text_out(struct messages_stream *s, const char *text, size_t len,
    struct buf *out)
{
	block_delta(s->open_index, "text_delta", "text", text, len, out);
}

static void
flush_hold(struct messages_stream *s, struct buf *out)
{
	if (s->hold.len > 0 && s->stop_hit == NULL && s->open == OPEN_TEXT)
		text_out(s, s->hold.data, s->hold.len, out);
	buf_reset(&s->hold);
}

static void
close_open(struct messages_stream *s, struct buf *out)
{
	struct json *carried;
	char *sig;

	switch (s->open) {
	case OPEN_TEXT:
		flush_hold(s, out);
		block_stop(s->open_index, out);
		if (s->open_part != NULL)
			s->open_part->closed = true;
		s->open_part = NULL;
		break;
	case OPEN_THINKING:
		/* Closed early, without output_item.done: use what we have. */
		carried = json_new_object();
		if (s->reasoning_id != NULL)
			json_set_str(carried, "id", s->reasoning_id);
		if (s->reasoning_enc != NULL)
			json_set_str(carried, "encrypted_content",
			    s->reasoning_enc);
		sig = carrier_encode(carried);
		json_free(carried);
		block_delta(s->open_index, "signature_delta", "signature", sig,
		    strlen(sig), out);
		free(sig);
		block_stop(s->open_index, out);
		break;
	case OPEN_COMMENTARY:
		sig = messages_commentary_signature(buf_str(
							&s->open_part->text),
		    s->open_part->text.len);
		block_delta(s->open_index, "signature_delta", "signature", sig,
		    strlen(sig), out);
		free(sig);
		block_stop(s->open_index, out);
		s->open_part->closed = true;
		s->open_part = NULL;
		break;
	case OPEN_NONE:
		break;
	}
	s->open = OPEN_NONE;
}

/*
 * Passes text through the stop-sequence scanner. The scanner holds back
 * a tail as long as the longest stop string minus one, so a match that
 * spans two deltas is still found.
 */
static void
emit_text(struct messages_stream *s, const char *text, size_t len,
    struct buf *out)
{
	const char *best;
	size_t i, best_pos, keep, n;

	if (s->stop_hit != NULL || len == 0)
		return;
	if (s->ctx->nstop == 0) {
		text_out(s, text, len, out);
		return;
	}
	buf_add(&s->hold, text, len);
	best = NULL;
	best_pos = 0;
	for (i = 0; i < s->ctx->nstop; i++) {
		const char *seq = s->ctx->stop_seqs[i];
		const char *hit = mem_find(s->hold.data, s->hold.len, seq,
		    strlen(seq));

		if (hit != NULL &&
		    (best == NULL || (size_t)(hit - s->hold.data) < best_pos)) {
			best = seq;
			best_pos = (size_t)(hit - s->hold.data);
		}
	}
	if (best != NULL) {
		text_out(s, s->hold.data, best_pos, out);
		s->stop_hit = xstrdup(best);
		buf_reset(&s->hold);
		close_open(s, out);
		return;
	}
	keep = s->max_stop_len - 1;
	if (s->hold.len > keep) {
		n = utf8_floor(s->hold.data, s->hold.len - keep);
		text_out(s, s->hold.data, n, out);
		buf_consume(&s->hold, n);
	}
}

static struct part *
find_part(struct messages_stream *s, long long oi, long long ci, bool create)
{
	struct part *p;
	size_t i;

	for (i = 0; i < s->nparts; i++) {
		if (s->parts[i]->output_index == oi &&
		    s->parts[i]->content_index == ci)
			return s->parts[i];
	}
	if (!create)
		return NULL;
	if (s->nparts == s->capparts) {
		s->capparts = s->capparts == 0 ? 8 : s->capparts * 2;
		s->parts = (struct part **)xrealloc((void *)s->parts,
		    s->capparts * sizeof(*s->parts));
	}
	p = xcalloc(1, sizeof(*p));
	p->output_index = oi;
	p->content_index = ci;
	s->parts[s->nparts++] = p;
	return p;
}

static void
open_text(struct messages_stream *s, struct part *p, struct buf *out)
{
	struct json *block;

	if (s->open == OPEN_TEXT && s->open_part == p)
		return;
	close_open(s, out);
	block = json_new_object();
	json_set_str(block, "type", "text");
	json_set_str(block, "text", "");
	s->open_index = block_start(s, block, out);
	s->open = OPEN_TEXT;
	s->open_part = p;
}

static enum item_mode
mode_for(const struct messages_stream *s, const char *phase)
{
	if (!s->ctx->commentary_as_thinking)
		return MODE_TEXT;
	if (!s->ctx->phase_at_start)
		return MODE_HOLD;
	return str_eq(phase, "commentary") ? MODE_COMMENTARY : MODE_TEXT;
}

static enum item_mode
item_mode(struct messages_stream *s, long long oi)
{
	size_t i;

	for (i = 0; i < s->nitems; i++) {
		if (s->items[i].output_index == oi)
			return s->items[i].mode;
	}
	return mode_for(s, NULL);
}

static void
set_item_mode(struct messages_stream *s, long long oi, enum item_mode mode)
{
	size_t i;

	for (i = 0; i < s->nitems; i++) {
		if (s->items[i].output_index == oi) {
			s->items[i].mode = mode;
			return;
		}
	}
	s->items = xrealloc(s->items, (s->nitems + 1) * sizeof(*s->items));
	s->items[s->nitems].output_index = oi;
	s->items[s->nitems].mode = mode;
	s->nitems++;
}

static void
open_commentary(struct messages_stream *s, struct part *p, struct buf *out)
{
	struct json *block;

	if (s->open == OPEN_COMMENTARY && s->open_part == p)
		return;
	close_open(s, out);
	block = json_new_object();
	json_set_str(block, "type", "thinking");
	json_set_str(block, "thinking", "");
	json_set_str(block, "signature", "");
	s->open_index = block_start(s, block, out);
	s->open = OPEN_COMMENTARY;
	s->open_part = p;
}

static void
commentary_text(struct messages_stream *s, struct part *p, const char *text,
    size_t len, struct buf *out)
{
	buf_add(&p->text, text, len);
	if (!s->ctx->thinking_omitted)
		block_delta(s->open_index, "thinking_delta", "thinking", text,
		    len, out);
}

/* Completes a commentary part shown as thinking from its full text. */
static void
finish_commentary_part(struct messages_stream *s, long long oi, long long ci,
    const struct json *part, struct buf *out)
{
	const struct json *full;
	struct part *p;

	full = json_get(part, "text");
	p = find_part(s, oi, ci, true);
	if (p->closed)
		return;
	open_commentary(s, p, out);
	if (json_is(full, JSON_STRING) && full->len > p->text.len &&
	    memcmp(full->str, buf_str(&p->text), p->text.len) == 0)
		commentary_text(s, p, full->str + p->text.len,
		    full->len - p->text.len, out);
	close_open(s, out);
}

/*
 * A held message item ended: its phase is final now. Its parts were
 * collected without being sent, so they go out whole, as thinking or
 * as text.
 */
static void
release_item(struct messages_stream *s, const struct json *item, long long oi,
    struct buf *out)
{
	const struct json *content;
	bool commentary;
	struct part *p;
	size_t i;

	commentary = json_is_str(json_get(item, "phase"), "commentary");
	set_item_mode(s, oi, commentary ? MODE_COMMENTARY : MODE_TEXT);
	content = json_get(item, "content");
	for (i = 0; i < json_len(content); i++) {
		const struct json *part = content->kids[i];

		p = find_part(s, oi, (long long)i, true);
		if (p->closed)
			continue;
		buf_reset(&p->text);
		if (commentary &&
		    json_is_str(json_get(part, "type"), "output_text"))
			finish_commentary_part(s, oi, (long long)i, part, out);
		else
			finish_part(s, oi, (long long)i, part, out);
	}
}

/* At the end of the stream, held text that never got its item goes out. */
static void
release_held_parts(struct messages_stream *s, struct buf *out)
{
	struct buf text = BUF_INIT;
	struct part *p;
	size_t i;

	for (i = 0; i < s->nparts; i++) {
		p = s->parts[i];
		if (p->closed || item_mode(s, p->output_index) != MODE_HOLD)
			continue;
		buf_reset(&text);
		buf_add(&text, buf_str(&p->text), p->text.len);
		buf_reset(&p->text);
		if (s->stop_hit == NULL) {
			open_text(s, p, out);
			buf_add(&p->text, buf_str(&text), text.len);
			emit_text(s, buf_str(&text), text.len, out);
			if (s->open == OPEN_TEXT && s->open_part == p)
				close_open(s, out);
		}
		p->closed = true;
	}
	buf_free(&text);
}

static long long
get_index(const struct json *ev, const char *key)
{
	long long v;

	if (!json_get_int(ev, key, &v))
		return -1;
	return v;
}

/*
 * Completes a text part from its full content: emits whatever was not
 * streamed (all of it, or the missing suffix) and closes the block.
 */
static void
finish_part(struct messages_stream *s, long long oi, long long ci,
    const struct json *part, struct buf *out)
{
	const struct json *full;
	struct part *p;
	const char *type;

	type = json_get_str(part, "type");
	if (str_eq(type, "refusal")) {
		s->refusal_seen = true;
		full = json_get(part, "refusal");
	} else {
		full = json_get(part, "text");
	}
	p = find_part(s, oi, ci, false);
	if (p != NULL && p->closed)
		return;
	if (!json_is(full, JSON_STRING))
		full = NULL;
	if (p == NULL) {
		if (full == NULL || full->len == 0 || s->stop_hit != NULL)
			return;
		p = find_part(s, oi, ci, true);
	}
	if (s->stop_hit == NULL)
		open_text(s, p, out);
	if (full != NULL && full->len > p->text.len) {
		if (memcmp(full->str, buf_str(&p->text), p->text.len) == 0) {
			emit_text(s, full->str + p->text.len,
			    full->len - p->text.len, out);
			buf_add(&p->text, full->str + p->text.len,
			    full->len - p->text.len);
		} else {
			log_warn("streamed text differs from the final part; "
				 "keeping the streamed text");
		}
	}
	if (s->open == OPEN_TEXT && s->open_part == p)
		close_open(s, out);
	p->closed = true;
}

static void
join_texts(struct buf *out, const struct json *parts, const char *want)
{
	size_t i;

	for (i = 0; i < json_len(parts); i++) {
		const struct json *t = json_get(parts->kids[i], "text");

		if (!json_is_str(json_get(parts->kids[i], "type"), want) ||
		    !json_is(t, JSON_STRING))
			continue;
		if (out->len > 0)
			buf_adds(out, "\n\n");
		buf_add(out, t->str, t->len);
	}
}

static void
open_thinking(struct messages_stream *s, const struct json *item, long long oi,
    struct buf *out)
{
	struct json *block;
	const char *v;

	close_open(s, out);
	block = json_new_object();
	json_set_str(block, "type", "thinking");
	json_set_str(block, "thinking", "");
	json_set_str(block, "signature", "");
	s->open_index = block_start(s, block, out);
	s->open = OPEN_THINKING;
	s->reasoning_output_index = oi;
	s->reasoning_has_text = false;
	s->reasoning_raw = false;
	free(s->reasoning_id);
	free(s->reasoning_enc);
	v = json_get_str(item, "id");
	s->reasoning_id = v != NULL ? xstrdup(v) : NULL;
	v = json_get_str(item, "encrypted_content");
	s->reasoning_enc = v != NULL ? xstrdup(v) : NULL;
}

static void
thinking_text(struct messages_stream *s, const char *text, size_t len,
    struct buf *out)
{
	if (s->open != OPEN_THINKING || s->ctx->thinking_omitted || len == 0)
		return;
	block_delta(s->open_index, "thinking_delta", "thinking", text, len,
	    out);
	s->reasoning_has_text = true;
}

static void
finish_reasoning(struct messages_stream *s, const struct json *item,
    long long oi, struct buf *out)
{
	struct buf text = BUF_INIT;
	struct json *carried;
	const char *id, *enc;
	bool raw;
	char *sig;

	if (s->open != OPEN_THINKING || s->reasoning_output_index != oi)
		open_thinking(s, item, oi, out);
	raw = s->reasoning_raw;
	join_texts(&text, json_get(item, "summary"), "summary_text");
	if (text.len == 0) {
		join_texts(&text, json_get(item, "content"), "reasoning_text");
		if (text.len > 0)
			raw = true;
	}
	if (!s->reasoning_has_text)
		thinking_text(s, buf_str(&text), text.len, out);
	buf_free(&text);
	carried = json_new_object();
	id = json_get_str(item, "id");
	if (id == NULL)
		id = s->reasoning_id;
	if (id != NULL)
		json_set_str(carried, "id", id);
	/* The ciphertext in output_item.added may be incomplete. */
	enc = json_get_str(item, "encrypted_content");
	if (enc == NULL)
		enc = s->reasoning_enc;
	if (enc != NULL)
		json_set_str(carried, "encrypted_content", enc);
	if (raw)
		json_set_str(carried, "kind", "reasoning_text");
	sig = carrier_encode(carried);
	json_free(carried);
	block_delta(s->open_index, "signature_delta", "signature", sig,
	    strlen(sig), out);
	free(sig);
	block_stop(s->open_index, out);
	s->open = OPEN_NONE;
}

static void
defer(struct messages_stream *s, const struct json *ev)
{
	if (s->ndeferred == s->capdeferred) {
		s->capdeferred = s->capdeferred == 0 ? 16 : s->capdeferred * 2;
		s->deferred = (struct json **)xrealloc((void *)s->deferred,
		    s->capdeferred * sizeof(*s->deferred));
	}
	s->deferred[s->ndeferred++] = json_dup(ev);
}

static void
replay_deferred(struct messages_stream *s, struct buf *out)
{
	struct json **queue;
	size_t i, n;

	if (s->replaying || s->ndeferred == 0)
		return;
	s->replaying = true;
	queue = s->deferred;
	n = s->ndeferred;
	s->deferred = NULL;
	s->ndeferred = 0;
	s->capdeferred = 0;
	for (i = 0; i < n; i++) {
		const char *type = json_get_str(queue[i], "type");

		/* Content events never start tools, so the queue drains. */
		handle_content(s, type != NULL ? type : "", queue[i], out);
		json_free(queue[i]);
	}
	free((void *)queue);
	s->replaying = false;
}

static void
call_send_pending(struct call *c, struct buf *out)
{
	block_delta(c->index, "input_json_delta", "partial_json",
	    buf_str(&c->pending), c->pending.len, out);
	buf_reset(&c->pending);
}

static void
call_start(struct messages_stream *s, struct call *c, struct buf *out)
{
	struct json *block;

	close_open(s, out);
	block = json_new_object();
	json_set_str(block, "type", "tool_use");
	json_set_str(block, "id", c->call_id != NULL ? c->call_id : "");
	json_set_str(block, "name", c->name);
	json_set(block, "input", json_new_object());
	c->index = block_start(s, block, out);
	c->started = true;
	s->tool_seen = true;
	call_send_pending(c, out);
}

static void
try_activate(struct messages_stream *s, struct buf *out)
{
	size_t i;

	while (s->active == NULL) {
		struct call *c = NULL;

		for (i = 0; i < s->ncalls; i++) {
			struct call *k = s->calls[i];

			if (!k->started && !k->dropped && k->name != NULL &&
			    k->name[0] != '\0') {
				c = k;
				break;
			}
		}
		if (c == NULL)
			break;
		call_start(s, c, out);
		if (c->done) {
			block_stop(c->index, out);
			c->finished = true;
			continue;
		}
		s->active = c;
	}
	if (s->active == NULL)
		replay_deferred(s, out);
}

static struct call *
find_call(struct messages_stream *s, const struct json *ev,
    const struct json *item)
{
	const char *item_id, *call_id;
	long long oi;
	size_t i;

	item_id = json_get_str(ev, "item_id");
	if (item_id == NULL)
		item_id = json_get_str(item, "id");
	call_id = json_get_str(item, "call_id");
	oi = get_index(ev, "output_index");
	for (i = 0; i < s->ncalls; i++) {
		struct call *c = s->calls[i];

		if ((item_id != NULL && str_eq(c->item_id, item_id)) ||
		    (call_id != NULL && str_eq(c->call_id, call_id)))
			return c;
	}
	for (i = 0; i < s->ncalls; i++) {
		if (oi >= 0 && s->calls[i]->output_index == oi)
			return s->calls[i];
	}
	return NULL;
}

static void
fill_call(struct call *c, const struct json *item)
{
	const char *v;

	if (c->item_id == NULL && (v = json_get_str(item, "id")) != NULL)
		c->item_id = xstrdup(v);
	if (c->call_id == NULL && (v = json_get_str(item, "call_id")) != NULL)
		c->call_id = xstrdup(v);
	if ((c->name == NULL || c->name[0] == '\0') &&
	    (v = json_get_str(item, "name")) != NULL && v[0] != '\0') {
		free(c->name);
		c->name = xstrdup(v);
	}
}

static struct call *
new_call(struct messages_stream *s, const struct json *ev,
    const struct json *item)
{
	struct call *c;

	if (s->ncalls == s->capcalls) {
		s->capcalls = s->capcalls == 0 ? 4 : s->capcalls * 2;
		s->calls = (struct call **)xrealloc((void *)s->calls,
		    s->capcalls * sizeof(*s->calls));
	}
	c = xcalloc(1, sizeof(*c));
	c->output_index = get_index(ev, "output_index");
	c->index = -1;
	fill_call(c, item);
	s->calls[s->ncalls++] = c;
	return c;
}

static void
handle_call(struct messages_stream *s, const char *type, const struct json *ev,
    struct buf *out)
{
	const struct json *item;
	const char *v;
	struct call *c;

	item = json_get(ev, "item");
	if (strcmp(type, "response.output_item.added") == 0) {
		c = new_call(s, ev, item);
		/* Generation ends at a stop sequence; later calls vanish. */
		c->dropped = s->stop_hit != NULL;
		v = json_get_str(item, "arguments");
		if (v != NULL && v[0] != '\0')
			buf_adds(&c->pending, v);
		try_activate(s, out);
		return;
	}
	if ((c = find_call(s, ev, item)) == NULL) {
		if (strcmp(type, "response.output_item.done") != 0)
			return;
		c = new_call(s, ev, item);
		c->dropped = s->stop_hit != NULL;
	}
	if (c->dropped)
		return;
	if (strcmp(type, "response.function_call_arguments.delta") == 0) {
		if ((v = json_get_str(ev, "delta")) == NULL || v[0] == '\0')
			return;
		c->saw_delta = true;
		buf_adds(&c->pending, v);
		if (c == s->active)
			call_send_pending(c, out);
	} else if (strcmp(type, "response.function_call_arguments.done") == 0) {
		/* LiteLLM: send the full arguments when no delta came. */
		v = json_get_str(ev, "arguments");
		if (!c->saw_delta && c->pending.len == 0 && v != NULL)
			buf_adds(&c->pending, v);
		c->args_done = true;
		if (c == s->active)
			call_send_pending(c, out);
	} else if (strcmp(type, "response.output_item.done") == 0) {
		fill_call(c, item);
		v = json_get_str(item, "arguments");
		if (!c->saw_delta && !c->args_done && c->pending.len == 0 &&
		    v != NULL)
			buf_adds(&c->pending, v);
		c->done = true;
		if (c == s->active) {
			call_send_pending(c, out);
			block_stop(c->index, out);
			c->finished = true;
			s->active = NULL;
		}
		try_activate(s, out);
	}
}

static bool
is_reasoning_event(const char *type, const struct json *ev)
{
	const char *t;

	if (str_has_prefix(type, "response.reasoning"))
		return true;
	t = json_get_str(json_get(ev, "item"), "type");
	if (t == NULL)
		t = json_get_str(json_get(ev, "part"), "type");
	return str_eq(t, "reasoning") || str_eq(t, "reasoning_text");
}

static void
handle_content(struct messages_stream *s, const char *type,
    const struct json *ev, struct buf *out)
{
	const struct json *item, *part;
	const char *itype, *v;
	long long oi, ci, si;
	size_t i;
	struct part *p;

	if (s->active != NULL) {
		defer(s, ev);
		return;
	}
	item = json_get(ev, "item");
	itype = json_get_str(item, "type");
	oi = get_index(ev, "output_index");
	ci = get_index(ev, "content_index");
	if (s->ctx->thinking_off && is_reasoning_event(type, ev)) {
		degrade_drop(s->d, "thinking",
		    "the client did not enable thinking");
		return;
	}
	if (strcmp(type, "response.output_item.added") == 0) {
		if (str_eq(itype, "message"))
			set_item_mode(s, oi,
			    mode_for(s, json_get_str(item, "phase")));
		if (str_eq(itype, "reasoning") && s->stop_hit == NULL)
			open_thinking(s, item, oi, out);
		else if (!str_eq(itype, "message") &&
		    !str_eq(itype, "reasoning"))
			degrade_drop(s->d,
			    itype != NULL ? itype : "output_item",
			    "built-in tool records are reflected in the text");
	} else if (strcmp(type, "response.output_item.done") == 0) {
		if (str_eq(itype, "reasoning")) {
			if (s->stop_hit == NULL)
				finish_reasoning(s, item, oi, out);
		} else if (str_eq(itype, "message") &&
		    item_mode(s, oi) == MODE_HOLD) {
			release_item(s, item, oi, out);
		} else if (str_eq(itype, "message")) {
			const struct json *content = json_get(item, "content");
			bool commentary = item_mode(s, oi) == MODE_COMMENTARY;

			for (i = 0; i < json_len(content); i++) {
				const struct json *pt = content->kids[i];

				if (commentary &&
				    json_is_str(json_get(pt, "type"),
					"output_text"))
					finish_commentary_part(s, oi,
					    (long long)i, pt, out);
				else
					finish_part(s, oi, (long long)i, pt,
					    out);
			}
		}
	} else if (strcmp(type, "response.content_part.added") == 0) {
		part = json_get(ev, "part");
		if (json_is_str(json_get(part, "type"), "reasoning_text")) {
			if (ci > 0 && s->reasoning_has_text)
				thinking_text(s, "\n\n", 2, out);
		} else if (item_mode(s, oi) == MODE_HOLD) {
			find_part(s, oi, ci, true);
		} else if (item_mode(s, oi) == MODE_COMMENTARY &&
		    json_is_str(json_get(part, "type"), "output_text")) {
			open_commentary(s, find_part(s, oi, ci, true), out);
		} else if (s->stop_hit == NULL) {
			open_text(s, find_part(s, oi, ci, true), out);
		}
	} else if (strcmp(type, "response.content_part.done") == 0) {
		part = json_get(ev, "part");
		if (json_is_str(json_get(part, "type"), "reasoning_text") ||
		    item_mode(s, oi) == MODE_HOLD)
			return; /* a held part goes out when its item ends */
		if (item_mode(s, oi) == MODE_COMMENTARY &&
		    json_is_str(json_get(part, "type"), "output_text"))
			finish_commentary_part(s, oi, ci, part, out);
		else
			finish_part(s, oi, ci, part, out);
	} else if (strcmp(type, "response.output_text.delta") == 0 ||
	    strcmp(type, "response.refusal.delta") == 0) {
		if (strcmp(type, "response.refusal.delta") == 0)
			s->refusal_seen = true;
		v = json_get_str(ev, "delta");
		if (s->stop_hit != NULL || v == NULL)
			return;
		p = find_part(s, oi, ci, true);
		if (p->closed)
			return;
		if (item_mode(s, oi) == MODE_HOLD) {
			buf_adds(&p->text, v);
			return;
		}
		if (item_mode(s, oi) == MODE_COMMENTARY &&
		    strcmp(type, "response.output_text.delta") == 0) {
			open_commentary(s, p, out);
			commentary_text(s, p, v, strlen(v), out);
			return;
		}
		open_text(s, p, out);
		buf_adds(&p->text, v);
		emit_text(s, v, strlen(v), out);
	} else if (strcmp(type, "response.reasoning_summary_part.added") == 0) {
		si = get_index(ev, "summary_index");
		if (si > 0 && s->reasoning_has_text)
			thinking_text(s, "\n\n", 2, out);
	} else if (strcmp(type, "response.reasoning_summary_text.delta") == 0) {
		if ((v = json_get_str(ev, "delta")) != NULL)
			thinking_text(s, v, strlen(v), out);
	} else if (strcmp(type, "response.reasoning_text.delta") == 0) {
		if ((v = json_get_str(ev, "delta")) != NULL) {
			s->reasoning_raw = true;
			thinking_text(s, v, strlen(v), out);
		}
	} else if (strcmp(type, "response.output_text.annotation.added") == 0) {
		degrade_drop(s->d, "annotations",
		    "Anthropic citations need an encrypted_index that cannot "
		    "be forged");
	}
}

static void
flush_all_calls(struct messages_stream *s, struct buf *out)
{
	size_t i;

	if (s->active != NULL) {
		call_send_pending(s->active, out);
		block_stop(s->active->index, out);
		s->active->finished = true;
		s->active = NULL;
	}
	for (i = 0; i < s->ncalls; i++) {
		struct call *c = s->calls[i];

		if (c->started || c->dropped)
			continue;
		if (c->name == NULL || c->name[0] == '\0') {
			log_warn("dropping function call %s that never got a "
				 "name",
			    c->call_id != NULL ? c->call_id : "?");
			c->dropped = true;
			continue;
		}
		call_start(s, c, out);
		block_stop(c->index, out);
		c->finished = true;
	}
	replay_deferred(s, out);
}

static void
handle_terminal(struct messages_stream *s, const struct json *resp,
    struct buf *out)
{
	const char *status, *reason, *stop_reason;
	struct json *ev, *delta, *usage;

	ensure_started(s, resp, out);
	if (!json_is_none(json_get(resp, "usage")))
		s->backend_usage = json_dup(json_get(resp, "usage"));
	flush_all_calls(s, out);
	release_held_parts(s, out);
	close_open(s, out);
	status = json_get_str(resp, "status");
	reason = json_get_str(json_get(resp, "incomplete_details"), "reason");
	if (str_eq(reason, "max_output_tokens"))
		stop_reason = "max_tokens";
	else if (str_eq(reason, "content_filter") || s->refusal_seen)
		stop_reason = "refusal";
	else if (s->stop_hit != NULL)
		stop_reason = "stop_sequence";
	else if (s->tool_seen)
		stop_reason = "tool_use";
	else
		stop_reason = "end_turn";
	if (str_eq(status, "incomplete") && str_eq(stop_reason, "end_turn"))
		log_info(
		    "incomplete response with reason %s mapped to end_turn",
		    reason != NULL ? reason : "(none)");
	ev = event_new("message_delta");
	delta = json_set(ev, "delta", json_new_object());
	json_set_str(delta, "stop_reason", stop_reason);
	json_set(delta, "stop_sequence",
	    s->stop_hit != NULL ? json_new_str(s->stop_hit) : json_new_null());
	usage = json_set(ev, "usage",
	    usage_to_messages(json_get(resp, "usage")));
	/*
	 * SDKs read output_tokens unconditionally. message_start sent a
	 * provisional 0, so a 0 here overwrites nothing.
	 */
	if (json_get(usage, "output_tokens") == NULL)
		json_set_int(usage, "output_tokens", 0);
	emit(out, ev);
	emit(out, event_new("message_stop"));
	s->terminated = true;
}

static void
emit_error(struct messages_stream *s, const char *code, const char *message,
    struct buf *out)
{
	struct json *ev, *err;
	int status;

	ev = event_new("error");
	err = json_set(ev, "error", json_new_object());
	json_set_str(err, "type", messages_error_type_for_code(code, &status));
	json_set_str(err, "message",
	    message != NULL ? message : "the backend reported an error");
	emit(out, ev);
	s->terminated = true;
}

static bool
is_call_event(const char *type, const struct json *ev)
{
	const char *itype;

	if (str_has_prefix(type, "response.function_call_arguments."))
		return true;
	if (strcmp(type, "response.output_item.added") != 0 &&
	    strcmp(type, "response.output_item.done") != 0)
		return false;
	itype = json_get_str(json_get(ev, "item"), "type");
	return str_eq(itype, "function_call");
}

void
messages_stream_feed(struct messages_stream *s, const struct json *ev,
    struct buf *out)
{
	const struct json *resp, *err;
	const char *type;

	if (s->terminated)
		return;
	type = json_get_str(ev, "type");
	if (type == NULL)
		return;
	resp = json_get(ev, "response");
	if (strcmp(type, "response.created") == 0) {
		ensure_started(s, resp, out);
		return;
	}
	if (strcmp(type, "response.in_progress") == 0 ||
	    strcmp(type, "response.queued") == 0)
		return;
	if (strcmp(type, "response.completed") == 0 ||
	    strcmp(type, "response.incomplete") == 0) {
		handle_terminal(s, resp, out);
		return;
	}
	if (strcmp(type, "response.failed") == 0) {
		err = json_get(resp, "error");
		emit_error(s, json_get_str(err, "code"),
		    json_get_str(err, "message"), out);
		return;
	}
	if (strcmp(type, "error") == 0) {
		err = json_get(ev, "error");
		if (err == NULL)
			err = ev;
		emit_error(s, json_get_str(err, "code"),
		    json_get_str(err, "message"), out);
		return;
	}
	ensure_started(s, NULL, out);
	if (is_call_event(type, ev))
		handle_call(s, type, ev, out);
	else if (str_has_prefix(type, "response."))
		handle_content(s, type, ev, out);
}

void
messages_stream_fail(struct messages_stream *s, const char *type,
    const char *message, struct buf *out)
{
	struct json *ev, *err;

	if (s->terminated)
		return;
	ev = event_new("error");
	err = json_set(ev, "error", json_new_object());
	json_set_str(err, "type", type != NULL ? type : "api_error");
	json_set_str(err, "message",
	    message != NULL ? message : "the backend reported an error");
	emit(out, ev);
	s->terminated = true;
}

void
messages_stream_finish(struct messages_stream *s, struct buf *out)
{
	if (s->terminated)
		return;
	emit_error(s, "server_error",
	    "the backend stream ended before a terminal event", out);
}
