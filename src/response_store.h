/*
 * Response store for direction 2. Each entry keeps the Response (for
 * GET /v1/responses/{id}), the Responses items of the whole
 * conversation including phase (for item_reference and for the next
 * turn's store entry), and the converted Anthropic messages and system
 * blocks (fed unchanged into the next turn, so the prefix stays
 * stable). Entries expire after a configurable time; with a directory
 * configured they also persist across restarts.
 *
 * Anthropic's Message threads beta cannot replace this store: it is
 * best effort and expires after minutes.
 */
#ifndef RESPONSE_STORE_H
#define RESPONSE_STORE_H

#include <stdbool.h>
#include <stddef.h>

#include "json.h"

struct response_store;

struct stored_history {
	struct json *items;
	struct json *messages;
	struct json *system;
};

struct response_store *store_new(const char *dir, long long ttl,
    size_t max_entries);
void store_free(struct response_store *st);
bool store_id_valid(const char *id);
/* Copies the arguments. */
void store_put(struct response_store *st, const char *id,
    const struct json *response, const struct json *items,
    const struct json *messages, const struct json *system);
/* Returns a copy, or NULL. */
struct json *store_get_response(struct response_store *st, const char *id);
/* Fills h with copies; returns false when id is unknown. */
bool store_get_history(struct response_store *st, const char *id,
    struct stored_history *h);
void stored_history_free(struct stored_history *h);
/* Returns a copy of the item with this id from any stored entry. */
struct json *store_find_item(struct response_store *st, const char *item_id);
bool store_delete(struct response_store *st, const char *id);

#endif
