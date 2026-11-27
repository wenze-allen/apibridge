#include <stdlib.h>
#include <string.h>

#include "codec.h"
#include "tool_names.h"
#include "util.h"

#define NAME_MAX_LEN	64
#define NAME_PREFIX_LEN 53
#define NAME_HASH_HEX	10

void
tool_names_init(struct tool_names *t)
{
	memset(t, 0, sizeof(*t));
}

void
tool_names_free(struct tool_names *t)
{
	size_t i;

	for (i = 0; i < t->len; i++) {
		free(t->client[i]);
		free(t->backend[i]);
	}
	free((void *)t->client);
	free((void *)t->backend);
	memset(t, 0, sizeof(*t));
}

static bool
name_char_valid(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	    (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool
tool_name_valid(const char *name)
{
	size_t i, len;

	len = strlen(name);
	if (len == 0 || len > NAME_MAX_LEN)
		return false;
	for (i = 0; i < len; i++) {
		if (!name_char_valid(name[i]))
			return false;
	}
	return true;
}

static char *
sanitize(const char *name)
{
	static const char hex[] = "0123456789abcdef";
	unsigned char digest[SHA256_LEN];
	char out[NAME_MAX_LEN + 1];
	size_t i, n, len;

	len = strlen(name);
	n = 0;
	for (i = 0; i < len && n < NAME_PREFIX_LEN; i++)
		out[n++] = name_char_valid(name[i]) ? name[i] : '_';
	out[n++] = '_';
	sha256(name, len, digest);
	for (i = 0; i < NAME_HASH_HEX; i++)
		out[n++] = hex[(digest[i / 2] >> (i % 2 == 0 ? 4 : 0)) & 0xf];
	out[n] = '\0';
	return xstrdup(out);
}

const char *
tool_names_add(struct tool_names *t, const char *name)
{
	size_t i;

	for (i = 0; i < t->len; i++) {
		if (strcmp(t->client[i], name) == 0)
			return t->backend[i];
	}
	if (t->len == t->cap) {
		t->cap = t->cap == 0 ? 8 : t->cap * 2;
		t->client = (char **)xrealloc((void *)t->client,
		    t->cap * sizeof(*t->client));
		t->backend = (char **)xrealloc((void *)t->backend,
		    t->cap * sizeof(*t->backend));
	}
	t->client[t->len] = xstrdup(name);
	t->backend[t->len] = tool_name_valid(name) ? xstrdup(name) :
						     sanitize(name);
	return t->backend[t->len++];
}

const char *
tool_names_client(const struct tool_names *t, const char *backend)
{
	size_t i;

	for (i = 0; i < t->len; i++) {
		if (strcmp(t->backend[i], backend) == 0)
			return t->client[i];
	}
	return backend;
}
