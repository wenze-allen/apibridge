/*
 * Direction 2 request conversion: Responses request to Messages
 * request.
 *
 * Responses items are flat; Anthropic wants alternating user and
 * assistant turns. Consecutive reasoning, assistant message, and call
 * items form one assistant message; consecutive outputs and user
 * messages form one user message, with every tool_result first. The
 * conversion is deterministic, because models that keep earlier
 * thinking check that system, tools, and earlier messages are
 * unchanged from turn to turn.
 */
#include <stdlib.h>
#include <string.h>

#include "carrier.h"
#include "codec.h"
#include "log.h"
#include "responses.h"
#include "tokens.h"
#include "util.h"

#define MAX_BREAKPOINTS	    4
#define MIN_THINKING_BUDGET 1024
#define MIN_COMPACT_TRIGGER 50000
#define INTERRUPTED_OUTPUT \
	"Tool call was interrupted before any output was recorded."
#define SYSTEM_TAG_OPEN	 "<system_message>\n"
#define SYSTEM_TAG_CLOSE "\n</system_message>"
/* Marks where reasoning was dropped; removed before the request goes out. */
#define DROPPED_THINKING "apibridge_dropped_thinking"

enum role {
	ROLE_USER,
	ROLE_ASSISTANT,
	ROLE_SYSTEM,
};

struct group {
	struct json *content; /* Anthropic content blocks */
	enum role role;
	bool repaired;
};

struct rconv {
	const struct model_caps *caps;
	const struct responses_opts *opts;
	struct responses_ctx *ctx;
	struct degrade *d;
	struct group *groups;
	size_t ngroups;
	size_t capgroups;
	struct json *system; /* text blocks for the top-level system */
	/* Text blocks of the last assistant message item, by part. */
	struct json **last_texts;
	size_t nlast_texts;
	bool leading; /* no user or assistant item seen yet */
};

static const char *const known_fields[] = { "model", "input", "instructions",
	"max_output_tokens", "stream", "temperature", "top_p", "reasoning",
	"text", "tools", "tool_choice", "parallel_tool_calls", "max_tool_calls",
	"safety_identifier", "user", "prompt_cache_key",
	"prompt_cache_retention", "service_tier", "metadata", "stream_options",
	"context_management", "truncation", "store", "previous_response_id",
	"include", "top_logprobs", "conversation", "background", "prompt" };

static const char *const hosted_tools[] = { "file_search", "code_interpreter",
	"image_generation", "computer_use_preview", "computer_use", "computer",
	"tool_search", "programmatic_tool_calling" };

void
responses_ctx_free(struct responses_ctx *ctx)
{
	size_t i;

	tool_names_free(&ctx->names);
	for (i = 0; i < ctx->nkinds; i++) {
		free(ctx->kinds[i].backend_name);
		free(ctx->kinds[i].client_name);
		free(ctx->kinds[i].namespace);
	}
	free(ctx->kinds);
	free(ctx->client_model);
	free(ctx->response_id);
	json_free(ctx->echo);
	json_free(ctx->input_items);
	json_free(ctx->system_items);
	json_free(ctx->allowed_tools);
	memset(ctx, 0, sizeof(*ctx));
}

const struct tool_kind_entry *
responses_tool_entry(const struct responses_ctx *ctx, const char *backend_name)
{
	size_t i;

	for (i = 0; i < ctx->nkinds; i++) {
		if (str_eq(ctx->kinds[i].backend_name, backend_name))
			return &ctx->kinds[i];
	}
	return NULL;
}

bool
responses_tool_allowed(const struct responses_ctx *ctx,
    const char *backend_name)
{
	size_t i;

	if (ctx->allowed_tools == NULL)
		return true;
	for (i = 0; i < json_len(ctx->allowed_tools); i++) {
		if (json_is_str(ctx->allowed_tools->kids[i], backend_name))
			return true;
	}
	return false;
}

enum tool_kind
responses_tool_kind(const struct responses_ctx *ctx, const char *backend_name)
{
	const struct tool_kind_entry *e;

	e = responses_tool_entry(ctx, backend_name);
	return e != NULL ? e->kind : TOOL_FUNCTION;
}

static void
add_kind(struct responses_ctx *ctx, const char *backend_name,
    enum tool_kind kind, const char *ns, const char *name)
{
	struct tool_kind_entry *e;

	ctx->kinds = xrealloc(ctx->kinds,
	    (ctx->nkinds + 1) * sizeof(*ctx->kinds));
	e = &ctx->kinds[ctx->nkinds++];
	e->backend_name = xstrdup(backend_name);
	e->client_name = name != NULL ? xstrdup(name) : NULL;
	e->namespace = ns != NULL ? xstrdup(ns) : NULL;
	e->kind = kind;
}

/*
 * A tool inside a namespace is declared to Anthropic as
 * <namespace>__<name>, through the name table.
 */
static char *
qualified_name(const char *ns, const char *name)
{
	struct buf b = BUF_INIT;

	if (ns != NULL && ns[0] != '\0')
		buf_addf(&b, "%s__", ns);
	buf_adds(&b, name != NULL ? name : "");
	return buf_detach(&b);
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

static void
add_block(struct rconv *rc, enum role role, struct json *block)
{
	struct group *g;

	if (role != ROLE_SYSTEM)
		rc->leading = false;
	if (rc->ngroups > 0 && rc->groups[rc->ngroups - 1].role == role) {
		json_push(rc->groups[rc->ngroups - 1].content, block);
		return;
	}
	if (rc->ngroups == rc->capgroups) {
		rc->capgroups = rc->capgroups == 0 ? 16 : rc->capgroups * 2;
		rc->groups = xrealloc(rc->groups,
		    rc->capgroups * sizeof(*rc->groups));
	}
	g = &rc->groups[rc->ngroups++];
	g->role = role;
	g->content = json_new_array();
	g->repaired = false;
	json_push(g->content, block);
}

static void
set_cache_control(struct json *block, const struct json *bp)
{
	struct json *cc;

	cc = json_set(block, "cache_control", json_new_object());
	json_set_str(cc, "type", "ephemeral");
	/* 30m becomes the 5-minute default; 12h becomes 1h. */
	if (json_is_str(json_get(bp, "ttl"), "12h"))
		json_set_str(cc, "ttl", "1h");
}

/* Splits a data: URI. Returns false when s is not one. */
static bool
parse_data_uri(const char *s, char **media_type, const char **data,
    bool *base64)
{
	const char *comma, *semi;

	if (!str_has_prefix(s, "data:") || (comma = strchr(s, ',')) == NULL)
		return false;
	semi = memchr(s + 5, ';', (size_t)(comma - s - 5));
	*base64 = semi != NULL && strncmp(semi, ";base64", 7) == 0;
	*media_type = xstrndup(s + 5,
	    (size_t)((semi != NULL ? semi : comma) - s - 5));
	*data = comma + 1;
	return true;
}

static struct json *
convert_image(struct rconv *rc, const struct json *part)
{
	const char *url, *data;
	struct json *b, *src;
	char *mt;
	bool b64;

	if (json_get_str(part, "file_id") != NULL) {
		degrade_reject(rc->d, "input.content.file_id",
		    "file_id images cannot be read by the Messages backend");
		return NULL;
	}
	url = json_get_str(part, "image_url");
	if (url == NULL) {
		degrade_reject(rc->d, "input.content.image_url",
		    "input_image: image_url is required");
		return NULL;
	}
	if (!json_is_none(json_get(part, "detail")) &&
	    !json_is_str(json_get(part, "detail"), "auto"))
		degrade_drop(rc->d, "input_image.detail",
		    "Anthropic has no image detail level");
	b = json_new_object();
	json_set_str(b, "type", "image");
	src = json_set(b, "source", json_new_object());
	if (parse_data_uri(url, &mt, &data, &b64)) {
		json_set_str(src, "type", "base64");
		json_set_str(src, "media_type", mt);
		json_set_str(src, "data", data);
		free(mt);
		if (!b64) {
			json_free(b);
			degrade_reject(rc->d, "input.content.image_url",
			    "image data URIs must be base64");
			return NULL;
		}
	} else {
		json_set_str(src, "type", "url");
		json_set_str(src, "url", url);
	}
	return b;
}

static bool
has_suffix(const char *s, const char *suffix)
{
	size_t n, m;

	if (s == NULL)
		return false;
	n = strlen(s);
	m = strlen(suffix);
	return n >= m && strcmp(s + n - m, suffix) == 0;
}

static struct json *
convert_file(struct rconv *rc, const struct json *part)
{
	const char *url, *data, *filename, *raw;
	struct json *b, *src;
	struct buf text = BUF_INIT;
	char *mt;
	bool b64;

	if (json_get_str(part, "file_id") != NULL) {
		degrade_reject(rc->d, "input.content.file_id",
		    "file_id files cannot be read by the Messages backend");
		return NULL;
	}
	filename = json_get_str(part, "filename");
	b = json_new_object();
	json_set_str(b, "type", "document");
	src = json_set(b, "source", json_new_object());
	if ((url = json_get_str(part, "file_url")) != NULL) {
		json_set_str(src, "type", "url");
		json_set_str(src, "url", url);
	} else if ((raw = json_get_str(part, "file_data")) != NULL) {
		mt = NULL;
		data = raw;
		b64 = true;
		if (!parse_data_uri(raw, &mt, &data, &b64)) {
			mt = xstrdup(has_suffix(filename, ".txt") ?
				"text/plain" :
				"application/pdf");
		}
		if (str_eq(mt, "application/pdf") && b64) {
			json_set_str(src, "type", "base64");
			json_set_str(src, "media_type", "application/pdf");
			json_set_str(src, "data", data);
		} else if (str_eq(mt, "text/plain") &&
		    (!b64 || base64_decode(&text, data, strlen(data)))) {
			json_set_str(src, "type", "text");
			json_set_str(src, "media_type", "text/plain");
			if (b64)
				json_set(src, "data",
				    json_new_strn(buf_str(&text), text.len));
			else
				json_set_str(src, "data", data);
		} else {
			degrade_reject(rc->d, "input.content.file_data",
			    "input_file media type %s is not supported; only "
			    "PDF and text/plain convert",
			    mt != NULL ? mt : "(unknown)");
			free(mt);
			buf_free(&text);
			json_free(b);
			return NULL;
		}
		free(mt);
		buf_free(&text);
	} else {
		json_free(b);
		degrade_reject(rc->d, "input.content",
		    "input_file needs file_data or file_url");
		return NULL;
	}
	if (filename != NULL)
		json_set_str(b, "title", filename);
	degrade_approx(rc->d, "input_file", "became a document block");
	return b;
}

/* Converts one user content part; returns NULL when dropped. */
static struct json *
convert_part(struct rconv *rc, const struct json *part, bool *audio)
{
	const char *type;
	const struct json *text, *bp;
	struct json *b;

	type = json_get_str(part, "type");
	if (str_eq(type, "input_text") || str_eq(type, "output_text") ||
	    str_eq(type, "text")) {
		if (!json_is(text = json_get(part, "text"), JSON_STRING))
			return NULL;
		b = text_block(text->str, text->len);
		if (!json_is_none(
			bp = json_get(part, "prompt_cache_breakpoint")))
			set_cache_control(b, bp);
		return b;
	}
	if (str_eq(type, "input_image"))
		return convert_image(rc, part);
	if (str_eq(type, "input_file"))
		return convert_file(rc, part);
	if (str_eq(type, "input_audio")) {
		*audio = true;
		degrade_drop(rc->d, "input_audio",
		    "the Messages backend takes no audio");
		return NULL;
	}
	degrade_drop(rc->d, type != NULL ? type : "content_part",
	    "unknown content part");
	return NULL;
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
convert_system_message(struct rconv *rc, const struct json *content)
{
	struct buf text = BUF_INIT;
	struct json *b;
	size_t i;

	if (json_is(content, JSON_STRING)) {
		b = text_block(content->str, content->len);
		if (rc->leading)
			json_push(rc->system, b);
		else
			add_block(rc, ROLE_SYSTEM, b);
		return;
	}
	for (i = 0; i < json_len(content); i++) {
		const struct json *p = content->kids[i];
		const struct json *t = json_get(p, "text");
		const struct json *bp;

		if (!json_is(t, JSON_STRING))
			continue;
		b = text_block(t->str, t->len);
		if (!json_is_none(bp = json_get(p, "prompt_cache_breakpoint")))
			set_cache_control(b, bp);
		if (rc->leading)
			json_push(rc->system, b);
		else
			add_block(rc, ROLE_SYSTEM, b);
	}
	buf_free(&text);
}

/* Adds a text block and remembers it, so citations can find it. */
static void
add_assistant_text(struct rconv *rc, const char *text, size_t len)
{
	struct json *b;

	b = text_block(text, len);
	add_block(rc, ROLE_ASSISTANT, b);
	rc->last_texts = (struct json **)xrealloc((void *)rc->last_texts,
	    (rc->nlast_texts + 1) * sizeof(*rc->last_texts));
	rc->last_texts[rc->nlast_texts++] = b;
}

static bool
convert_message(struct rconv *rc, const struct json *item)
{
	const struct json *content;
	const char *role;
	struct json *b;
	bool audio, any;
	size_t i;

	role = json_get_str(item, "role");
	content = json_get(item, "content");
	if (str_eq(role, "system") || str_eq(role, "developer")) {
		convert_system_message(rc, content);
		return true;
	}
	if (str_eq(role, "assistant")) {
		rc->nlast_texts = 0;
		if (json_is(content, JSON_STRING)) {
			add_assistant_text(rc, content->str, content->len);
			return true;
		}
		rc->last_texts = (struct json **)
		    xrealloc((void *)rc->last_texts,
			(json_len(content) + 1) * sizeof(*rc->last_texts));
		for (i = 0; i < json_len(content); i++) {
			const struct json *p = content->kids[i];
			const char *type = json_get_str(p, "type");
			const struct json *t;

			if (str_eq(type, "refusal") &&
			    json_is(t = json_get(p, "refusal"), JSON_STRING)) {
				degrade_approx(rc->d, "refusal",
				    "an assistant refusal became plain text");
				add_assistant_text(rc, t->str, t->len);
			} else if (json_is(t = json_get(p, "text"),
				       JSON_STRING)) {
				add_assistant_text(rc, t->str, t->len);
			} else {
				rc->last_texts[rc->nlast_texts++] = NULL;
			}
		}
		return true;
	}
	if (!str_eq(role, "user"))
		return degrade_reject(rc->d, "input.role",
		    "unknown message role %s", role != NULL ? role : "(none)");
	if (json_is(content, JSON_STRING)) {
		add_block(rc, ROLE_USER,
		    text_block(content->str, content->len));
		return true;
	}
	audio = false;
	any = false;
	for (i = 0; i < json_len(content); i++) {
		if ((b = convert_part(rc, content->kids[i], &audio)) == NULL) {
			if (rc->d->rejected)
				return false;
			continue;
		}
		add_block(rc, ROLE_USER, b);
		any = true;
	}
	/* CLIProxyAPI checks turn by turn: an audio-only turn is empty. */
	if (!any && audio)
		return degrade_reject(rc->d, "input.content",
		    "a user turn holds only audio, which the backend cannot "
		    "read");
	return true;
}

/*
 * Restores what the stream adapter carried in a reasoning item: blocks
 * with no Responses counterpart, in place, or the citations of a text
 * part of the preceding assistant message. Returns false for a
 * carrier of thinking.
 */
static bool
restore_carried(struct rconv *rc, const struct json *obj)
{
	const struct json *blocks, *cites;
	long long part;
	size_t i;

	if (json_is(blocks = json_get(obj, "blocks"), JSON_ARRAY)) {
		for (i = 0; i < blocks->nkids; i++) {
			if (json_get_str(blocks->kids[i], "type") != NULL)
				add_block(rc, ROLE_ASSISTANT,
				    json_dup(blocks->kids[i]));
		}
		return true;
	}
	if (!json_is(cites = json_get(obj, "citations"), JSON_ARRAY))
		return false;
	if (json_get_int(obj, "part", &part) && part >= 0 &&
	    (size_t)part < rc->nlast_texts && rc->last_texts[part] != NULL)
		json_set(rc->last_texts[part], "citations", json_dup(cites));
	else
		degrade_drop(rc->d, "citations",
		    "carried citations match no text part");
	return true;
}

static void
convert_reasoning(struct rconv *rc, const struct json *item)
{
	struct buf text = BUF_INIT;
	const char *sig, *data;
	struct json *obj, *b;

	obj = carrier_decode(json_get_str(item, "encrypted_content"));
	if (obj == NULL) {
		degrade_drop(rc->d, "reasoning",
		    "reasoning without the xlt1: carrier; a thinking "
		    "signature cannot be forged");
		b = json_new_object();
		json_set_str(b, "type", DROPPED_THINKING);
		add_block(rc, ROLE_ASSISTANT, b);
		return;
	}
	if (restore_carried(rc, obj)) {
		json_free(obj);
		return;
	}
	sig = json_get_str(obj, "signature");
	data = json_get_str(obj, "data");
	if (data != NULL) {
		b = json_new_object();
		json_set_str(b, "type", "redacted_thinking");
		json_set_str(b, "data", data);
		add_block(rc, ROLE_ASSISTANT, b);
	} else if (sig != NULL) {
		join_texts(&text, json_get(item, "summary"), "summary_text");
		if (text.len == 0)
			join_texts(&text, json_get(item, "content"),
			    "reasoning_text");
		b = json_new_object();
		json_set_str(b, "type", "thinking");
		json_set(b, "thinking",
		    json_new_strn(buf_str(&text), text.len));
		json_set_str(b, "signature", sig);
		add_block(rc, ROLE_ASSISTANT, b);
	} else {
		degrade_drop(rc->d, "reasoning", "empty reasoning carrier");
	}
	buf_free(&text);
	json_free(obj);
}

static struct json *
tool_use_block(struct rconv *rc, const char *call_id, const char *name,
    struct json *input)
{
	struct json *b;

	b = json_new_object();
	json_set_str(b, "type", "tool_use");
	json_set_str(b, "id", call_id != NULL ? call_id : "");
	json_set_str(b, "name",
	    tool_names_add(&rc->ctx->names, name != NULL ? name : ""));
	json_set(b, "input", input);
	return b;
}

static struct json *
parse_arguments(const char *args)
{
	struct json *v;

	v = args != NULL ? json_parse(args, strlen(args), NULL, 0) : NULL;
	if (!json_is(v, JSON_OBJECT)) {
		if (args != NULL && args[0] != '\0')
			log_warn("function_call arguments are not a JSON "
				 "object; using {}");
		json_free(v);
		return json_new_object();
	}
	return v;
}

/* Builds tool_result content from a Responses output value. */
static struct json *
tool_result_content(struct rconv *rc, const struct json *output)
{
	struct json *arr, *b;
	bool audio;
	size_t i;

	if (json_is(output, JSON_STRING))
		return json_dup(output);
	if (!json_is(output, JSON_ARRAY))
		return json_new_str("");
	arr = json_new_array();
	audio = false;
	for (i = 0; i < output->nkids; i++) {
		if ((b = convert_part(rc, output->kids[i], &audio)) != NULL)
			json_push(arr, b);
	}
	return arr;
}

static struct json *
tool_result_block(const char *call_id, struct json *content, bool is_error)
{
	struct json *b;

	b = json_new_object();
	json_set_str(b, "type", "tool_result");
	json_set_str(b, "tool_use_id", call_id != NULL ? call_id : "");
	json_set(b, "content", content);
	if (is_error)
		json_set_bool(b, "is_error", true);
	return b;
}

static struct json *
shell_output_text(const struct json *output)
{
	struct buf text = BUF_INIT;
	struct json *s;
	size_t i;

	if (json_is(output, JSON_STRING))
		return json_dup(output);
	for (i = 0; i < json_len(output); i++) {
		const struct json *o = output->kids[i];
		const struct json *outcome = json_get(o, "outcome");
		const char *v;
		long long code;

		if (i > 0)
			buf_addc(&text, '\n');
		if (json_is_str(json_get(outcome, "type"), "timeout"))
			buf_adds(&text, "outcome: timeout\n");
		else if (json_get_int(outcome, "exit_code", &code))
			buf_addf(&text, "exit_code: %lld\n", code);
		if ((v = json_get_str(o, "stdout")) != NULL && v[0] != '\0')
			buf_addf(&text, "stdout:\n%s\n", v);
		if ((v = json_get_str(o, "stderr")) != NULL && v[0] != '\0')
			buf_addf(&text, "stderr:\n%s\n", v);
	}
	s = json_new_strn(buf_str(&text), text.len);
	buf_free(&text);
	return s;
}

static void
copy_member(struct json *dst, const char *dkey, const struct json *src,
    const char *skey)
{
	const struct json *v;

	if (!json_is_none(v = json_get(src, skey)))
		json_set(dst, dkey, json_dup(v));
}

static bool
convert_item(struct rconv *rc, const struct json *item)
{
	const char *type, *call_id;
	const struct json *action;
	struct json *input;

	type = json_get_str(item, "type");
	if (type == NULL && json_get_str(item, "role") != NULL)
		type = "message";
	call_id = json_get_str(item, "call_id");
	if (str_eq(type, "message"))
		return convert_message(rc, item);
	if (str_eq(type, "reasoning")) {
		convert_reasoning(rc, item);
	} else if (str_eq(type, "function_call")) {
		char *name = qualified_name(json_get_str(item, "namespace"),
		    json_get_str(item, "name"));

		add_block(rc, ROLE_ASSISTANT,
		    tool_use_block(rc, call_id, name,
			parse_arguments(json_get_str(item, "arguments"))));
		free(name);
	} else if (str_eq(type, "function_call_output") ||
	    str_eq(type, "custom_tool_call_output") ||
	    str_eq(type, "local_shell_call_output")) {
		if (call_id == NULL)
			call_id = json_get_str(item, "id");
		add_block(rc, ROLE_USER,
		    tool_result_block(call_id,
			tool_result_content(rc, json_get(item, "output")),
			json_is_str(json_get(item, "status"), "incomplete")));
	} else if (str_eq(type, "custom_tool_call")) {
		char *name = qualified_name(json_get_str(item, "namespace"),
		    json_get_str(item, "name"));

		input = json_new_object();
		copy_member(input, "input", item, "input");
		add_block(rc, ROLE_ASSISTANT,
		    tool_use_block(rc, call_id, name, input));
		free(name);
	} else if (str_eq(type, "local_shell_call")) {
		action = json_get(item, "action");
		input = json_new_object();
		copy_member(input, "command", action, "command");
		copy_member(input, "workdir", action, "working_directory");
		copy_member(input, "timeout_ms", action, "timeout_ms");
		copy_member(input, "env", action, "env");
		add_block(rc, ROLE_ASSISTANT,
		    tool_use_block(rc, call_id, "local_shell", input));
	} else if (str_eq(type, "shell_call")) {
		action = json_get(item, "action");
		input = json_new_object();
		copy_member(input, "commands", action, "commands");
		copy_member(input, "timeout_ms", action, "timeout_ms");
		copy_member(input, "max_output_length", action,
		    "max_output_length");
		add_block(rc, ROLE_ASSISTANT,
		    tool_use_block(rc, call_id, "shell", input));
	} else if (str_eq(type, "shell_call_output")) {
		add_block(rc, ROLE_USER,
		    tool_result_block(call_id,
			shell_output_text(json_get(item, "output")), false));
	} else if (str_eq(type, "apply_patch_call")) {
		action = json_get(item, "operation");
		input = json_new_object();
		copy_member(input, "type", action, "type");
		copy_member(input, "path", action, "path");
		copy_member(input, "diff", action, "diff");
		add_block(rc, ROLE_ASSISTANT,
		    tool_use_block(rc, call_id, "apply_patch", input));
	} else if (str_eq(type, "apply_patch_call_output")) {
		const struct json *out = json_get(item, "output");

		add_block(rc, ROLE_USER,
		    tool_result_block(call_id,
			json_is(out, JSON_STRING) ? json_dup(out) :
						    json_new_str(""),
			json_is_str(json_get(item, "status"), "failed")));
	} else if (str_eq(type, "compaction")) {
		degrade_drop(rc->d, "compaction",
		    "an OpenAI compaction item cannot be decrypted");
	} else {
		degrade_drop(rc->d, type != NULL ? type : "input_item",
		    "hosted tool records have no Messages counterpart");
	}
	return !rc->d->rejected;
}

/* Turns an orphaned tool_result into plain user text. */
static struct json *
orphan_text(const struct json *result)
{
	const struct json *content;
	struct buf text = BUF_INIT;
	struct json *b;
	size_t i;

	content = json_get(result, "content");
	buf_addf(&text, "[output of tool call %s]\n",
	    json_get_str(result, "tool_use_id") != NULL ?
		json_get_str(result, "tool_use_id") :
		"?");
	if (json_is(content, JSON_STRING)) {
		buf_add(&text, content->str, content->len);
	} else {
		for (i = 0; i < json_len(content); i++) {
			const struct json *t = json_get(content->kids[i],
			    "text");

			if (json_is(t, JSON_STRING))
				buf_add(&text, t->str, t->len);
		}
	}
	b = text_block(buf_str(&text), text.len);
	buf_free(&text);
	return b;
}

static bool
id_in(const struct json *ids, const char *id)
{
	size_t i;

	for (i = 0; i < json_len(ids); i++) {
		if (json_is_str(ids->kids[i], id))
			return true;
	}
	return false;
}

static void
insert_group(struct rconv *rc, size_t at, enum role role)
{
	if (rc->ngroups == rc->capgroups) {
		rc->capgroups = rc->capgroups == 0 ? 16 : rc->capgroups * 2;
		rc->groups = xrealloc(rc->groups,
		    rc->capgroups * sizeof(*rc->groups));
	}
	memmove(&rc->groups[at + 1], &rc->groups[at],
	    (rc->ngroups - at) * sizeof(*rc->groups));
	rc->groups[at].role = role;
	rc->groups[at].content = json_new_array();
	rc->groups[at].repaired = false;
	rc->ngroups++;
}

/*
 * Tool pairing repair, after CLIProxyAPI. Every tool_use needs a
 * tool_result in the next user message, before any other block.
 * Explicit call IDs are reserved first, so an ID-less output cannot
 * take a call that a later output names. Outputs matching no call
 * become plain text; calls with no output get an error marker. When
 * several outputs name the same call, the first one wins and the rest
 * become plain text.
 */
static void
repair_pairing(struct rconv *rc)
{
	struct json *reserved;
	size_t i, j, k;

	reserved = json_new_array();
	for (i = 0; i < rc->ngroups; i++) {
		const struct json *c = rc->groups[i].content;

		for (j = 0; j < json_len(c); j++) {
			const char *id = json_get_str(c->kids[j],
			    "tool_use_id");

			if (json_is_str(json_get(c->kids[j], "type"),
				"tool_result") &&
			    id != NULL && id[0] != '\0')
				json_push(reserved, json_new_str(id));
		}
	}
	for (i = 0; i < rc->ngroups; i++) {
		struct json *uses, *results, *rest, *next;

		if (rc->groups[i].role != ROLE_ASSISTANT)
			continue;
		uses = json_new_array();
		for (j = 0; j < json_len(rc->groups[i].content); j++) {
			const struct json *b = rc->groups[i].content->kids[j];

			if (json_is_str(json_get(b, "type"), "tool_use"))
				json_push(uses,
				    json_new_str(json_get_str(b, "id") != NULL ?
					    json_get_str(b, "id") :
					    ""));
		}
		if (json_len(uses) == 0) {
			json_free(uses);
			continue;
		}
		if (i + 1 >= rc->ngroups || rc->groups[i + 1].role != ROLE_USER)
			insert_group(rc, i + 1, ROLE_USER);
		next = rc->groups[i + 1].content;
		rc->groups[i + 1].repaired = true;
		results = json_new_array();
		for (j = 0; j < json_len(uses); j++)
			json_push(results, json_new_null());
		rest = json_new_array();
		while (json_len(next) > 0) {
			struct json *b = json_take_at(next, 0);
			const char *id = json_get_str(b, "tool_use_id");
			bool placed = false;

			if (json_is_str(json_get(b, "type"), "tool_result") &&
			    id != NULL && id[0] != '\0') {
				for (k = 0; k < json_len(uses); k++) {
					if (json_is_str(uses->kids[k], id) &&
					    results->kids[k]->type ==
						JSON_NULL) {
						json_free(
						    json_take_at(results, k));
						json_insert(results, k, b);
						placed = true;
						break;
					}
				}
			}
			if (!placed)
				json_push(rest, b);
		}
		/* ID-less outputs go to unreserved calls in order. */
		for (k = 0; k < json_len(uses); k++) {
			if (results->kids[k]->type != JSON_NULL ||
			    id_in(reserved, uses->kids[k]->str))
				continue;
			for (j = 0; j < json_len(rest); j++) {
				const struct json *b = rest->kids[j];
				const char *id = json_get_str(b, "tool_use_id");

				if (json_is_str(json_get(b, "type"),
					"tool_result") &&
				    (id == NULL || id[0] == '\0')) {
					struct json *r = json_take_at(rest, j);

					json_set_str(r, "tool_use_id",
					    uses->kids[k]->str);
					json_free(json_take_at(results, k));
					json_insert(results, k, r);
					log_warn("paired an output without a "
						 "call_id with call %s",
					    uses->kids[k]->str);
					degrade_approx(rc->d, "tool_pairing",
					    "tool calls and outputs were repaired");
					break;
				}
			}
		}
		for (k = 0; k < json_len(uses); k++) {
			if (results->kids[k]->type != JSON_NULL)
				continue;
			log_warn("call %s has no output; adding an "
				 "interruption marker",
			    uses->kids[k]->str);
			degrade_approx(rc->d, "tool_pairing",
			    "tool calls and outputs were repaired");
			json_free(json_take_at(results, k));
			json_insert(results, k,
			    tool_result_block(uses->kids[k]->str,
				json_new_str(INTERRUPTED_OUTPUT), true));
		}
		while (json_len(results) > 0)
			json_push(next, json_take_at(results, 0));
		while (json_len(rest) > 0) {
			struct json *b = json_take_at(rest, 0);

			if (json_is_str(json_get(b, "type"), "tool_result")) {
				log_warn("output for call %s matches no call; "
					 "sending it as text",
				    json_get_str(b, "tool_use_id") != NULL ?
					json_get_str(b, "tool_use_id") :
					"?");
				degrade_approx(rc->d, "tool_pairing",
				    "tool calls and outputs were repaired");
				json_push(next, orphan_text(b));
				json_free(b);
			} else {
				json_push(next, b);
			}
		}
		json_free(results);
		json_free(rest);
		json_free(uses);
	}
	for (i = 0; i < rc->ngroups; i++) {
		struct json *c = rc->groups[i].content;

		if (rc->groups[i].role != ROLE_USER || rc->groups[i].repaired)
			continue;
		for (j = 0; j < json_len(c); j++) {
			struct json *t;

			if (!json_is_str(json_get(c->kids[j], "type"),
				"tool_result"))
				continue;
			log_warn("output for call %s follows no call; sending "
				 "it as text",
			    json_get_str(c->kids[j], "tool_use_id") != NULL ?
				json_get_str(c->kids[j], "tool_use_id") :
				"?");
			degrade_approx(rc->d, "tool_pairing",
			    "tool calls and outputs were repaired");
			t = orphan_text(c->kids[j]);
			json_free(json_take_at(c, j));
			json_insert(c, j, t);
		}
	}
	json_free(reserved);
}

static void
merge_groups(struct rconv *rc)
{
	size_t i, w;

	w = 0;
	for (i = 0; i < rc->ngroups; i++) {
		if (json_len(rc->groups[i].content) == 0) {
			json_free(rc->groups[i].content);
			continue;
		}
		if (w > 0 && rc->groups[w - 1].role == rc->groups[i].role &&
		    rc->groups[i].role != ROLE_SYSTEM) {
			while (json_len(rc->groups[i].content) > 0)
				json_push(rc->groups[w - 1].content,
				    json_take_at(rc->groups[i].content, 0));
			json_free(rc->groups[i].content);
			continue;
		}
		rc->groups[w++] = rc->groups[i];
	}
	rc->ngroups = w;
}

static struct json *
tagged_system_text(const struct json *content)
{
	struct buf text = BUF_INIT;
	struct json *b;
	size_t i;

	buf_adds(&text, SYSTEM_TAG_OPEN);
	for (i = 0; i < json_len(content); i++) {
		const struct json *t = json_get(content->kids[i], "text");

		if (i > 0)
			buf_addc(&text, '\n');
		if (json_is(t, JSON_STRING))
			buf_add(&text, t->str, t->len);
	}
	buf_adds(&text, SYSTEM_TAG_CLOSE);
	b = text_block(buf_str(&text), text.len);
	buf_free(&text);
	return b;
}

/*
 * A system or developer message after the start of the conversation
 * stays a system message where the model supports it and the position
 * is legal: after a user turn and before an assistant turn or the end.
 * Elsewhere it becomes tagged text in the neighboring user turn.
 * Hoisting it to the top-level system would change the prefix.
 */
static void
place_system_groups(struct rconv *rc)
{
	size_t i;

	for (i = 0; i < rc->ngroups; i++) {
		struct group *g = &rc->groups[i];
		struct json *t;

		if (g->role != ROLE_SYSTEM)
			continue;
		if (rc->caps->supports_mid_system && i > 0 &&
		    rc->groups[i - 1].role == ROLE_USER &&
		    (i + 1 == rc->ngroups ||
			rc->groups[i + 1].role == ROLE_ASSISTANT))
			continue;
		t = tagged_system_text(g->content);
		degrade_approx(rc->d, "input.system",
		    "a mid-conversation system message became tagged user "
		    "text");
		json_free(g->content);
		g->content = json_new_array();
		if (i + 1 < rc->ngroups &&
		    rc->groups[i + 1].role == ROLE_USER) {
			json_insert(rc->groups[i + 1].content, 0, t);
		} else if (i > 0 && rc->groups[i - 1].role == ROLE_USER) {
			json_push(rc->groups[i - 1].content, t);
		} else {
			g->role = ROLE_USER;
			json_push(g->content, t);
		}
	}
}

/* Keeps the last allowed cache_control markers. */
static void
limit_breakpoints(struct rconv *rc, const struct json *messages, size_t allowed)
{
	struct json **marks;
	size_t i, j, n, cap;

	marks = NULL;
	n = 0;
	cap = 0;
	for (i = 0; i <= json_len(messages); i++) {
		const struct json *c = i == 0 ?
		    rc->system :
		    json_get(messages->kids[i - 1], "content");

		for (j = 0; j < json_len(c); j++) {
			if (json_get(c->kids[j], "cache_control") == NULL)
				continue;
			if (n == cap) {
				cap = cap == 0 ? 8 : cap * 2;
				marks = (struct json **)xrealloc((void *)marks,
				    cap * sizeof(*marks));
			}
			marks[n++] = c->kids[j];
		}
	}
	if (n > allowed) {
		for (i = 0; i < n - allowed; i++)
			json_del(marks[i], "cache_control");
		degrade_drop(rc->d, "prompt_cache_breakpoint",
		    "more breakpoints than Anthropic allows; kept the last");
	}
	free((void *)marks);
}

static bool
is_thinking_block(const struct json *b)
{
	const char *t = json_get_str(b, "type");

	return str_eq(t, "thinking") || str_eq(t, "redacted_thinking");
}

static bool
is_dropped_marker(const struct json *b)
{
	return json_is_str(json_get(b, "type"), DROPPED_THINKING);
}

/*
 * Kept thinking must stay contiguous: the oldest, the newest, or all
 * of it may go, but not a segment in the middle. When reasoning was
 * dropped where later thinking is kept, every thinking block before
 * that gap goes too, leaving the newest contiguous run.
 */
static void
keep_thinking_contiguous(struct rconv *rc)
{
	size_t i, j, gap_group, gap_block;
	bool gap, kept_after, removed, before;

	gap = false;
	kept_after = false;
	gap_group = 0;
	gap_block = 0;
	for (i = rc->ngroups; i > 0 && !gap; i--) {
		const struct json *c = rc->groups[i - 1].content;

		for (j = json_len(c); j > 0; j--) {
			const struct json *b = c->kids[j - 1];

			if (is_thinking_block(b)) {
				kept_after = true;
			} else if (is_dropped_marker(b) && kept_after) {
				gap = true;
				gap_group = i - 1;
				gap_block = j - 1;
				break;
			}
		}
	}
	removed = false;
	for (i = 0; i < rc->ngroups; i++) {
		struct json *c = rc->groups[i].content;

		for (j = json_len(c); j > 0; j--) {
			const struct json *b = c->kids[j - 1];

			before = gap &&
			    (i < gap_group ||
				(i == gap_group && j - 1 < gap_block));
			if (is_dropped_marker(b) ||
			    (before && is_thinking_block(b))) {
				if (is_thinking_block(b))
					removed = true;
				json_free(json_take_at(c, j - 1));
			}
		}
	}
	if (removed)
		degrade_drop(rc->d, "reasoning",
		    "thinking before a dropped reasoning item was removed so "
		    "the kept thinking stays contiguous");
}

static bool
is_thinking_only(const struct json *content)
{
	size_t i;

	for (i = 0; i < json_len(content); i++) {
		const char *t = json_get_str(content->kids[i], "type");

		if (!str_eq(t, "thinking") && !str_eq(t, "redacted_thinking"))
			return false;
	}
	return true;
}

static struct json *
build_messages(struct rconv *rc)
{
	struct json *messages, *m;
	size_t i;

	place_system_groups(rc);
	merge_groups(rc);
	repair_pairing(rc);
	keep_thinking_contiguous(rc);
	merge_groups(rc);
	if (rc->ngroups > 0 &&
	    rc->groups[rc->ngroups - 1].role == ROLE_ASSISTANT &&
	    is_thinking_only(rc->groups[rc->ngroups - 1].content)) {
		degrade_drop(rc->d, "reasoning",
		    "reasoning items at the end of the input were dropped");
		json_free(rc->groups[--rc->ngroups].content);
	}
	if (rc->ngroups == 0) {
		degrade_reject(rc->d, "input",
		    "input: at least one user message is required");
		return NULL;
	}
	if (rc->groups[rc->ngroups - 1].role == ROLE_ASSISTANT) {
		degrade_reject(rc->d, "input",
		    "input ends with an assistant message; prefill is not "
		    "supported by the Messages backend");
		return NULL;
	}
	messages = json_new_array();
	for (i = 0; i < rc->ngroups; i++) {
		m = json_push(messages, json_new_object());
		json_set_str(m, "role",
		    rc->groups[i].role == ROLE_USER	     ? "user" :
			rc->groups[i].role == ROLE_ASSISTANT ? "assistant" :
							       "system");
		json_set(m, "content", rc->groups[i].content);
		rc->groups[i].content = NULL;
	}
	rc->ngroups = 0;
	return messages;
}

static void
load_history(struct rconv *rc)
{
	const struct json *hist;
	size_t i, j;

	hist = rc->opts != NULL ? rc->opts->history_messages : NULL;
	if (rc->opts != NULL && rc->opts->history_system != NULL) {
		for (i = 0; i < json_len(rc->opts->history_system); i++)
			json_push(rc->system,
			    json_dup(rc->opts->history_system->kids[i]));
	}
	for (i = 0; i < json_len(hist); i++) {
		const struct json *m = json_at(hist, i);
		const char *role = json_get_str(m, "role");
		const struct json *c = json_get(m, "content");
		enum role r = str_eq(role, "assistant") ? ROLE_ASSISTANT :
		    str_eq(role, "system")		? ROLE_SYSTEM :
							  ROLE_USER;

		if (json_is(c, JSON_STRING)) {
			add_block(rc, r, text_block(c->str, c->len));
			continue;
		}
		for (j = 0; j < json_len(c); j++)
			add_block(rc, r, json_dup(c->kids[j]));
	}
	/* Scan for names already used in the history. */
	for (i = 0; i < rc->ngroups; i++) {
		const struct json *c = rc->groups[i].content;

		for (j = 0; j < json_len(c); j++) {
			const char *n = json_get_str(c->kids[j], "name");

			if (n != NULL &&
			    json_is_str(json_get(c->kids[j], "type"),
				"tool_use"))
				tool_names_add(&rc->ctx->names, n);
		}
	}
	if (rc->ngroups > 0)
		rc->leading = false;
}

static const char *
custom_description(const struct json *t, struct buf *out)
{
	const struct json *format;
	const char *desc, *syntax, *def;

	desc = json_get_str(t, "description");
	if (desc != NULL)
		buf_adds(out, desc);
	format = json_get(t, "format");
	if (json_is_str(json_get(format, "type"), "grammar")) {
		syntax = json_get_str(format, "syntax");
		def = json_get_str(format, "definition");
		if (def != NULL) {
			if (out->len > 0)
				buf_adds(out, "\n\n");
			buf_addf(out,
			    "The input must follow this %s grammar:\n%s",
			    syntax != NULL ? syntax : "", def);
		}
	}
	return buf_str(out);
}

static struct json *
string_prop(const char *desc)
{
	struct json *p;

	p = json_new_object();
	json_set_str(p, "type", "string");
	if (desc != NULL)
		json_set_str(p, "description", desc);
	return p;
}

static struct json *
array_prop(const char *desc)
{
	struct json *p, *items;

	p = json_new_object();
	json_set_str(p, "type", "array");
	items = json_set(p, "items", json_new_object());
	json_set_str(items, "type", "string");
	json_set_str(p, "description", desc);
	return p;
}

static struct json *
int_prop(const char *desc)
{
	struct json *p;

	p = json_new_object();
	json_set_str(p, "type", "integer");
	json_set_str(p, "description", desc);
	return p;
}

static struct json *
schema_object(struct json **props, const char *const *required,
    size_t nrequired)
{
	struct json *s, *req;
	size_t i;

	s = json_new_object();
	json_set_str(s, "type", "object");
	*props = json_set(s, "properties", json_new_object());
	req = json_set(s, "required", json_new_array());
	for (i = 0; i < nrequired; i++)
		json_push(req, json_new_str(required[i]));
	return s;
}

static struct json *
synthesized_tool(enum tool_kind kind)
{
	static const char *const cmd_req[] = { "command" };
	static const char *const cmds_req[] = { "commands" };
	static const char *const patch_req[] = { "type", "path" };
	struct json *t, *props, *schema, *op, *values;

	t = json_new_object();
	switch (kind) {
	case TOOL_LOCAL_SHELL:
		json_set_str(t, "name", "local_shell");
		json_set_str(t, "description",
		    "Runs a command on the user's machine.");
		schema = schema_object(&props, cmd_req, 1);
		json_set(props, "command",
		    array_prop("The program and its arguments."));
		json_set(props, "workdir",
		    string_prop("The working directory."));
		json_set(props, "timeout_ms",
		    int_prop("Time limit in milliseconds."));
		break;
	case TOOL_SHELL:
		json_set_str(t, "name", "shell");
		json_set_str(t, "description",
		    "Runs shell commands on the user's machine, in order.");
		schema = schema_object(&props, cmds_req, 1);
		json_set(props, "commands",
		    array_prop("Shell commands to run in order."));
		json_set(props, "timeout_ms",
		    int_prop("Time limit in milliseconds."));
		json_set(props, "max_output_length",
		    int_prop("Output length limit in characters."));
		break;
	default:
		json_set_str(t, "name", "apply_patch");
		json_set_str(t, "description",
		    "Creates, updates, or deletes a file. diff is a V4A diff "
		    "for create_file and update_file.");
		schema = schema_object(&props, patch_req, 2);
		op = json_set(props, "type", string_prop(NULL));
		values = json_set(op, "enum", json_new_array());
		json_push(values, json_new_str("create_file"));
		json_push(values, json_new_str("update_file"));
		json_push(values, json_new_str("delete_file"));
		json_set(props, "path", string_prop("Path of the file."));
		json_set(props, "diff", string_prop("The V4A diff."));
		break;
	}
	json_set(t, "input_schema", schema);
	return t;
}

static struct json *
convert_web_search(struct rconv *rc, const struct json *t, long long max_uses,
    bool *have)
{
	const struct json *loc, *domains;
	struct json *ws, *l;
	size_t i;

	if (json_get_bool(t, "external_web_access", true) == false) {
		degrade_drop(rc->d, "web_search",
		    "external_web_access is false, so no search tool was sent");
		return NULL;
	}
	if (!rc->caps->supports_web_search) {
		degrade_drop(rc->d, "web_search",
		    "the backend model has no web search tool");
		return NULL;
	}
	ws = json_new_object();
	json_set_str(ws, "type", "web_search_20250305");
	json_set_str(ws, "name", "web_search");
	domains = json_get(json_get(t, "filters"), "allowed_domains");
	if (json_is(domains, JSON_ARRAY))
		json_set(ws, "allowed_domains", json_dup(domains));
	loc = json_get(t, "user_location");
	if (json_is(loc, JSON_OBJECT)) {
		static const char *const keys[] = { "city", "region", "country",
			"timezone" };

		l = json_set(ws, "user_location", json_new_object());
		json_set_str(l, "type", "approximate");
		for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
			copy_member(l, keys[i], loc, keys[i]);
	}
	if (max_uses > 0)
		json_set_int(ws, "max_uses", max_uses);
	if (!json_is_none(json_get(t, "search_context_size")))
		degrade_drop(rc->d, "web_search.search_context_size",
		    "Anthropic web search has no context size");
	degrade_approx(rc->d, "web_search",
	    "became Anthropic web_search_20250305");
	*have = true;
	return ws;
}

static bool
convert_mcp(struct rconv *rc, const struct json *t, struct json *servers)
{
	const struct json *approval, *allowed;
	struct json *s;
	const char *v;

	approval = json_get(t, "require_approval");
	if (!json_is_str(approval, "never"))
		return degrade_reject(rc->d, "tools.require_approval",
		    "mcp tools need require_approval: never; the Messages "
		    "backend cannot pause for approval");
	if (json_get_str(t, "connector_id") != NULL)
		return degrade_reject(rc->d, "tools.connector_id",
		    "OpenAI connectors have no Messages counterpart");
	s = json_push(servers, json_new_object());
	json_set_str(s, "type", "url");
	v = json_get_str(t, "server_url");
	json_set_str(s, "url", v != NULL ? v : "");
	v = json_get_str(t, "server_label");
	json_set_str(s, "name", v != NULL ? v : "mcp");
	if ((v = json_get_str(t, "authorization")) != NULL)
		json_set_str(s, "authorization_token", v);
	allowed = json_get(t, "allowed_tools");
	if (json_is(allowed, JSON_ARRAY)) {
		struct json *tc = json_set(s, "tool_configuration",
		    json_new_object());

		json_set(tc, "allowed_tools", json_dup(allowed));
	}
	degrade_approx(rc->d, "mcp", "became an Anthropic mcp_servers entry");
	return true;
}

static bool
is_hosted(const char *type)
{
	size_t i;

	for (i = 0; i < sizeof(hosted_tools) / sizeof(hosted_tools[0]); i++) {
		if (str_eq(type, hosted_tools[i]))
			return true;
	}
	return str_has_prefix(type, "computer");
}

/* Declares a function tool, inside namespace ns when ns is not NULL. */
static bool
convert_function_tool(struct rconv *rc, const struct json *in, const char *ns,
    struct json *out)
{
	const struct json *params, *strict, *d;
	const char *name, *bname;
	struct json *t, *s;
	char *qualified;

	if ((name = json_get_str(in, "name")) == NULL)
		return degrade_reject(rc->d, "tools.name",
		    "a function tool needs a name");
	qualified = qualified_name(ns, name);
	bname = tool_names_add(&rc->ctx->names, qualified);
	free(qualified);
	t = json_push(out, json_new_object());
	json_set_str(t, "name", bname);
	if (json_is(d = json_get(in, "description"), JSON_STRING))
		json_set(t, "description", json_dup(d));
	params = json_get(in, "parameters");
	if (json_is(params, JSON_OBJECT)) {
		json_set(t, "input_schema", json_dup(params));
	} else {
		s = json_set(t, "input_schema", json_new_object());
		json_set_str(s, "type", "object");
		json_set(s, "properties", json_new_object());
	}
	strict = json_get(in, "strict");
	if (json_is(strict, JSON_BOOL) && strict->boolean)
		json_set_bool(t, "strict", true);
	add_kind(rc->ctx, bname, TOOL_FUNCTION, ns, name);
	return true;
}

/* Declares a free-form custom tool as a tool with one string input. */
static bool
convert_custom_tool(struct rconv *rc, const struct json *in, const char *ns,
    struct json *out)
{
	static const char *const req[] = { "input" };
	struct json *t, *props, *schema;
	struct buf desc = BUF_INIT;
	const char *name, *bname;
	char *qualified;

	if ((name = json_get_str(in, "name")) == NULL)
		return degrade_reject(rc->d, "tools.name",
		    "a custom tool needs a name");
	qualified = qualified_name(ns, name);
	bname = tool_names_add(&rc->ctx->names, qualified);
	free(qualified);
	t = json_push(out, json_new_object());
	json_set_str(t, "name", bname);
	custom_description(in, &desc);
	if (desc.len > 0)
		json_set(t, "description",
		    json_new_strn(buf_str(&desc), desc.len));
	buf_free(&desc);
	schema = schema_object(&props, req, 1);
	json_set(props, "input", string_prop("The free-form tool input."));
	json_set(t, "input_schema", schema);
	add_kind(rc->ctx, bname, TOOL_CUSTOM, ns, name);
	degrade_approx(rc->d, "tools.custom",
	    "a custom tool became a JSON tool with one string input; the "
	    "grammar is not enforced");
	return true;
}

/*
 * A namespace groups tools. Each member becomes one Anthropic tool, in
 * order, named <namespace>__<name>.
 */
static bool
convert_namespace(struct rconv *rc, const struct json *in, struct json *out)
{
	const struct json *members;
	const char *ns;
	size_t i;
	bool ok;

	if ((ns = json_get_str(in, "name")) == NULL)
		return degrade_reject(rc->d, "tools.name",
		    "a namespace tool needs a name");
	members = json_get(in, "tools");
	ok = true;
	for (i = 0; i < json_len(members) && ok; i++) {
		const struct json *m = members->kids[i];
		const char *type = json_get_str(m, "type");

		if (str_eq(type, "function"))
			ok = convert_function_tool(rc, m, ns, out);
		else if (str_eq(type, "custom"))
			ok = convert_custom_tool(rc, m, ns, out);
		else
			degrade_drop(rc->d, "namespace.tools",
			    "only function and custom tools are supported "
			    "inside a namespace");
	}
	return ok;
}

static struct json *
convert_tools(struct rconv *rc, const struct json *tools, long long max_uses,
    struct json **servers, bool *have_search)
{
	struct json *out, *t;
	size_t i;
	bool ok;

	out = json_new_array();
	*servers = json_new_array();
	ok = true;
	for (i = 0; i < json_len(tools) && ok; i++) {
		const struct json *in = tools->kids[i];
		const char *type = json_get_str(in, "type");

		if (str_eq(type, "function")) {
			ok = convert_function_tool(rc, in, NULL, out);
		} else if (str_eq(type, "custom")) {
			ok = convert_custom_tool(rc, in, NULL, out);
		} else if (str_eq(type, "namespace")) {
			ok = convert_namespace(rc, in, out);
		} else if (str_eq(type, "local_shell") ||
		    str_eq(type, "shell") || str_eq(type, "apply_patch")) {
			enum tool_kind k = str_eq(type, "local_shell") ?
			    TOOL_LOCAL_SHELL :
			    str_eq(type, "shell") ? TOOL_SHELL :
						    TOOL_APPLY_PATCH;

			t = json_push(out, synthesized_tool(k));
			tool_names_add(&rc->ctx->names,
			    json_get_str(t, "name"));
			add_kind(rc->ctx, json_get_str(t, "name"), k, NULL,
			    NULL);
			degrade_approx(rc->d, type,
			    "a client-executed tool became a custom tool with "
			    "a synthesized schema");
		} else if (str_has_prefix(type, "web_search")) {
			if ((t = convert_web_search(rc, in, max_uses,
				 have_search)) != NULL)
				json_push(out, t);
		} else if (str_eq(type, "mcp")) {
			ok = convert_mcp(rc, in, *servers);
		} else if (is_hosted(type)) {
			ok = degrade_reject(rc->d, "tools.type",
			    "tools[%zu].type %s: hosted tools cannot run on the "
			    "Messages backend",
			    i, type);
		} else {
			degrade_drop(rc->d, type != NULL ? type : "tool",
			    "unknown tool type");
		}
	}
	return out;
}

static bool
tool_declared(const struct json *tools, const char *name)
{
	size_t i;

	for (i = 0; i < json_len(tools); i++) {
		if (json_is_str(json_get(tools->kids[i], "name"), name))
			return true;
	}
	return false;
}

static struct json *
forced_choice(struct rconv *rc, struct json *choice)
{
	if (rc->caps->supports_forced_tool)
		return choice;
	json_free(choice);
	if (rc->opts != NULL && rc->opts->reject_forced_tool) {
		degrade_reject(rc->d, "tool_choice",
		    "the backend model rejects forced tool use");
		return NULL;
	}
	degrade_approx(rc->d, "tool_choice",
	    "the backend model rejects forced tool use; used auto");
	choice = json_new_object();
	json_set_str(choice, "type", "auto");
	return choice;
}

/* Records the backend names that tool_choice.allowed_tools permits. */
static void
record_allowed_tools(struct rconv *rc, const struct json *tools)
{
	struct json *allowed;
	size_t i;

	allowed = json_new_array();
	for (i = 0; i < json_len(tools); i++) {
		const struct json *t = tools->kids[i];
		const char *type = json_get_str(t, "type");
		const char *name = json_get_str(t, "name");
		char *qualified;

		if ((str_eq(type, "function") || str_eq(type, "custom")) &&
		    name != NULL) {
			qualified = qualified_name(json_get_str(t, "namespace"),
			    name);
			json_push(allowed,
			    json_new_str(
				tool_names_add(&rc->ctx->names, qualified)));
			free(qualified);
		} else if (str_has_prefix(type, "web_search")) {
			json_push(allowed, json_new_str("web_search"));
		} else if (str_eq(type, "local_shell") ||
		    str_eq(type, "shell") || str_eq(type, "apply_patch")) {
			json_push(allowed, json_new_str(type));
		}
	}
	json_free(rc->ctx->allowed_tools);
	rc->ctx->allowed_tools = allowed;
}

static struct json *
convert_tool_choice(struct rconv *rc, const struct json *tc,
    const struct json *tools)
{
	struct json *out;
	const char *type, *name, *bname;

	out = json_new_object();
	if (json_is(tc, JSON_STRING)) {
		if (json_is_str(tc, "none")) {
			json_set_str(out, "type", "none");
		} else if (json_is_str(tc, "required")) {
			json_set_str(out, "type", "any");
			return forced_choice(rc, out);
		} else {
			json_set_str(out, "type", "auto");
		}
		return out;
	}
	type = json_get_str(tc, "type");
	name = json_get_str(tc, "name");
	if ((str_eq(type, "function") || str_eq(type, "custom")) &&
	    name != NULL) {
		char *qualified = qualified_name(json_get_str(tc, "namespace"),
		    name);

		bname = tool_names_add(&rc->ctx->names, qualified);
		free(qualified);
		if (!tool_declared(tools, bname)) {
			json_free(out);
			degrade_reject(rc->d, "tool_choice.name",
			    "tool_choice names %s, which is not in tools",
			    name);
			return NULL;
		}
		json_set_str(out, "type", "tool");
		json_set_str(out, "name", bname);
		return forced_choice(rc, out);
	}
	if (str_eq(type, "allowed_tools")) {
		/*
		 * Filtering the tool list would change the prefix, so the
		 * full list stays and the stream adapter checks the calls.
		 */
		degrade_approx(rc->d, "tool_choice.allowed_tools",
		    "kept the full tool list; calls are checked instead");
		record_allowed_tools(rc, json_get(tc, "tools"));
		if (json_is_str(json_get(tc, "mode"), "required")) {
			json_set_str(out, "type", "any");
			return forced_choice(rc, out);
		}
		json_set_str(out, "type", "auto");
		return out;
	}
	degrade_approx(rc->d, "tool_choice", "unsupported choice; used auto");
	json_set_str(out, "type", "auto");
	return out;
}

/* Maps reasoning to thinking and output_config.effort. */
static void
convert_reasoning_param(struct rconv *rc, const struct json *req,
    long long max_tokens, struct json *out, struct json *output_config)
{
	const struct json *r, *summary;
	const char *effort;
	struct json *thinking;
	enum effort want, got;
	long long budget;
	int e;

	r = json_get(req, "reasoning");
	if (json_is_none(r))
		return;
	if (!json_is_none(json_get(r, "context")) ||
	    !json_is_none(json_get(r, "mode")))
		degrade_drop(rc->d, "reasoning.context",
		    "Anthropic has no reasoning context or mode");
	effort = json_get_str(r, "effort");
	summary = json_get(r, "summary");
	if (json_is_none(summary))
		summary = json_get(r, "generate_summary");
	if (rc->caps->thinking_mode == THINKING_NONE) {
		degrade_drop(rc->d, "reasoning",
		    "the backend model does not think");
		return;
	}
	want = EFFORT_MEDIUM;
	if (effort != NULL) {
		if ((e = effort_parse(effort)) < 0)
			degrade_drop(rc->d, "reasoning.effort",
			    "unknown effort level");
		else
			want = (enum effort)e;
	}
	if (want == EFFORT_NONE) {
		if (rc->caps->can_disable_thinking) {
			thinking = json_set(out, "thinking", json_new_object());
			json_set_str(thinking, "type", "disabled");
			return;
		}
		degrade_approx(rc->d, "reasoning.effort",
		    "the model cannot turn thinking off; used low");
		want = EFFORT_LOW;
	} else if (want == EFFORT_MINIMAL) {
		degrade_approx(rc->d, "reasoning.effort", "minimal became low");
		want = EFFORT_LOW;
	}
	got = caps_nearest_effort(rc->caps, want, true);
	if (got != want)
		degrade_approx(rc->d, "reasoning.effort",
		    "the backend model lacks the requested level");
	if (rc->caps->thinking_mode == THINKING_ENABLED) {
		budget = rc->caps->thinking_budget[got];
		if (budget < MIN_THINKING_BUDGET)
			budget = MIN_THINKING_BUDGET;
		if (max_tokens <= MIN_THINKING_BUDGET) {
			degrade_approx(rc->d, "reasoning",
			    "max_output_tokens leaves no room for thinking");
			return;
		}
		if (budget >= max_tokens)
			budget = max_tokens - 1;
		thinking = json_set(out, "thinking", json_new_object());
		json_set_str(thinking, "type", "enabled");
		json_set_int(thinking, "budget_tokens", budget);
	} else {
		thinking = json_set(out, "thinking", json_new_object());
		json_set_str(thinking, "type", "adaptive");
		json_set_str(output_config, "effort", effort_name(got));
	}
	if (rc->caps->prefix_mismatch_drop_block) {
		/*
		 * A model that checks the prefix of kept thinking drops the
		 * blocks that fail the check instead of returning 400.
		 */
		struct json *bb = json_set(thinking, "block_binding",
		    json_new_object());

		json_set_str(bb, "prefix_mismatch_behavior", "drop_block");
	}
	rc->ctx->summarized = !json_is_none(summary) &&
	    !json_is_str(summary, "none");
	if (rc->caps->supports_thinking_display) {
		/* Omitting the summary cuts the time to first token. */
		json_set_str(thinking, "display",
		    rc->ctx->summarized ? "summarized" : "omitted");
	}
}

static void
convert_format(struct rconv *rc, const struct json *text,
    struct json *output_config)
{
	const struct json *format, *schema;
	const char *type;
	struct json *f, *s;

	if (!json_is_none(json_get(text, "verbosity")))
		degrade_drop(rc->d, "text.verbosity",
		    "mapping it to effort would collide with reasoning.effort");
	format = json_get(text, "format");
	type = json_get_str(format, "type");
	if (str_eq(type, "json_schema")) {
		f = json_set(output_config, "format", json_new_object());
		json_set_str(f, "type", "json_schema");
		schema = json_get(format, "schema");
		json_set(f, "schema",
		    schema != NULL ? json_dup(schema) : json_new_object());
	} else if (str_eq(type, "json_object")) {
		f = json_set(output_config, "format", json_new_object());
		json_set_str(f, "type", "json_schema");
		s = json_set(f, "schema", json_new_object());
		json_set_str(s, "type", "object");
		degrade_approx(rc->d, "text.format",
		    "json_object became a json_schema of type object");
	}
}

static bool
validate(struct rconv *rc, const struct json *req)
{
	const struct json *v, *include;
	long long n;
	size_t i;

	if (!json_is(req, JSON_OBJECT))
		return degrade_reject(rc->d, NULL,
		    "the request body must be a JSON object");
	if (json_get_str(req, "model") == NULL)
		return degrade_reject(rc->d, "model", "model: field required");
	v = json_get(req, "input");
	if (!json_is(v, JSON_STRING) && !json_is(v, JSON_ARRAY))
		return degrade_reject(rc->d, "input",
		    "input: expected a string or an array of items");
	if (!json_is_none(json_get(req, "conversation")))
		return degrade_reject(rc->d, "conversation",
		    "conversations are not implemented");
	if (json_get_bool(req, "background", false))
		return degrade_reject(rc->d, "background",
		    "background responses are not implemented");
	if (!json_is_none(json_get(req, "prompt")))
		return degrade_reject(rc->d, "prompt",
		    "stored prompts are not implemented");
	if (json_get_int(req, "top_logprobs", &n) && n > 0)
		return degrade_reject(rc->d, "top_logprobs",
		    "Anthropic returns no logprobs");
	include = json_get(req, "include");
	for (i = 0; i < json_len(include); i++) {
		if (json_is_str(include->kids[i],
			"message.output_text.logprobs"))
			return degrade_reject(rc->d, "include",
			    "Anthropic returns no logprobs");
	}
	for (i = 0; i < req->nkids; i++) {
		size_t k;
		bool known = false;

		for (k = 0; k < sizeof(known_fields) / sizeof(known_fields[0]);
		    k++) {
			if (str_eq(req->kids[i]->key, known_fields[k]))
				known = true;
		}
		if (!known)
			degrade_drop(rc->d, req->kids[i]->key, "unknown field");
	}
	return !rc->d->rejected;
}

/* Known members of each input item, content part, and tool type. */
struct key_list {
	const char *type;
	const char *keys;
};

static const struct key_list item_keys[] = {
	{ "message", "type role content id status phase" },
	{ "reasoning", "type id summary encrypted_content content status" },
	{ "function_call", "type id call_id name arguments status namespace" },
	{ "function_call_output", "type id call_id output status" },
	{ "custom_tool_call", "type id call_id name input namespace status" },
	{ "custom_tool_call_output", "type id call_id output status" },
	{ "local_shell_call", "type id call_id action status" },
	{ "local_shell_call_output", "type id call_id output status" },
	{ "shell_call", "type id call_id action status" },
	{ "shell_call_output",
	    "type id call_id output max_output_length status" },
	{ "apply_patch_call", "type id call_id operation status" },
	{ "apply_patch_call_output", "type id call_id output status" },
	{ "item_reference", "type id" },
};

static const struct key_list part_keys[] = {
	{ "input_text", "type text prompt_cache_breakpoint" },
	{ "output_text", "type text annotations logprobs" },
	{ "input_image", "type image_url file_id detail" },
	{ "input_file", "type file_data file_url file_id filename" },
	{ "refusal", "type refusal" },
};

static const struct key_list tool_keys[] = {
	{ "function", "type name description parameters strict" },
	{ "custom", "type name description format" },
	{ "namespace", "type name tools" },
	{ "mcp",
	    "type server_label server_url require_approval authorization "
	    "allowed_tools connector_id" },
	{ "local_shell", "type" },
	{ "shell", "type" },
	{ "apply_patch", "type" },
};

#define NKEYS(table) (sizeof(table) / sizeof((table)[0]))

/* Checks obj against the table entry for its type, if there is one. */
static void
check_typed(struct degrade *d, const struct json *obj, const char *type,
    const char *where, const struct key_list *table, size_t n)
{
	struct buf field = BUF_INIT;
	size_t k;

	for (k = 0; k < n; k++) {
		if (!str_eq(type, table[k].type))
			continue;
		buf_addf(&field, "%s.%s", where, type);
		degrade_unknown(d, obj, buf_str(&field), table[k].keys);
		break;
	}
	buf_free(&field);
}

static void
check_parts(struct degrade *d, const struct json *parts)
{
	size_t i;

	for (i = 0; i < json_len(parts); i++)
		check_typed(d, parts->kids[i],
		    json_get_str(parts->kids[i], "type"), "content", part_keys,
		    NKEYS(part_keys));
}

static void
check_tool(struct degrade *d, const struct json *t, const char *where)
{
	const char *type = json_get_str(t, "type");
	const struct json *members;
	size_t i;

	if (str_has_prefix(type, "web_search")) {
		degrade_unknown(d, t, "tools.web_search",
		    "type filters user_location search_context_size "
		    "external_web_access");
		return;
	}
	check_typed(d, t, type, where, tool_keys, NKEYS(tool_keys));
	if (str_eq(type, "namespace")) {
		members = json_get(t, "tools");
		for (i = 0; i < json_len(members); i++)
			check_tool(d, members->kids[i], "tools.namespace");
	}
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

	v = json_get(req, "input");
	for (i = 0; i < json_len(v); i++) {
		const struct json *item = v->kids[i];
		const char *type = json_get_str(item, "type");

		if (type == NULL && json_get_str(item, "role") != NULL)
			type = "message";
		check_typed(d, item, type, "input", item_keys,
		    NKEYS(item_keys));
		if (str_eq(type, "message"))
			check_parts(d, json_get(item, "content"));
		else if (has_suffix(type, "_output"))
			check_parts(d, json_get(item, "output"));
	}
	v = json_get(req, "tools");
	for (i = 0; i < json_len(v); i++)
		check_tool(d, v->kids[i], "tools");
	degrade_unknown(d, json_get(req, "reasoning"), "reasoning",
	    "effort summary generate_summary context mode");
	degrade_unknown(d, json_get(req, "text"), "text", "format verbosity");
	degrade_unknown(d, json_get(req, "tool_choice"), "tool_choice",
	    "type name mode tools namespace");
}

/* Resolves item_reference items and normalizes input to an array. */
static struct json *
normalize_input(struct rconv *rc, const struct json *input)
{
	struct json *items, *m, *parts, *p, *resolved;
	size_t i;

	items = json_new_array();
	if (json_is(input, JSON_STRING)) {
		m = json_push(items, json_new_object());
		json_set_str(m, "type", "message");
		json_set_str(m, "role", "user");
		parts = json_set(m, "content", json_new_array());
		p = json_push(parts, json_new_object());
		json_set_str(p, "type", "input_text");
		json_set(p, "text", json_dup(input));
		return items;
	}
	for (i = 0; i < json_len(input); i++) {
		const struct json *item = input->kids[i];
		const char *id;

		if (!json_is_str(json_get(item, "type"), "item_reference")) {
			json_push(items, json_dup(item));
			continue;
		}
		id = json_get_str(item, "id");
		resolved = id != NULL && rc->opts != NULL &&
			rc->opts->lookup != NULL ?
		    rc->opts->lookup(rc->opts->lookup_arg, id) :
		    NULL;
		if (resolved == NULL) {
			degrade_reject(rc->d, "input.item_reference",
			    "item_reference %s is not in the store",
			    id != NULL ? id : "(no id)");
			json_free(items);
			return NULL;
		}
		degrade_approx(rc->d, "item_reference",
		    "resolved from the local store");
		json_push(items, resolved);
	}
	return items;
}

static struct json *
build_echo(const struct json *req)
{
	static const char *const keys[] = { "instructions", "max_output_tokens",
		"max_tool_calls", "parallel_tool_calls", "previous_response_id",
		"prompt_cache_key", "reasoning", "safety_identifier",
		"service_tier", "store", "temperature", "text", "tool_choice",
		"tools", "top_p", "truncation", "user", "metadata" };
	struct json *echo, *v;
	size_t i;

	echo = json_new_object();
	for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		v = json_get(req, keys[i]);
		json_set(echo, keys[i],
		    v != NULL ? json_dup(v) : json_new_null());
	}
	return echo;
}

static long long
request_estimate(const struct json *out)
{
	return tokens_estimate(json_get(out, "system")) +
	    tokens_estimate(json_get(out, "tools")) +
	    tokens_estimate(json_get(out, "messages"));
}

/*
 * truncation: auto without compaction drops the oldest turns until the
 * estimated input and max_tokens fit the context window. A turn is cut
 * whole, so no tool_result loses its tool_use, and the last user turn
 * always stays.
 */
static void
drop_oldest_turns(struct rconv *rc, struct json *out)
{
	struct json *messages;
	long long budget, max_tokens;
	size_t dropped, last_user, i;

	messages = json_get(out, "messages");
	max_tokens = 0;
	json_get_int(out, "max_tokens", &max_tokens);
	budget = rc->caps->context_window - max_tokens;
	last_user = 0;
	for (i = 0; i < json_len(messages); i++) {
		if (json_is_str(json_get(messages->kids[i], "role"), "user"))
			last_user = i;
	}
	dropped = 0;
	while (budget > 0 && request_estimate(out) > budget && last_user > 0) {
		/* Cut up to the next user turn that starts a fresh exchange. */
		do {
			json_free(json_take_at(messages, 0));
			dropped++;
			last_user--;
		} while (last_user > 0 &&
		    (!json_is_str(json_get(messages->kids[0], "role"),
			 "user") ||
			json_is_str(json_get(json_at(json_get(messages->kids[0],
							 "content"),
						 0),
					"type"),
			    "tool_result")));
	}
	if (dropped > 0) {
		log_info("truncation: dropped the oldest %zu messages",
		    dropped);
		degrade_approx(rc->d, "truncation",
		    "dropped the oldest turns to fit the context window");
	}
}

static void
convert_misc(struct rconv *rc, const struct json *req, struct json *out,
    bool have_search)
{
	const struct json *v;
	const char *s, *tier;
	struct json *md, *cm, *edits, *e, *trig;
	long long n;

	if (!json_is_none(v = json_get(req, "temperature"))) {
		if (rc->caps->supports_sampling)
			json_set(out, "temperature", json_dup(v));
		else
			degrade_drop(rc->d, "temperature",
			    "new Claude models reject sampling parameters");
	}
	if (!json_is_none(v = json_get(req, "top_p"))) {
		if (rc->caps->supports_sampling)
			json_set(out, "top_p", json_dup(v));
		else
			degrade_drop(rc->d, "top_p",
			    "new Claude models reject sampling parameters");
	}
	if (json_get_int(req, "max_tool_calls", &n) && !have_search)
		degrade_drop(rc->d, "max_tool_calls",
		    "only web search has a use limit");
	s = json_get_str(req, "safety_identifier");
	if (s == NULL)
		s = json_get_str(req, "user");
	if (s != NULL) {
		md = json_set(out, "metadata", json_new_object());
		json_set_str(md, "user_id", s);
	}
	if (!json_is_none(json_get(req, "prompt_cache_key")))
		degrade_drop(rc->d, "prompt_cache_key",
		    "automatic cache_control handles caching instead");
	if (!json_is_none(json_get(req, "prompt_cache_retention")))
		degrade_drop(rc->d, "prompt_cache_retention",
		    "no Anthropic counterpart");
	if ((tier = json_get_str(req, "service_tier")) != NULL) {
		if (str_eq(tier, "default")) {
			json_set_str(out, "service_tier", "standard_only");
		} else {
			if (!str_eq(tier, "auto"))
				degrade_approx(rc->d, "service_tier",
				    "this tier has no counterpart; used auto");
			json_set_str(out, "service_tier", "auto");
		}
	}
	if (json_len(json_get(req, "metadata")) > 0)
		degrade_drop(rc->d, "metadata",
		    "Anthropic metadata carries only user_id");
	if (!json_is_none(json_get(req, "stream_options")))
		degrade_drop(rc->d, "stream_options", "no counterpart");
	n = 0;
	v = json_get(req, "context_management");
	if (json_is(v, JSON_ARRAY)) {
		size_t i;

		for (i = 0; i < v->nkids; i++) {
			if (json_is_str(json_get(v->kids[i], "type"),
				"compaction"))
				json_get_int(v->kids[i], "compact_threshold",
				    &n);
			else
				degrade_drop(rc->d, "context_management",
				    "unknown context management entry");
		}
	}
	if (json_is_str(json_get(req, "truncation"), "auto") && n == 0) {
		if (rc->caps->auto_compact_threshold > 0)
			n = rc->caps->auto_compact_threshold;
		else if (rc->caps->context_window > 0)
			drop_oldest_turns(rc, out);
		else
			degrade_drop(rc->d, "truncation",
			    "the capability table gives neither a compaction "
			    "threshold nor a context window");
	}
	if (n > 0) {
		/* Anthropic's trigger must be at least 50,000 tokens. */
		if (n < MIN_COMPACT_TRIGGER)
			n = MIN_COMPACT_TRIGGER;
		cm = json_set(out, "context_management", json_new_object());
		edits = json_set(cm, "edits", json_new_array());
		e = json_push(edits, json_new_object());
		json_set_str(e, "type", "compact_20260112");
		trig = json_set(e, "trigger", json_new_object());
		json_set_str(trig, "type", "input_tokens");
		json_set_int(trig, "value", n);
		degrade_approx(rc->d, "context_management",
		    "compaction became compact_20260112");
	}
}

struct json *
responses_convert_request(const struct json *req, const char *backend_model,
    const struct model_caps *caps, const struct responses_opts *opts,
    struct responses_ctx *ctx, struct degrade *d)
{
	struct rconv rc;
	struct json *out, *items, *messages, *tools, *servers, *tc, *oc,
	    *system;
	const struct json *v;
	long long max_tokens, max_uses;
	bool have_search;
	size_t i, first;

	memset(&rc, 0, sizeof(rc));
	rc.caps = caps;
	rc.opts = opts;
	rc.ctx = ctx;
	rc.d = d;
	rc.leading = true;
	if (!validate(&rc, req))
		return NULL;
	check_nested_fields(req, d);
	if (d->rejected)
		return NULL;
	ctx->client_model = xstrdup(json_get_str(req, "model"));
	ctx->stream = json_get_bool(req, "stream", false);
	ctx->store = json_get_bool(req, "store", true);
	ctx->echo = build_echo(req);
	if ((items = normalize_input(&rc, json_get(req, "input"))) == NULL)
		return NULL;
	ctx->input_items = items;
	rc.system = json_new_array();
	if (json_is(v = json_get(req, "instructions"), JSON_STRING) &&
	    v->len > 0)
		json_push(rc.system, text_block(v->str, v->len));
	load_history(&rc);
	max_uses = 0;
	json_get_int(req, "max_tool_calls", &max_uses);
	have_search = false;
	tools = convert_tools(&rc, json_get(req, "tools"), max_uses, &servers,
	    &have_search);
	for (i = 0; i < items->nkids && !d->rejected; i++)
		convert_item(&rc, items->kids[i]);
	messages = d->rejected ? NULL : build_messages(&rc);
	for (i = 0; i < rc.ngroups; i++)
		json_free(rc.groups[i].content);
	free(rc.groups);
	free((void *)rc.last_texts);
	if (messages == NULL) {
		json_free(tools);
		json_free(servers);
		json_free(rc.system);
		return NULL;
	}
	/*
	 * The store keeps the system text that came from input items; the
	 * instructions of one turn do not carry over to the next.
	 */
	ctx->system_items = json_new_array();
	first = json_is(v = json_get(req, "instructions"), JSON_STRING) &&
		v->len > 0 ?
	    1 :
	    0;
	for (i = first; i < json_len(rc.system); i++)
		json_push(ctx->system_items, json_dup(rc.system->kids[i]));
	limit_breakpoints(&rc, messages,
	    caps->supports_auto_cache ? MAX_BREAKPOINTS - 1 : MAX_BREAKPOINTS);
	out = json_new_object();
	json_set_str(out, "model", backend_model);
	max_tokens = caps->default_max_tokens;
	if (!json_get_int(req, "max_output_tokens", &max_tokens) ||
	    max_tokens < 1)
		max_tokens = caps->default_max_tokens;
	json_set_int(out, "max_tokens", max_tokens);
	system = rc.system;
	if (json_len(system) == 1 &&
	    json_get(system->kids[0], "cache_control") == NULL) {
		json_set(out, "system", json_take(system->kids[0], "text"));
		json_free(system);
	} else if (json_len(system) > 0) {
		json_set(out, "system", system);
	} else {
		json_free(system);
	}
	json_set(out, "messages", messages);
	if (ctx->stream)
		json_set_bool(out, "stream", true);
	oc = json_new_object();
	convert_reasoning_param(&rc, req, max_tokens, out, oc);
	convert_format(&rc, json_get(req, "text"), oc);
	if (json_len(oc) > 0)
		json_set(out, "output_config", oc);
	else
		json_free(oc);
	tc = NULL;
	if (json_len(tools) > 0) {
		if (!json_is_none(v = json_get(req, "tool_choice")))
			tc = convert_tool_choice(&rc, v, tools);
		if (!json_get_bool(req, "parallel_tool_calls", true) &&
		    !json_is_str(json_get(tc, "type"), "none")) {
			if (tc == NULL) {
				tc = json_new_object();
				json_set_str(tc, "type", "auto");
			}
			json_set_bool(tc, "disable_parallel_tool_use", true);
		}
		json_set(out, "tools", tools);
		if (tc != NULL)
			json_set(out, "tool_choice", tc);
	} else {
		json_free(tools);
	}
	if (json_len(servers) > 0)
		json_set(out, "mcp_servers", servers);
	else
		json_free(servers);
	convert_misc(&rc, req, out, have_search);
	if (caps->supports_auto_cache) {
		/* Responses clients expect automatic prompt caching. */
		struct json *cc = json_set(out, "cache_control",
		    json_new_object());

		json_set_str(cc, "type", "ephemeral");
	}
	if (d->rejected) {
		json_free(out);
		return NULL;
	}
	return out;
}

struct json *
responses_error(const char *type, const char *message, const char *param,
    const char *code)
{
	struct json *e, *inner;

	e = json_new_object();
	inner = json_set(e, "error", json_new_object());
	json_set_str(inner, "message", message);
	json_set_str(inner, "type", type);
	json_set(inner, "param",
	    param != NULL ? json_new_str(param) : json_new_null());
	json_set(inner, "code",
	    code != NULL ? json_new_str(code) : json_new_null());
	return e;
}

struct json *
responses_error_from_backend(long status, const char *body, size_t len,
    int *status_out)
{
	struct json *parsed, *e;
	const char *msg, *atype, *type;
	struct buf text = BUF_INIT;

	parsed = json_parse(body, len, NULL, 0);
	msg = json_get_str(json_get(parsed, "error"), "message");
	atype = json_get_str(json_get(parsed, "error"), "type");
	if (msg == NULL) {
		buf_addf(&text, "backend returned HTTP %ld", status);
		if (len > 0 && parsed == NULL) {
			buf_adds(&text, ": ");
			buf_add(&text, body,
			    utf8_floor(body, len > 300 ? 300 : len));
		}
		msg = buf_str(&text);
	}
	*status_out = (int)status;
	if (status == 529 || str_eq(atype, "overloaded_error"))
		*status_out = 503;
	if (*status_out == 429)
		type = "rate_limit_error";
	else if (*status_out == 401)
		type = "authentication_error";
	else if (*status_out >= 500)
		type = "server_error";
	else
		type = "invalid_request_error";
	e = responses_error(type, msg, NULL, atype);
	buf_free(&text);
	json_free(parsed);
	return e;
}
