/*
 * Reversible tool name table. Anthropic tool names match
 * ^[a-zA-Z0-9_-]{1,64}$; Responses names may be longer or qualified
 * by a namespace. A valid name stays as it is. Any other name becomes
 * its sanitized first 53 bytes, an underscore, and the first 10 hex
 * digits of its SHA-256. The mapping depends only on the name, so the
 * table rebuilds to the same result from the same request.
 */
#ifndef TOOL_NAMES_H
#define TOOL_NAMES_H

#include <stdbool.h>
#include <stddef.h>

struct tool_names {
	char **client;
	char **backend;
	size_t len;
	size_t cap;
};

void tool_names_init(struct tool_names *t);
void tool_names_free(struct tool_names *t);
bool tool_name_valid(const char *name);
/* Returns the backend name for a client name and records the pair. */
const char *tool_names_add(struct tool_names *t, const char *name);
/* Returns the client name for a backend name, or the name itself. */
const char *tool_names_client(const struct tool_names *t, const char *backend);

#endif
