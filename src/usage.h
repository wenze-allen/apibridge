/*
 * Usage and cache accounting. Responses input_tokens includes cache
 * hits; Anthropic input_tokens does not, and reports cache reads and
 * writes in two separate fields.
 *
 * A missing field, null, and 0 are three different cases. A missing
 * or null count is omitted from the output, so a streaming client
 * keeps the count it already has; only a real 0 becomes 0.
 */
#ifndef USAGE_H
#define USAGE_H

#include "json.h"

/* Responses usage to Anthropic usage. */
struct json *usage_to_messages(const struct json *u);
/* Anthropic usage to Responses usage. */
struct json *usage_to_responses(const struct json *u);
/* Overrides acc with every non-null field of u, recursively. */
void usage_merge(struct json *acc, const struct json *u);
/* Adds every integer field of u into acc, recursively. */
void usage_add(struct json *acc, const struct json *u);

#endif
