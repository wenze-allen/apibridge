/*
 * Direction 1 response conversion: Responses Response to Message, and
 * error bodies in both shapes.
 */
#include <stdlib.h>
#include <string.h>

#include "carrier.h"
#include "log.h"
#include "messages.h"
#include "usage.h"
#include "util.h"

struct json *
messages_error(const char *type, const char *message)
{
	struct json *e, *inner;

	e = json_new_object();
	json_set_str(e, "type", "error");
	inner = json_set(e, "error", json_new_object());
	json_set_str(inner, "type", type);
	json_set_str(inner, "message", message);
	return e;
}

const char *
messages_error_type_for_status(long status)
{
	switch (status) {
	case 400:
	case 422:
		return "invalid_request_error";
	case 401:
		return "authentication_error";
	case 402:
		return "billing_error";
	case 403:
		return "permission_error";
	case 404:
		return "not_found_error";
	case 413:
		return "request_too_large";
	case 429:
		return "rate_limit_error";
	case 503:
	case 529:
		return "overloaded_error";
	case 504:
		return "timeout_error";
	default:
		return status >= 400 && status < 500 ? "invalid_request_error" :
						       "api_error";
	}
}

struct json *
messages_error_from_backend(long status, const char *body, size_t len)
{
	struct json *parsed, *e;
	const char *msg;
	struct buf text = BUF_INIT;

	parsed = json_parse(body, len, NULL, 0);
	msg = json_get_str(json_get(parsed, "error"), "message");
	if (msg == NULL)
		msg = json_get_str(parsed, "message");
	if (msg == NULL) {
		buf_addf(&text, "backend returned HTTP %ld", status);
		if (len > 0 && parsed == NULL) {
			buf_adds(&text, ": ");
			buf_add(&text, body,
			    utf8_floor(body, len > 300 ? 300 : len));
		}
		msg = buf_str(&text);
	}
	e = messages_error(messages_error_type_for_status(status), msg);
	buf_free(&text);
	json_free(parsed);
	return e;
}

const char *
messages_error_type_for_code(const char *code, int *status)
{
	if (str_eq(code, "rate_limit_exceeded")) {
		*status = 429;
		return "rate_limit_error";
	}
	if (str_eq(code, "server_is_overloaded") ||
	    str_eq(code, "overloaded") || str_eq(code, "service_unavailable")) {
		*status = 529;
		return "overloaded_error";
	}
	if (str_eq(code, "invalid_prompt") ||
	    str_eq(code, "context_length_exceeded") ||
	    str_eq(code, "invalid_request_error")) {
		*status = 400;
		return "invalid_request_error";
	}
	*status = 500;
	return "api_error";
}

static void
join_texts(struct buf *out, const struct json *parts, const char *want)
{
	size_t i;

	for (i = 0; i < json_len(parts); i++) {
		const struct json *p = parts->kids[i];
		const struct json *t = json_get(p, "text");

		if (want != NULL && !json_is_str(json_get(p, "type"), want))
			continue;
		if (!json_is(t, JSON_STRING))
			continue;
		if (out->len > 0)
			buf_adds(out, "\n\n");
		buf_add(out, t->str, t->len);
	}
}

static struct json *
reasoning_to_thinking(const struct json *item, const struct messages_ctx *ctx)
{
	struct buf text = BUF_INIT;
	struct json *block, *carried;
	const char *id, *enc;
	char *sig;
	bool raw;

	join_texts(&text, json_get(item, "summary"), "summary_text");
	raw = false;
	if (text.len == 0) {
		join_texts(&text, json_get(item, "content"), "reasoning_text");
		raw = text.len > 0;
	}
	carried = json_new_object();
	if ((id = json_get_str(item, "id")) != NULL)
		json_set_str(carried, "id", id);
	if ((enc = json_get_str(item, "encrypted_content")) != NULL)
		json_set_str(carried, "encrypted_content", enc);
	if (raw)
		json_set_str(carried, "kind", "reasoning_text");
	sig = carrier_encode(carried);
	json_free(carried);
	block = json_new_object();
	json_set_str(block, "type", "thinking");
	json_set(block, "thinking",
	    ctx->thinking_omitted ? json_new_str("") :
				    json_new_strn(buf_str(&text), text.len));
	json_set_str(block, "signature", sig);
	free(sig);
	buf_free(&text);
	return block;
}

char *
messages_commentary_signature(const char *text, size_t len)
{
	struct json *carried;
	char *sig;

	carried = json_new_object();
	json_set_str(carried, "kind", "commentary");
	json_set(carried, "text", json_new_strn(text, len));
	sig = carrier_encode(carried);
	json_free(carried);
	return sig;
}

static struct json *
commentary_block(const struct messages_ctx *ctx, const char *text, size_t len)
{
	struct json *b;
	char *sig;

	b = json_new_object();
	json_set_str(b, "type", "thinking");
	json_set(b, "thinking",
	    ctx->thinking_omitted ? json_new_str("") :
				    json_new_strn(text, len));
	sig = messages_commentary_signature(text, len);
	json_set_str(b, "signature", sig);
	free(sig);
	return b;
}

static struct json *
text_block(const char *text, size_t len)
{
	struct json *b;

	b = json_new_object();
	json_set_str(b, "type", "text");
	json_set(b, "text", json_new_strn(text, len));
	return b;
}

/*
 * Applies the emulated stop sequences: truncates at the earliest match
 * and removes every later block. Returns the matched string or NULL.
 */
static const char *
apply_stop_sequences(struct json *content, const struct messages_ctx *ctx)
{
	size_t i, j, best_pos;
	const char *best;

	if (ctx->nstop == 0)
		return NULL;
	for (i = 0; i < json_len(content); i++) {
		struct json *b = content->kids[i];
		struct json *t = json_get(b, "text");

		if (!json_is_str(json_get(b, "type"), "text") ||
		    !json_is(t, JSON_STRING))
			continue;
		best = NULL;
		best_pos = 0;
		for (j = 0; j < ctx->nstop; j++) {
			const char *hit = mem_find(t->str, t->len,
			    ctx->stop_seqs[j], strlen(ctx->stop_seqs[j]));

			if (hit != NULL &&
			    (best == NULL ||
				(size_t)(hit - t->str) < best_pos)) {
				best = ctx->stop_seqs[j];
				best_pos = (size_t)(hit - t->str);
			}
		}
		if (best == NULL)
			continue;
		json_set(b, "text", json_new_strn(t->str, best_pos));
		while (json_len(content) > i + 1)
			json_free(json_take_at(content, i + 1));
		return best;
	}
	return NULL;
}

static const char *
decide_stop_reason(const struct json *resp, bool refusal, const char *stop,
    bool tool_seen, bool bad_args)
{
	const char *status, *reason;

	status = json_get_str(resp, "status");
	reason = json_get_str(json_get(resp, "incomplete_details"), "reason");
	if (str_eq(reason, "max_output_tokens") || bad_args)
		return "max_tokens";
	if (str_eq(reason, "content_filter") || refusal)
		return "refusal";
	if (stop != NULL)
		return "stop_sequence";
	if (tool_seen)
		return "tool_use";
	if (str_eq(status, "incomplete"))
		log_info(
		    "incomplete response with reason %s mapped to end_turn",
		    reason != NULL ? reason : "(none)");
	return "end_turn";
}

struct json *
messages_convert_response(const struct json *resp,
    const struct messages_ctx *ctx, struct degrade *d, int *status)
{
	struct json *msg, *content, *block, *usage;
	const struct json *output, *err;
	const char *id, *stop, *reason;
	struct buf mid = BUF_INIT;
	bool refusal, tool_seen, bad_args;
	size_t i, j;

	d->response_side = true;
	*status = 200;
	if (json_is_str(json_get(resp, "status"), "failed")) {
		const char *type, *m;

		err = json_get(resp, "error");
		type = messages_error_type_for_code(json_get_str(err, "code"),
		    status);
		m = json_get_str(err, "message");
		return messages_error(type,
		    m != NULL ? m : "the backend response failed");
	}
	content = json_new_array();
	refusal = false;
	tool_seen = false;
	bad_args = false;
	output = json_get(resp, "output");
	for (i = 0; i < json_len(output); i++) {
		const struct json *item = output->kids[i];
		const char *type = json_get_str(item, "type");

		if (str_eq(type, "reasoning")) {
			/*
			 * A backend that cannot turn reasoning off still
			 * reasons; a client that did not ask for thinking
			 * gets no thinking blocks.
			 */
			if (ctx->thinking_off)
				degrade_drop(d, "thinking",
				    "the client did not enable thinking");
			else
				json_push(content,
				    reasoning_to_thinking(item, ctx));
		} else if (str_eq(type, "message")) {
			const struct json *parts = json_get(item, "content");
			bool commentary = ctx->commentary_as_thinking &&
			    json_is_str(json_get(item, "phase"), "commentary");

			for (j = 0; j < json_len(parts); j++) {
				const struct json *p = parts->kids[j];
				const char *pt = json_get_str(p, "type");
				const struct json *t;

				if (str_eq(pt, "output_text") &&
				    json_is(t = json_get(p, "text"),
					JSON_STRING)) {
					json_push(content,
					    commentary ?
						commentary_block(ctx, t->str,
						    t->len) :
						text_block(t->str, t->len));
					if (json_len(
						json_get(p, "annotations")) > 0)
						degrade_drop(d, "annotations",
						    "Anthropic citations need an "
						    "encrypted_index that cannot "
						    "be forged");
				} else if (str_eq(pt, "refusal") &&
				    json_is(t = json_get(p, "refusal"),
					JSON_STRING)) {
					json_push(content,
					    text_block(t->str, t->len));
					refusal = true;
				}
			}
		} else if (str_eq(type, "function_call")) {
			const char *args = json_get_str(item, "arguments");
			const char *call_id = json_get_str(item, "call_id");
			const char *name = json_get_str(item, "name");
			struct json *input;

			input = args != NULL ?
			    json_parse(args, strlen(args), NULL, 0) :
			    NULL;
			if (!json_is(input, JSON_OBJECT)) {
				json_free(input);
				input = json_new_object();
				bad_args = true;
				log_warn("function_call %s: arguments are not "
					 "a JSON object; using {}",
				    call_id != NULL ? call_id : "?");
			}
			block = json_push(content, json_new_object());
			json_set_str(block, "type", "tool_use");
			json_set_str(block, "id",
			    call_id != NULL ? call_id : "");
			json_set_str(block, "name", name != NULL ? name : "");
			json_set(block, "input", input);
			tool_seen = true;
		} else {
			degrade_drop(d, type != NULL ? type : "output_item",
			    "built-in tool records are reflected in the text");
		}
	}
	stop = apply_stop_sequences(content, ctx);
	if (stop != NULL) {
		/* Later blocks were removed; recount the tool calls. */
		tool_seen = false;
		for (i = 0; i < json_len(content); i++) {
			if (json_is_str(json_get(content->kids[i], "type"),
				"tool_use"))
				tool_seen = true;
		}
	}
	reason = decide_stop_reason(resp, refusal, stop, tool_seen, bad_args);
	msg = json_new_object();
	id = json_get_str(resp, "id");
	buf_addf(&mid, "msg_%s", id != NULL ? id : "unknown");
	json_set(msg, "id", json_new_strn(buf_str(&mid), mid.len));
	buf_free(&mid);
	json_set_str(msg, "type", "message");
	json_set_str(msg, "role", "assistant");
	json_set_str(msg, "model", ctx->client_model);
	json_set(msg, "content", content);
	json_set_str(msg, "stop_reason", reason);
	json_set(msg, "stop_sequence",
	    stop != NULL ? json_new_str(stop) : json_new_null());
	usage = json_set(msg, "usage",
	    usage_to_messages(json_get(resp, "usage")));
	/*
	 * A complete Message always reports both counts; omitting a
	 * missing count only matters for stream deltas.
	 */
	if (json_get(usage, "input_tokens") == NULL)
		json_insert_member(usage, 0, "input_tokens", json_new_int(0));
	if (json_get(usage, "output_tokens") == NULL)
		json_set_int(usage, "output_tokens", 0);
	return msg;
}
