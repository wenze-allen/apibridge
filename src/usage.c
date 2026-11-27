#include "usage.h"

static bool
get_count(const struct json *obj, const char *key, long long *out)
{
	return json_get_int(obj, key, out);
}

struct json *
usage_to_messages(const struct json *u)
{
	const struct json *in_d, *out_d;
	long long input, cached, written, output, reasoning, n;
	bool has_cached, has_written;
	struct json *r, *d;

	r = json_new_object();
	if (!json_is(u, JSON_OBJECT))
		return r;
	in_d = json_get(u, "input_tokens_details");
	out_d = json_get(u, "output_tokens_details");
	has_cached = get_count(in_d, "cached_tokens", &cached);
	has_written = get_count(in_d, "cache_write_tokens", &written);
	if (get_count(u, "input_tokens", &input)) {
		n = input - (has_cached ? cached : 0) -
		    (has_written ? written : 0);
		json_set_int(r, "input_tokens", n < 0 ? 0 : n);
	}
	if (has_written)
		json_set_int(r, "cache_creation_input_tokens", written);
	if (has_cached)
		json_set_int(r, "cache_read_input_tokens", cached);
	if (get_count(u, "output_tokens", &output))
		json_set_int(r, "output_tokens", output);
	if (get_count(out_d, "reasoning_tokens", &reasoning)) {
		if (get_count(u, "output_tokens", &output) &&
		    reasoning > output)
			reasoning = output;
		d = json_set(r, "output_tokens_details", json_new_object());
		json_set_int(d, "thinking_tokens", reasoning);
	}
	return r;
}

struct json *
usage_to_responses(const struct json *u)
{
	long long input, creation, read, output, thinking, total_in;
	bool has_input, has_creation, has_read, has_output, has_thinking;
	struct json *r, *d;

	r = json_new_object();
	if (!json_is(u, JSON_OBJECT))
		return r;
	has_input = get_count(u, "input_tokens", &input);
	has_creation = get_count(u, "cache_creation_input_tokens", &creation);
	has_read = get_count(u, "cache_read_input_tokens", &read);
	has_output = get_count(u, "output_tokens", &output);
	has_thinking = get_count(json_get(u, "output_tokens_details"),
	    "thinking_tokens", &thinking);
	total_in = 0;
	if (has_input || has_creation || has_read) {
		/*
		 * The 5-minute and 1-hour counts inside cache_creation are a
		 * breakdown of cache_creation_input_tokens, not extra tokens.
		 */
		total_in = (has_input ? input : 0) +
		    (has_creation ? creation : 0) + (has_read ? read : 0);
		json_set_int(r, "input_tokens", total_in);
	}
	if (has_read || has_creation) {
		d = json_set(r, "input_tokens_details", json_new_object());
		if (has_read)
			json_set_int(d, "cached_tokens", read);
		if (has_creation)
			json_set_int(d, "cache_write_tokens", creation);
	}
	if (has_output)
		json_set_int(r, "output_tokens", output);
	if (has_thinking) {
		d = json_set(r, "output_tokens_details", json_new_object());
		json_set_int(d, "reasoning_tokens", thinking);
	}
	if ((has_input || has_creation || has_read) && has_output)
		json_set_int(r, "total_tokens", total_in + output);
	return r;
}

void
usage_merge(struct json *acc, const struct json *u)
{
	size_t i;

	if (!json_is(acc, JSON_OBJECT) || !json_is(u, JSON_OBJECT))
		return;
	for (i = 0; i < u->nkids; i++) {
		const struct json *v = u->kids[i];
		struct json *cur;

		if (v->type == JSON_NULL)
			continue;
		cur = json_get(acc, v->key);
		if (v->type == JSON_OBJECT && json_is(cur, JSON_OBJECT))
			usage_merge(cur, v);
		else
			json_set(acc, v->key, json_dup(v));
	}
}

void
usage_add(struct json *acc, const struct json *u)
{
	long long a, b;
	size_t i;

	if (!json_is(acc, JSON_OBJECT) || !json_is(u, JSON_OBJECT))
		return;
	for (i = 0; i < u->nkids; i++) {
		const struct json *v = u->kids[i];
		struct json *cur;

		if (v->type == JSON_NULL)
			continue;
		cur = json_get(acc, v->key);
		if (v->type == JSON_OBJECT && json_is(cur, JSON_OBJECT))
			usage_add(cur, v);
		else if (json_int_value(v, &b) && json_int_value(cur, &a))
			json_set_int(acc, v->key, a + b);
		else if (cur == NULL)
			json_set(acc, v->key, json_dup(v));
	}
}
