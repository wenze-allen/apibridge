/*
 * Direction 1 request conversion: Anthropic Messages request to
 * Responses request. Anthropic groups content blocks by role while
 * Responses takes a flat item list, so one message often becomes
 * several items, in order:
 *
 *	assistant [thinking, text, tool_use] -> reasoning, message,
 *	    function_call
 *	user [tool_result, text] -> function_call_output, message
 */
#include <stdlib.h>
#include <string.h>

#include "carrier.h"
#include "messages.h"
#include "tokens.h"
#include "util.h"

#define MAX_EXPLICIT_BREAKPOINTS 3
#define MIN_OUTPUT_TOKENS	 16
#define SAFETY_ID_MAX		 64
#define CACHE_KEY_MAX		 64
#define TOOL_ERROR_MARKER	 "[tool error]"
#define CLEARED_TOOL_RESULT	 "[Tool result cleared to save context]"

struct conv {
	const struct model_caps *caps;
	struct degrade *d;
	struct json *input;
	struct json **breakpoints; /* parts carrying a breakpoint, in order */
	size_t nbreakpoints;
	size_t capbreakpoints;
	bool history_reasoning;
	bool cache_noted;
};

static const char *const known_fields[] = { "model", "messages", "max_tokens",
	"system", "stream", "temperature", "top_p", "top_k", "stop_sequences",
	"metadata", "service_tier", "output_config", "context_management",
	"mcp_servers", "container", "thinking", "tools", "tool_choice",
	"cache_control" };

void
messages_ctx_free(struct messages_ctx *ctx)
{
	size_t i;

	free(ctx->client_model);
	for (i = 0; i < ctx->nstop; i++)
		free(ctx->stop_seqs[i]);
	free((void *)ctx->stop_seqs);
	memset(ctx, 0, sizeof(*ctx));
}

static struct json *
new_message_item(const char *role)
{
	struct json *m;

	m = json_new_object();
	json_set_str(m, "type", "message");
	json_set_str(m, "role", role);
	json_set(m, "content", json_new_array());
	return m;
}

static struct json *
new_part(const char *type, const char *text, size_t len)
{
	struct json *p;

	p = json_new_object();
	json_set_str(p, "type", type);
	json_set(p, "text", json_new_strn(text, len));
	return p;
}

/* Copies a string up to max bytes without splitting a character. */
static struct json *
truncated_str(const char *s, size_t max)
{
	size_t len;

	len = strlen(s);
	if (len > max)
		len = utf8_floor(s, max);
	return json_new_strn(s, len);
}

static void
add_breakpoint(struct conv *cv, struct json *part,
    const struct json *cache_control)
{
	struct json *bp;
	const char *ttl;

	if (!cv->caps->supports_cache_breakpoint) {
		degrade_drop(cv->d, "cache_control",
		    "the backend model has no prompt_cache_breakpoint");
		return;
	}
	if (!cv->cache_noted) {
		degrade_approx(cv->d, "cache_control",
		    "became prompt_cache_breakpoint (5m -> 30m, 1h -> 12h)");
		cv->cache_noted = true;
	}
	ttl = json_get_str(cache_control, "ttl");
	bp = json_new_object();
	json_set_str(bp, "ttl", str_eq(ttl, "1h") ? "12h" : "30m");
	json_set(part, "prompt_cache_breakpoint", bp);
	if (cv->nbreakpoints == cv->capbreakpoints) {
		cv->capbreakpoints = cv->capbreakpoints == 0 ?
		    8 :
		    cv->capbreakpoints * 2;
		cv->breakpoints = (struct json **)
		    xrealloc((void *)cv->breakpoints,
			cv->capbreakpoints * sizeof(*cv->breakpoints));
	}
	cv->breakpoints[cv->nbreakpoints++] = part;
}

/* OpenAI allows 4 cache writes and implicit caching takes one. */
static void
limit_breakpoints(struct conv *cv)
{
	size_t i, extra;

	if (cv->nbreakpoints <= MAX_EXPLICIT_BREAKPOINTS)
		return;
	extra = cv->nbreakpoints - MAX_EXPLICIT_BREAKPOINTS;
	for (i = 0; i < extra; i++)
		json_del(cv->breakpoints[i], "prompt_cache_breakpoint");
	degrade_drop(cv->d, "cache_control",
	    "more than 3 breakpoints; kept the last 3");
}

static void
convert_system(struct conv *cv, const struct json *sys, struct json *out)
{
	struct buf joined = BUF_INIT;
	struct json *msg, *content;
	bool cached;
	size_t i;

	if (json_is_none(sys))
		return;
	if (sys->type == JSON_STRING) {
		if (sys->len > 0)
			json_set(out, "instructions", json_dup(sys));
		return;
	}
	if (sys->type != JSON_ARRAY) {
		degrade_reject(cv->d, "system",
		    "system: expected a string or an array of text blocks");
		return;
	}
	cached = false;
	for (i = 0; i < sys->nkids; i++) {
		if (!json_is_none(json_get(sys->kids[i], "cache_control")))
			cached = true;
	}
	if (cached && cv->caps->supports_cache_breakpoint) {
		/*
		 * Breakpoints need a content part to sit on, and top-level
		 * instructions are billed as uncached input, so the system
		 * prompt becomes the first developer message.
		 */
		msg = new_message_item("developer");
		content = json_get(msg, "content");
		for (i = 0; i < sys->nkids; i++) {
			const struct json *b = sys->kids[i];
			const struct json *text = json_get(b, "text");
			struct json *part;

			if (!json_is(text, JSON_STRING)) {
				degrade_drop(cv->d, "system",
				    "non-text system block");
				continue;
			}
			part = json_push(content,
			    new_part("input_text", text->str, text->len));
			if (!json_is_none(json_get(b, "cache_control")))
				add_breakpoint(cv, part,
				    json_get(b, "cache_control"));
		}
		degrade_approx(cv->d, "system",
		    "cached system blocks became a developer message");
		json_push(cv->input, msg);
		return;
	}
	for (i = 0; i < sys->nkids; i++) {
		const struct json *text = json_get(sys->kids[i], "text");

		if (!json_is(text, JSON_STRING)) {
			degrade_drop(cv->d, "system", "non-text system block");
			continue;
		}
		if (joined.len > 0)
			buf_addc(&joined, '\n');
		buf_add(&joined, text->str, text->len);
	}
	if (cached)
		degrade_drop(cv->d, "cache_control",
		    "the backend model has no prompt_cache_breakpoint");
	if (joined.len > 0)
		json_set(out, "instructions",
		    json_new_strn(buf_str(&joined), joined.len));
	buf_free(&joined);
}

static struct json *
convert_image(struct conv *cv, const struct json *block)
{
	const struct json *src;
	const char *type, *data, *mt, *url;
	struct buf uri = BUF_INIT;
	struct json *part;

	src = json_get(block, "source");
	type = json_get_str(src, "type");
	part = json_new_object();
	json_set_str(part, "type", "input_image");
	if (str_eq(type, "base64")) {
		data = json_get_str(src, "data");
		mt = json_get_str(src, "media_type");
		buf_addf(&uri, "data:%s;base64,%s",
		    mt != NULL ? mt : "image/png", data != NULL ? data : "");
		json_set(part, "image_url",
		    json_new_strn(buf_str(&uri), uri.len));
		buf_free(&uri);
	} else if (str_eq(type, "url") &&
	    (url = json_get_str(src, "url")) != NULL) {
		json_set_str(part, "image_url", url);
	} else {
		json_free(part);
		degrade_reject(cv->d, "messages.content.source",
		    "image source type %s is not supported: the providers' "
		    "file stores do not interoperate",
		    type != NULL ? type : "(missing)");
		return NULL;
	}
	json_set_str(part, "detail", "auto");
	if (!json_is_none(json_get(block, "cache_control")))
		degrade_drop(cv->d, "cache_control",
		    "breakpoints only sit on text parts");
	return part;
}

/* Appends the parts for a document block to content. */
static bool
convert_document(struct conv *cv, const struct json *block,
    struct json *content)
{
	const struct json *src, *inner;
	const char *type, *data, *mt, *title, *url;
	struct buf uri = BUF_INIT;
	struct json *part;
	size_t i;

	src = json_get(block, "source");
	type = json_get_str(src, "type");
	title = json_get_str(block, "title");
	if (!json_is_none(json_get(block, "citations")))
		degrade_drop(cv->d, "citations",
		    "Responses cannot restore citation locations");
	if (str_eq(type, "base64")) {
		mt = json_get_str(src, "media_type");
		data = json_get_str(src, "data");
		if (!str_eq(mt, "application/pdf")) {
			return degrade_reject(cv->d, "messages.content.source",
			    "document media type %s is not supported",
			    mt != NULL ? mt : "(missing)");
		}
		part = json_new_object();
		json_set_str(part, "type", "input_file");
		json_set_str(part, "filename",
		    title != NULL ? title : "document.pdf");
		buf_addf(&uri, "data:application/pdf;base64,%s",
		    data != NULL ? data : "");
		json_set(part, "file_data",
		    json_new_strn(buf_str(&uri), uri.len));
		buf_free(&uri);
		json_push(content, part);
	} else if (str_eq(type, "url") &&
	    (url = json_get_str(src, "url")) != NULL) {
		part = json_new_object();
		json_set_str(part, "type", "input_file");
		json_set_str(part, "file_url", url);
		json_push(content, part);
	} else if (str_eq(type, "text") &&
	    (data = json_get_str(src, "data")) != NULL) {
		json_push(content, new_part("input_text", data, strlen(data)));
	} else if (str_eq(type, "content") &&
	    json_is(inner = json_get(src, "content"), JSON_ARRAY)) {
		for (i = 0; i < inner->nkids; i++) {
			const struct json *text = json_get(inner->kids[i],
			    "text");

			if (json_is(text, JSON_STRING))
				json_push(content,
				    new_part("input_text", text->str,
					text->len));
		}
	} else {
		return degrade_reject(cv->d, "messages.content.source",
		    "document source type %s is not supported",
		    type != NULL ? type : "(missing)");
	}
	degrade_approx(cv->d, "document",
	    "title, page numbers, and citation locations are lost");
	return true;
}

static struct json *
convert_tool_result(struct conv *cv, const struct json *block)
{
	const struct json *content, *text;
	const char *id;
	struct json *item, *parts, *part;
	bool is_error;
	size_t i;

	id = json_get_str(block, "tool_use_id");
	content = json_get(block, "content");
	is_error = json_get_bool(block, "is_error", false);
	item = json_new_object();
	json_set_str(item, "type", "function_call_output");
	json_set_str(item, "call_id", id != NULL ? id : "");
	if (!json_is_none(json_get(block, "cache_control")))
		degrade_drop(cv->d, "cache_control",
		    "a function_call_output has no content part to cache");
	if (is_error)
		degrade_approx(cv->d, "tool_result.is_error",
		    "Responses has no error flag; an error marker line was added");
	if (json_is(content, JSON_ARRAY) && content->nkids == 1 &&
	    json_is_str(json_get(content->kids[0], "type"), "text"))
		content = json_get(content->kids[0], "text");
	if (json_is_none(content) || content->type == JSON_STRING) {
		struct buf s = BUF_INIT;

		if (is_error) {
			buf_adds(&s, TOOL_ERROR_MARKER);
			buf_addc(&s, '\n');
		}
		if (json_is(content, JSON_STRING))
			buf_add(&s, content->str, content->len);
		json_set(item, "output", json_new_strn(buf_str(&s), s.len));
		buf_free(&s);
		return item;
	}
	parts = json_set(item, "output", json_new_array());
	if (is_error)
		json_push(parts,
		    new_part("input_text", TOOL_ERROR_MARKER,
			strlen(TOOL_ERROR_MARKER)));
	for (i = 0; i < json_len(content); i++) {
		const struct json *b = content->kids[i];
		const char *type = json_get_str(b, "type");

		if (str_eq(type, "text") &&
		    json_is(text = json_get(b, "text"), JSON_STRING)) {
			json_push(parts,
			    new_part("input_text", text->str, text->len));
		} else if (str_eq(type, "image")) {
			if ((part = convert_image(cv, b)) == NULL) {
				json_free(item);
				return NULL;
			}
			json_push(parts, part);
		} else if (str_eq(type, "document")) {
			if (!convert_document(cv, b, parts)) {
				json_free(item);
				return NULL;
			}
		} else {
			degrade_drop(cv->d, "tool_result.content",
			    "unsupported block in a tool result");
		}
	}
	return item;
}

/*
 * A mid-conversation system message becomes a developer message at the
 * same position, as the top-level system prompt does.
 */
static void
convert_mid_system(struct conv *cv, const struct json *content)
{
	struct json *msg, *parts, *part;
	const struct json *text;
	size_t i;

	msg = new_message_item("developer");
	parts = json_get(msg, "content");
	if (content->type == JSON_STRING) {
		json_push(parts,
		    new_part("input_text", content->str, content->len));
	}
	for (i = 0; i < json_len(content); i++) {
		const struct json *b = content->kids[i];

		if (!json_is(text = json_get(b, "text"), JSON_STRING)) {
			degrade_drop(cv->d, "system", "non-text system block");
			continue;
		}
		part = json_push(parts,
		    new_part("input_text", text->str, text->len));
		if (!json_is_none(json_get(b, "cache_control")))
			add_breakpoint(cv, part, json_get(b, "cache_control"));
	}
	if (json_len(parts) == 0) {
		json_free(msg);
		return;
	}
	json_push(cv->input, msg);
}

static bool
convert_user(struct conv *cv, const struct json *content)
{
	struct json *pending, *part, *item;
	const struct json *text;
	size_t i;

	if (content->type == JSON_STRING) {
		pending = new_message_item("user");
		json_push(json_get(pending, "content"),
		    new_part("input_text", content->str, content->len));
		json_push(cv->input, pending);
		return true;
	}
	pending = NULL;
	for (i = 0; i < content->nkids; i++) {
		const struct json *b = content->kids[i];
		const char *type = json_get_str(b, "type");

		if (str_eq(type, "tool_result")) {
			/* function_call_output is a top-level item. */
			if (pending != NULL) {
				json_push(cv->input, pending);
				pending = NULL;
			}
			if ((item = convert_tool_result(cv, b)) == NULL)
				return false;
			json_push(cv->input, item);
			continue;
		}
		if (pending == NULL)
			pending = new_message_item("user");
		if (str_eq(type, "text") &&
		    json_is(text = json_get(b, "text"), JSON_STRING)) {
			part = json_push(json_get(pending, "content"),
			    new_part("input_text", text->str, text->len));
			if (!json_is_none(json_get(b, "cache_control")))
				add_breakpoint(cv, part,
				    json_get(b, "cache_control"));
		} else if (str_eq(type, "image")) {
			if ((part = convert_image(cv, b)) == NULL)
				goto fail;
			json_push(json_get(pending, "content"), part);
		} else if (str_eq(type, "document")) {
			if (!convert_document(cv, b,
				json_get(pending, "content")))
				goto fail;
		} else {
			degrade_drop(cv->d,
			    type != NULL ? type : "content_block",
			    "no Responses counterpart for this user block");
		}
	}
	if (pending != NULL) {
		if (json_len(json_get(pending, "content")) > 0)
			json_push(cv->input, pending);
		else
			json_free(pending);
	}
	return true;
fail:
	json_free(pending);
	return false;
}

/*
 * A thinking block that carries commentary (commentary_as_thinking)
 * goes back as the commentary message it was.
 */
static struct json *
commentary_message(struct conv *cv, const char *text)
{
	struct json *item, *part;

	item = new_message_item("assistant");
	part = json_push(json_get(item, "content"),
	    new_part("output_text", text != NULL ? text : "",
		text != NULL ? strlen(text) : 0));
	json_set(part, "annotations", json_new_array());
	if (cv->caps->supports_phase)
		json_set_str(item, "phase", "commentary");
	return item;
}

/* Restores a reasoning item from a thinking block that carries one. */
static struct json *
restore_reasoning(struct conv *cv, const char *carried, const char *text)
{
	struct json *obj, *item, *arr;
	const char *id, *enc, *kind;

	if ((obj = carrier_decode(carried)) == NULL) {
		degrade_drop(cv->d, "thinking",
		    "thinking without the xlt1: carrier cannot be sent to "
		    "the Responses backend");
		return NULL;
	}
	id = json_get_str(obj, "id");
	enc = json_get_str(obj, "encrypted_content");
	kind = json_get_str(obj, "kind");
	if (str_eq(kind, "commentary")) {
		item = commentary_message(cv, json_get_str(obj, "text"));
		json_free(obj);
		return item;
	}
	if (enc == NULL || !cv->caps->supports_encrypted_reasoning) {
		json_free(obj);
		degrade_drop(cv->d, "thinking",
		    "the reasoning item has no usable encrypted_content");
		return NULL;
	}
	item = json_new_object();
	json_set_str(item, "type", "reasoning");
	if (id != NULL)
		json_set_str(item, "id", id);
	arr = json_set(item, "summary", json_new_array());
	if (str_eq(kind, "reasoning_text")) {
		struct json *content = json_set(item, "content",
		    json_new_array());

		if (text != NULL && text[0] != '\0')
			json_push(content,
			    new_part("reasoning_text", text, strlen(text)));
	} else if (text != NULL && text[0] != '\0') {
		json_push(arr, new_part("summary_text", text, strlen(text)));
	}
	json_set_str(item, "encrypted_content", enc);
	json_free(obj);
	cv->history_reasoning = true;
	return item;
}

static void
convert_assistant(struct conv *cv, const struct json *content)
{
	struct json *pending, *item, *part;
	const struct json *text;
	size_t i, last_tool;
	bool have_tool;

	if (content->type == JSON_STRING) {
		pending = new_message_item("assistant");
		json_push(json_get(pending, "content"),
		    new_part("output_text", content->str, content->len));
		json_set(json_get(pending, "content")->kids[0], "annotations",
		    json_new_array());
		if (cv->caps->supports_phase)
			json_set_str(pending, "phase", "final_answer");
		json_push(cv->input, pending);
		return;
	}
	have_tool = false;
	last_tool = 0;
	for (i = 0; i < content->nkids; i++) {
		if (json_is_str(json_get(content->kids[i], "type"),
			"tool_use")) {
			have_tool = true;
			last_tool = i;
		}
	}
	pending = NULL;
	for (i = 0; i < content->nkids; i++) {
		const struct json *b = content->kids[i];
		const char *type = json_get_str(b, "type");

		if (str_eq(type, "text") &&
		    json_is(text = json_get(b, "text"), JSON_STRING)) {
			if (pending == NULL) {
				pending = new_message_item("assistant");
				/*
				 * Anthropic has no phase; infer it from
				 * position: text followed by a tool call in
				 * the same turn is commentary.
				 */
				if (cv->caps->supports_phase)
					json_set_str(pending, "phase",
					    have_tool && i < last_tool ?
						"commentary" :
						"final_answer");
			}
			part = json_push(json_get(pending, "content"),
			    new_part("output_text", text->str, text->len));
			json_set(part, "annotations", json_new_array());
			if (!json_is_none(json_get(b, "citations")))
				degrade_drop(cv->d, "citations",
				    "assistant citations cannot be replayed");
			if (!json_is_none(json_get(b, "cache_control")))
				degrade_drop(cv->d, "cache_control",
				    "breakpoints only sit on input text parts");
			continue;
		}
		if (pending != NULL) {
			json_push(cv->input, pending);
			pending = NULL;
		}
		if (str_eq(type, "thinking")) {
			item = restore_reasoning(cv,
			    json_get_str(b, "signature"),
			    json_get_str(b, "thinking"));
			if (item != NULL)
				json_push(cv->input, item);
		} else if (str_eq(type, "redacted_thinking")) {
			item = restore_reasoning(cv, json_get_str(b, "data"),
			    NULL);
			if (item != NULL)
				json_push(cv->input, item);
		} else if (str_eq(type, "tool_use")) {
			const struct json *input = json_get(b, "input");
			const char *id = json_get_str(b, "id");
			const char *name = json_get_str(b, "name");
			char *args;

			item = json_new_object();
			json_set_str(item, "type", "function_call");
			json_set_str(item, "call_id", id != NULL ? id : "");
			json_set_str(item, "name", name != NULL ? name : "");
			args = json_is(input, JSON_OBJECT) ? json_dumps(input) :
							     xstrdup("{}");
			json_set_str(item, "arguments", args);
			free(args);
			json_push(cv->input, item);
		} else {
			degrade_drop(cv->d,
			    type != NULL ? type : "content_block",
			    "records of Anthropic server tools and other "
			    "assistant blocks have no Responses counterpart");
		}
	}
	if (pending != NULL)
		json_push(cv->input, pending);
}

static void
clear_thinking(struct json *messages, const struct json *edit)
{
	const struct json *keep;
	long long n, seen;
	size_t i, j;

	keep = json_get(edit, "keep");
	if (json_is_str(keep, "all"))
		return;
	n = 1;
	if (json_is(keep, JSON_OBJECT))
		json_get_int(keep, "value", &n);
	seen = 0;
	for (i = json_len(messages); i > 0; i--) {
		struct json *m = messages->kids[i - 1];
		struct json *content = json_get(m, "content");
		bool has = false;

		if (!json_is_str(json_get(m, "role"), "assistant") ||
		    !json_is(content, JSON_ARRAY))
			continue;
		for (j = 0; j < content->nkids; j++) {
			const char *t = json_get_str(content->kids[j], "type");

			if (str_eq(t, "thinking") ||
			    str_eq(t, "redacted_thinking"))
				has = true;
		}
		if (!has)
			continue;
		if (++seen <= n)
			continue;
		for (j = content->nkids; j > 0; j--) {
			const char *t = json_get_str(content->kids[j - 1],
			    "type");

			if (str_eq(t, "thinking") ||
			    str_eq(t, "redacted_thinking"))
				json_free(json_take_at(content, j - 1));
		}
	}
}

static bool
name_excluded(const struct json *exclude, const char *name)
{
	size_t i;

	for (i = 0; i < json_len(exclude); i++) {
		if (json_is_str(exclude->kids[i], name != NULL ? name : ""))
			return true;
	}
	return false;
}

static void
clear_tool_uses(struct json *messages, const struct json *edit)
{
	const struct json *exclude;
	long long trigger, keep, total, cleared;
	bool clear_inputs;
	size_t i, j, k;

	trigger = 100000;
	keep = 3;
	json_get_int(json_get(edit, "trigger"), "value", &trigger);
	json_get_int(json_get(edit, "keep"), "value", &keep);
	exclude = json_get(edit, "exclude_tools");
	clear_inputs = json_get_bool(edit, "clear_tool_inputs", false);
	if (tokens_estimate(messages) < trigger)
		return;
	total = 0;
	for (i = 0; i < json_len(messages); i++) {
		const struct json *c = json_get(messages->kids[i], "content");

		for (j = 0; j < json_len(c); j++) {
			if (json_is_str(json_get(c->kids[j], "type"),
				"tool_use") &&
			    !name_excluded(exclude,
				json_get_str(c->kids[j], "name")))
				total++;
		}
	}
	cleared = 0;
	for (i = 0; i < json_len(messages) && cleared < total - keep; i++) {
		struct json *c = json_get(messages->kids[i], "content");

		const struct json *next = json_get(json_at(messages, i + 1),
		    "content");

		for (j = 0; j < json_len(c) && cleared < total - keep; j++) {
			struct json *use = c->kids[j];
			const char *id;

			if (!json_is_str(json_get(use, "type"), "tool_use") ||
			    name_excluded(exclude, json_get_str(use, "name")))
				continue;
			cleared++;
			id = json_get_str(use, "id");
			for (k = 0; k < json_len(next); k++) {
				struct json *r = next->kids[k];

				if (json_is_str(json_get(r, "type"),
					"tool_result") &&
				    str_eq(json_get_str(r, "tool_use_id"), id))
					json_set_str(r, "content",
					    CLEARED_TOOL_RESULT);
			}
			if (clear_inputs)
				json_set(use, "input", json_new_object());
		}
	}
}

/*
 * Applies context_management locally. Only compaction has a Responses
 * counterpart; tool-use and thinking clearing run here before
 * conversion, as LiteLLM does.
 */
static struct json *
apply_context_management(struct conv *cv, const struct json *cm,
    struct json *messages)
{
	const struct json *edits;
	struct json *compaction;
	size_t i;

	compaction = NULL;
	edits = json_get(cm, "edits");
	for (i = 0; i < json_len(edits); i++) {
		const struct json *e = edits->kids[i];
		const char *type = json_get_str(e, "type");

		if (str_has_prefix(type, "compact_")) {
			const struct json *trig = json_get(e, "trigger");
			long long v = 150000;
			struct json *c;

			json_get_int(trig, "value", &v);
			if (compaction == NULL)
				compaction = json_new_array();
			c = json_push(compaction, json_new_object());
			json_set_str(c, "type", "compaction");
			json_set_int(c, "compact_threshold", v);
			degrade_approx(cv->d, "context_management",
			    "compaction trigger became compact_threshold");
		} else if (str_has_prefix(type, "clear_tool_uses_")) {
			clear_tool_uses(messages, e);
			degrade_approx(cv->d, "context_management",
			    "tool-use clearing was applied locally");
		} else if (str_has_prefix(type, "clear_thinking_")) {
			clear_thinking(messages, e);
			degrade_approx(cv->d, "context_management",
			    "thinking clearing was applied locally");
		} else {
			degrade_drop(cv->d, "context_management",
			    "unknown context edit");
		}
	}
	return compaction;
}

static enum effort
budget_bucket(long long budget)
{
	if (budget >= 10000)
		return EFFORT_HIGH;
	if (budget >= 5000)
		return EFFORT_MEDIUM;
	if (budget >= 2000)
		return EFFORT_LOW;
	return EFFORT_MINIMAL;
}

static struct json *
convert_thinking(struct conv *cv, const struct json *req,
    struct messages_ctx *ctx)
{
	const struct json *thinking;
	const char *type, *display, *effort;
	struct json *reasoning;
	enum effort want, got;
	long long budget;
	bool on;
	int e;

	thinking = json_get(req, "thinking");
	type = json_get_str(thinking, "type");
	effort = json_get_str(json_get(req, "output_config"), "effort");
	on = true;
	if (json_is_none(thinking) || str_eq(type, "disabled")) {
		want = EFFORT_NONE;
		on = false;
	} else if (str_eq(type, "adaptive")) {
		want = EFFORT_HIGH;
		if (effort != NULL) {
			if ((e = effort_parse(effort)) < 0)
				degrade_drop(cv->d, "output_config.effort",
				    "unknown effort level");
			else
				want = (enum effort)e;
		}
	} else if (str_eq(type, "enabled")) {
		budget = 0;
		json_get_int(thinking, "budget_tokens", &budget);
		want = budget_bucket(budget);
		degrade_approx(cv->d, "thinking.budget_tokens",
		    "bucketed into reasoning.effort");
	} else {
		degrade_drop(cv->d, "thinking", "unknown thinking type");
		want = EFFORT_NONE;
		on = false;
	}
	ctx->thinking_off = !on;
	/* A client that did not ask for thinking gets commentary as text. */
	ctx->commentary_as_thinking = on && cv->caps->commentary_as_thinking;
	ctx->phase_at_start = cv->caps->phase_at_start;
	if (!cv->caps->supports_reasoning) {
		if (on)
			degrade_drop(cv->d, "thinking",
			    "the backend model does not reason");
		return NULL;
	}
	got = caps_nearest_effort(cv->caps, want, false);
	if (got != want)
		degrade_approx(cv->d, "reasoning.effort",
		    "the backend model lacks the requested level");
	reasoning = json_new_object();
	json_set_str(reasoning, "effort", effort_name(got));
	display = json_get_str(thinking, "display");
	if (on && got != EFFORT_NONE) {
		if (str_eq(display, "omitted"))
			ctx->thinking_omitted = true;
		else
			json_set_str(reasoning, "summary", "auto");
	}
	if (cv->history_reasoning && cv->caps->supports_reasoning_context)
		json_set_str(reasoning, "context", "all_turns");
	return reasoning;
}

static struct json *
convert_format(struct conv *cv, const struct json *oc)
{
	const struct json *format, *schema, *strict;
	struct json *text, *f;
	const char *name;
	size_t i;

	for (i = 0; i < json_len(oc); i++) {
		const char *key = oc->kids[i]->key;

		if (!str_eq(key, "effort") && !str_eq(key, "format"))
			degrade_drop(cv->d, "output_config",
			    "unknown output_config field");
	}
	format = json_get(oc, "format");
	if (json_is_none(format))
		return NULL;
	if (!json_is_str(json_get(format, "type"), "json_schema")) {
		degrade_drop(cv->d, "output_config.format",
		    "unknown output format type");
		return NULL;
	}
	schema = json_get(format, "schema");
	strict = json_get(format, "strict");
	name = json_get_str(format, "name");
	text = json_new_object();
	f = json_set(text, "format", json_new_object());
	json_set_str(f, "type", "json_schema");
	json_set_str(f, "name", name != NULL ? name : "response");
	json_set(f, "schema",
	    schema != NULL ? json_dup(schema) : json_new_object());
	/* OpenAI enables strict when it is absent; keep it explicit. */
	json_set_bool(f, "strict",
	    json_is(strict, JSON_BOOL) && strict->boolean);
	return text;
}

static struct json *
convert_web_search(struct conv *cv, const struct json *tool,
    long long *max_uses)
{
	const struct json *domains, *loc;
	struct json *ws, *filters, *l;
	long long n;
	size_t i;

	ws = json_new_object();
	json_set_str(ws, "type", "web_search");
	domains = json_get(tool, "allowed_domains");
	if (json_is(domains, JSON_ARRAY)) {
		filters = json_set(ws, "filters", json_new_object());
		json_set(filters, "allowed_domains", json_dup(domains));
	}
	if (!json_is_none(json_get(tool, "blocked_domains")))
		degrade_drop(cv->d, "web_search.blocked_domains",
		    "Responses web search has no blocked domain list");
	loc = json_get(tool, "user_location");
	if (json_is(loc, JSON_OBJECT)) {
		static const char *const keys[] = { "city", "region", "country",
			"timezone" };

		l = json_set(ws, "user_location", json_new_object());
		json_set_str(l, "type", "approximate");
		for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
			const struct json *v = json_get(loc, keys[i]);

			if (json_is(v, JSON_STRING))
				json_set(l, keys[i], json_dup(v));
		}
	}
	if (json_get_int(tool, "max_uses", &n) && n > 0) {
		if (*max_uses == 0 || n < *max_uses)
			*max_uses = n;
		degrade_approx(cv->d, "web_search.max_uses",
		    "became max_tool_calls, shared by all built-in tools");
	}
	degrade_approx(cv->d, "web_search",
	    "Anthropic web search became Responses web_search");
	return ws;
}

static struct json *
convert_tools(struct conv *cv, const struct json *tools, long long *max_uses)
{
	struct json *out, *fn;
	size_t i;

	out = json_new_array();
	for (i = 0; i < json_len(tools); i++) {
		const struct json *t = tools->kids[i];
		const char *type = json_get_str(t, "type");
		const struct json *schema, *strict, *desc;
		const char *name;

		if (type == NULL || str_eq(type, "custom")) {
			name = json_get_str(t, "name");
			if (name == NULL) {
				degrade_reject(cv->d, "tools.name",
				    "tools[%zu].name: required", i);
				json_free(out);
				return NULL;
			}
			fn = json_push(out, json_new_object());
			json_set_str(fn, "type", "function");
			json_set_str(fn, "name", name);
			if (json_is(desc = json_get(t, "description"),
				JSON_STRING))
				json_set(fn, "description", json_dup(desc));
			schema = json_get(t, "input_schema");
			json_set(fn, "parameters",
			    schema != NULL ? json_dup(schema) :
					     json_new_object());
			/* OpenAI enables strict when it is absent. */
			strict = json_get(t, "strict");
			json_set_bool(fn, "strict",
			    json_is(strict, JSON_BOOL) && strict->boolean);
			if (!json_is_none(json_get(t, "cache_control")))
				degrade_drop(cv->d, "cache_control",
				    "breakpoints on tools are not supported");
		} else if (str_has_prefix(type, "web_search_")) {
			json_push(out, convert_web_search(cv, t, max_uses));
		} else {
			degrade_reject(cv->d, "tools.type",
			    "tools[%zu].type %s: this server tool has no "
			    "equivalent on the Responses backend",
			    i, type);
			json_free(out);
			return NULL;
		}
	}
	return out;
}

static void
convert_mcp_servers(struct conv *cv, const struct json *servers,
    struct json *tools)
{
	size_t i;

	for (i = 0; i < json_len(servers); i++) {
		const struct json *s = servers->kids[i];
		const struct json *allowed;
		struct json *t;
		const char *v;

		t = json_push(tools, json_new_object());
		json_set_str(t, "type", "mcp");
		v = json_get_str(s, "name");
		json_set_str(t, "server_label", v != NULL ? v : "mcp");
		v = json_get_str(s, "url");
		json_set_str(t, "server_url", v != NULL ? v : "");
		if ((v = json_get_str(s, "authorization_token")) != NULL)
			json_set_str(t, "authorization", v);
		allowed = json_get(json_get(s, "tool_configuration"),
		    "allowed_tools");
		if (json_is(allowed, JSON_ARRAY))
			json_set(t, "allowed_tools", json_dup(allowed));
		json_set_str(t, "require_approval", "never");
	}
	if (json_len(servers) > 0)
		degrade_approx(cv->d, "mcp_servers",
		    "became Responses mcp tools");
}

static struct json *
convert_tool_choice(const struct json *tc, bool *parallel_off)
{
	const char *type, *name;
	struct json *out;

	*parallel_off = json_get_bool(tc, "disable_parallel_tool_use", false);
	type = json_get_str(tc, "type");
	if (str_eq(type, "any"))
		return json_new_str("required");
	if (str_eq(type, "none"))
		return json_new_str("none");
	if (str_eq(type, "tool") && (name = json_get_str(tc, "name")) != NULL) {
		out = json_new_object();
		json_set_str(out, "type", "function");
		json_set_str(out, "name", name);
		return out;
	}
	return json_new_str("auto");
}

static void
convert_metadata(struct conv *cv, const struct json *md, struct json **sid,
    struct json **cache_key)
{
	const char *user;
	size_t i;

	for (i = 0; i < json_len(md); i++) {
		if (!str_eq(md->kids[i]->key, "user_id"))
			degrade_drop(cv->d, "metadata",
			    "only metadata.user_id has a counterpart");
	}
	if ((user = json_get_str(md, "user_id")) == NULL || user[0] == '\0')
		return;
	/* The reference allows 128, but OpenAI rejects anything over 64. */
	*sid = truncated_str(user, SAFETY_ID_MAX);
	*cache_key = truncated_str(user, CACHE_KEY_MAX);
}

static bool
known_field(const char *key)
{
	size_t i;

	for (i = 0; i < sizeof(known_fields) / sizeof(known_fields[0]); i++) {
		if (str_eq(key, known_fields[i]))
			return true;
	}
	return false;
}

static bool
validate(const struct json *req, struct messages_ctx *ctx, struct degrade *d)
{
	const struct json *messages, *mt;
	long long n;
	size_t i;

	if (!json_is(req, JSON_OBJECT))
		return degrade_reject(d, NULL,
		    "the request body must be a "
		    "JSON object");
	if (json_get_str(req, "model") == NULL)
		return degrade_reject(d, "model", "model: field required");
	messages = json_get(req, "messages");
	if (!json_is(messages, JSON_ARRAY))
		return degrade_reject(d, "messages",
		    "messages: field required");
	mt = json_get(req, "max_tokens");
	if (!ctx->count_only && (!json_int_value(mt, &n) || n < 1))
		return degrade_reject(d, "max_tokens",
		    "max_tokens: field required");
	for (i = 0; i < messages->nkids; i++) {
		const struct json *m = messages->kids[i];
		const struct json *c = json_get(m, "content");
		const char *role = json_get_str(m, "role");

		if (!str_eq(role, "user") && !str_eq(role, "assistant") &&
		    !str_eq(role, "system"))
			return degrade_reject(d, "messages.role",
			    "messages[%zu].role: expected user, assistant, or "
			    "system",
			    i);
		if (!json_is(c, JSON_STRING) && !json_is(c, JSON_ARRAY))
			return degrade_reject(d, "messages.content",
			    "messages[%zu].content: expected a string or an "
			    "array",
			    i);
	}
	if (!json_is_none(json_get(req, "container")))
		return degrade_reject(d, "container",
		    "container: execution containers have no cross-provider "
		    "equivalent");
	for (i = 0; i < req->nkids; i++) {
		if (!known_field(req->kids[i]->key))
			degrade_drop(d, req->kids[i]->key, "unknown field");
	}
	return !d->rejected;
}

/* Known members of each content block type the converter reads. */
static const struct {
	const char *type;
	const char *keys;
} block_keys[] = {
	{ "text", "type text cache_control citations" },
	{ "image", "type source cache_control" },
	{ "document", "type source title context citations cache_control" },
	{ "tool_result", "type tool_use_id content is_error cache_control" },
	{ "tool_use", "type id name input cache_control" },
	{ "thinking", "type thinking signature" },
	{ "redacted_thinking", "type data" },
};

static void
check_blocks(struct degrade *d, const struct json *content)
{
	struct buf where = BUF_INIT;
	size_t i, k;

	for (i = 0; i < json_len(content); i++) {
		const struct json *b = content->kids[i];
		const char *type = json_get_str(b, "type");

		for (k = 0; k < sizeof(block_keys) / sizeof(block_keys[0]);
		    k++) {
			if (!str_eq(type, block_keys[k].type))
				continue;
			buf_reset(&where);
			buf_addf(&where, "content.%s", type);
			degrade_unknown(d, b, buf_str(&where),
			    block_keys[k].keys);
		}
	}
	buf_free(&where);
}

/*
 * Records the nested members the conversion does not read, so that
 * unknown fields are never swallowed silently.
 */
static void
check_nested_fields(const struct json *req, struct degrade *d)
{
	const struct json *v;
	size_t i;

	v = json_get(req, "messages");
	for (i = 0; i < json_len(v); i++) {
		degrade_unknown(d, v->kids[i], "messages", "role content");
		check_blocks(d, json_get(v->kids[i], "content"));
	}
	if (json_is(v = json_get(req, "system"), JSON_ARRAY)) {
		for (i = 0; i < v->nkids; i++)
			degrade_unknown(d, v->kids[i], "system",
			    "type text cache_control citations");
	}
	v = json_get(req, "tools");
	for (i = 0; i < json_len(v); i++) {
		const char *type = json_get_str(v->kids[i], "type");

		if (type == NULL || str_eq(type, "custom"))
			degrade_unknown(d, v->kids[i], "tools",
			    "type name description input_schema strict "
			    "cache_control");
		else if (str_has_prefix(type, "web_search_"))
			degrade_unknown(d, v->kids[i], "tools.web_search",
			    "type name allowed_domains blocked_domains "
			    "user_location max_uses cache_control");
	}
	degrade_unknown(d, json_get(req, "thinking"), "thinking",
	    "type budget_tokens display");
	degrade_unknown(d, json_get(req, "tool_choice"), "tool_choice",
	    "type name disable_parallel_tool_use");
	degrade_unknown(d, json_get(req, "context_management"),
	    "context_management", "edits");
	v = json_get(req, "mcp_servers");
	for (i = 0; i < json_len(v); i++)
		degrade_unknown(d, v->kids[i], "mcp_servers",
		    "type url name authorization_token tool_configuration");
}

static void
collect_stop_sequences(const struct json *stops, struct messages_ctx *ctx,
    struct degrade *d)
{
	size_t i;

	if (json_len(stops) == 0)
		return;
	ctx->stop_seqs = (char **)xcalloc(json_len(stops),
	    sizeof(*ctx->stop_seqs));
	for (i = 0; i < json_len(stops); i++) {
		const struct json *s = stops->kids[i];

		if (json_is(s, JSON_STRING) && s->len > 0)
			ctx->stop_seqs[ctx->nstop++] = xstrndup(s->str, s->len);
	}
	if (ctx->nstop > 0)
		degrade_approx(d, "stop_sequences",
		    "emulated by scanning output text");
}

struct json *
messages_convert_request(const struct json *req, const char *backend_model,
    const struct model_caps *caps, struct messages_ctx *ctx, struct degrade *d)
{
	struct conv cv;
	struct json *out, *messages, *reasoning, *text, *tools, *tc, *sid,
	    *cache_key, *compaction, *include;
	const struct json *v;
	const char *tier;
	long long max_tokens, max_uses;
	bool parallel_off;
	size_t i;

	memset(&cv, 0, sizeof(cv));
	cv.caps = caps;
	cv.d = d;
	if (!validate(req, ctx, d))
		return NULL;
	check_nested_fields(req, d);
	if (d->rejected)
		return NULL;
	ctx->client_model = xstrdup(json_get_str(req, "model"));
	ctx->stream = json_get_bool(req, "stream", false);
	out = json_new_object();
	json_set_str(out, "model", backend_model);
	cv.input = json_new_array();
	messages = json_dup(json_get(req, "messages"));
	compaction = NULL;
	if (!json_is_none(v = json_get(req, "context_management")))
		compaction = apply_context_management(&cv, v, messages);
	convert_system(&cv, json_get(req, "system"), out);
	for (i = 0; i < messages->nkids && !d->rejected; i++) {
		const struct json *m = messages->kids[i];
		const struct json *c = json_get(m, "content");

		if (json_is_str(json_get(m, "role"), "user"))
			convert_user(&cv, c);
		else if (json_is_str(json_get(m, "role"), "system"))
			convert_mid_system(&cv, c);
		else
			convert_assistant(&cv, c);
	}
	json_free(messages);
	reasoning = NULL;
	text = NULL;
	tools = NULL;
	tc = NULL;
	sid = NULL;
	cache_key = NULL;
	include = NULL;
	max_uses = 0;
	parallel_off = false;
	if (d->rejected)
		goto fail;
	limit_breakpoints(&cv);
	json_set(out, "input", cv.input);
	cv.input = NULL;
	max_tokens = 0;
	if (json_get_int(req, "max_tokens", &max_tokens)) {
		if (max_tokens < MIN_OUTPUT_TOKENS) {
			degrade_approx(d, "max_tokens",
			    "raised to the Responses minimum of 16");
			max_tokens = MIN_OUTPUT_TOKENS;
		}
		json_set_int(out, "max_output_tokens", max_tokens);
	}
	if (ctx->stream)
		json_set_bool(out, "stream", true);
	if (!json_is_none(v = json_get(req, "temperature"))) {
		if (caps->supports_sampling)
			json_set(out, "temperature", json_dup(v));
		else
			degrade_drop(d, "temperature",
			    "the backend model rejects sampling parameters");
	}
	if (!json_is_none(v = json_get(req, "top_p"))) {
		if (caps->supports_sampling)
			json_set(out, "top_p", json_dup(v));
		else
			degrade_drop(d, "top_p",
			    "the backend model rejects sampling parameters");
	}
	if (!json_is_none(json_get(req, "top_k")))
		degrade_drop(d, "top_k", "Responses has no top_k");
	collect_stop_sequences(json_get(req, "stop_sequences"), ctx, d);
	if (!json_is_none(json_get(req, "cache_control")))
		degrade_approx(d, "cache_control",
		    "automatic caching is implicit on the Responses backend");
	reasoning = convert_thinking(&cv, req, ctx);
	text = convert_format(&cv, json_get(req, "output_config"));
	if (!json_is_none(v = json_get(req, "tools")) &&
	    (tools = convert_tools(&cv, v, &max_uses)) == NULL)
		goto fail;
	if (json_len(json_get(req, "mcp_servers")) > 0) {
		if (tools == NULL)
			tools = json_new_array();
		convert_mcp_servers(&cv, json_get(req, "mcp_servers"), tools);
	}
	if (!json_is_none(v = json_get(req, "tool_choice")))
		tc = convert_tool_choice(v, &parallel_off);
	convert_metadata(&cv, json_get(req, "metadata"), &sid, &cache_key);
	if (d->rejected)
		goto fail;
	if (reasoning != NULL)
		json_set(out, "reasoning", reasoning);
	if (text != NULL)
		json_set(out, "text", text);
	if (tools != NULL && json_len(tools) > 0) {
		json_set(out, "tools", tools);
		if (tc != NULL)
			json_set(out, "tool_choice", tc);
		if (parallel_off)
			json_set_bool(out, "parallel_tool_calls", false);
	} else {
		json_free(tools);
		json_free(tc);
	}
	if (max_uses > 0)
		json_set_int(out, "max_tool_calls", max_uses);
	if (sid != NULL)
		json_set(out, "safety_identifier", sid);
	if (cache_key != NULL)
		json_set(out, "prompt_cache_key", cache_key);
	if ((tier = json_get_str(req, "service_tier")) != NULL) {
		if (str_eq(tier, "auto"))
			json_set_str(out, "service_tier", "auto");
		else if (str_eq(tier, "standard_only"))
			json_set_str(out, "service_tier", "default");
		else
			degrade_drop(d, "service_tier", "unknown tier");
	}
	if (compaction != NULL)
		json_set(out, "context_management", compaction);
	json_set_bool(out, "store", false);
	if (caps->supports_encrypted_reasoning && caps->supports_reasoning) {
		/*
		 * With store: false OpenAI returns encrypted_content anyway;
		 * the include is a safeguard.
		 */
		include = json_set(out, "include", json_new_array());
		json_push(include, json_new_str("reasoning.encrypted_content"));
	}
	free((void *)cv.breakpoints);
	if (d->rejected) {
		json_free(out);
		return NULL;
	}
	return out;
fail:
	json_free(cv.input);
	json_free(reasoning);
	json_free(text);
	json_free(tools);
	json_free(tc);
	json_free(sid);
	json_free(cache_key);
	json_free(compaction);
	free((void *)cv.breakpoints);
	json_free(out);
	return NULL;
}

size_t
messages_strip_reasoning(struct json *converted)
{
	struct json *input;
	size_t i, n;

	input = json_get(converted, "input");
	n = 0;
	for (i = json_len(input); i > 0; i--) {
		if (json_is_str(json_get(input->kids[i - 1], "type"),
			"reasoning")) {
			json_free(json_take_at(input, i - 1));
			n++;
		}
	}
	return n;
}
