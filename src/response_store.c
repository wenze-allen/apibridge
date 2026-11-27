#include <sys/stat.h>

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "log.h"
#include "response_store.h"
#include "util.h"

#define ID_MAX_LEN 128

struct entry {
	char *id;
	struct json *data; /* {created_at, response, items, messages, system} */
	long long created_at;
};

struct response_store {
	pthread_mutex_t lock;
	struct entry *entries; /* oldest first */
	size_t len;
	size_t cap;
	size_t max_entries;
	char *dir;
	long long ttl;
};

struct response_store *
store_new(const char *dir, long long ttl, size_t max_entries)
{
	struct response_store *st;

	st = xcalloc(1, sizeof(*st));
	pthread_mutex_init(&st->lock, NULL);
	st->ttl = ttl;
	st->max_entries = max_entries == 0 ? 1 : max_entries;
	if (dir != NULL && dir[0] != '\0') {
		st->dir = xstrdup(dir);
		if (mkdir(dir, 0700) == -1 && errno != EEXIST)
			log_warn("cannot create store directory %s: %s", dir,
			    strerror(errno));
	}
	return st;
}

static void
entry_free(struct entry *e)
{
	free(e->id);
	json_free(e->data);
}

void
store_free(struct response_store *st)
{
	size_t i;

	if (st == NULL)
		return;
	for (i = 0; i < st->len; i++)
		entry_free(&st->entries[i]);
	free(st->entries);
	free(st->dir);
	pthread_mutex_destroy(&st->lock);
	free(st);
}

bool
store_id_valid(const char *id)
{
	size_t i, len;

	len = strlen(id);
	if (len == 0 || len > ID_MAX_LEN)
		return false;
	for (i = 0; i < len; i++) {
		char c = id[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			(c >= '0' && c <= '9') || c == '_' || c == '-'))
			return false;
	}
	return true;
}

static void
file_path(const struct response_store *st, const char *id, struct buf *out,
    bool tmp)
{
	buf_addf(out, "%s/%s.json%s", st->dir, id, tmp ? ".tmp" : "");
}

static void
write_file(const struct response_store *st, const char *id,
    const struct json *data)
{
	struct buf path = BUF_INIT, tmp = BUF_INIT, text = BUF_INIT;
	FILE *fp;

	file_path(st, id, &path, false);
	file_path(st, id, &tmp, true);
	json_dump(data, &text);
	if ((fp = fopen(buf_str(&tmp), "w")) == NULL) {
		log_warn("cannot write %s: %s", buf_str(&tmp), strerror(errno));
		goto out;
	}
	if (fwrite(text.data, 1, text.len, fp) != text.len) {
		log_warn("cannot write %s", buf_str(&tmp));
		fclose(fp);
		unlink(buf_str(&tmp));
		goto out;
	}
	if (fclose(fp) != 0 || rename(buf_str(&tmp), buf_str(&path)) == -1) {
		log_warn("cannot store %s: %s", buf_str(&path),
		    strerror(errno));
		unlink(buf_str(&tmp));
	}
out:
	buf_free(&path);
	buf_free(&tmp);
	buf_free(&text);
}

static struct json *
read_file(const struct response_store *st, const char *id)
{
	struct buf path = BUF_INIT, text = BUF_INIT;
	struct json *data;
	FILE *fp;
	int rc;

	file_path(st, id, &path, false);
	fp = fopen(buf_str(&path), "r");
	buf_free(&path);
	if (fp == NULL)
		return NULL;
	rc = buf_read_file(&text, fp);
	fclose(fp);
	data = rc == 0 ? json_parse(buf_str(&text), text.len, NULL, 0) : NULL;
	buf_free(&text);
	return data;
}

/* Removes expired entries and the oldest ones beyond the limit. */
static void
prune(struct response_store *st)
{
	long long now;
	size_t i, w;

	now = unix_time();
	w = 0;
	for (i = 0; i < st->len; i++) {
		if (now - st->entries[i].created_at > st->ttl ||
		    st->len - i > st->max_entries) {
			entry_free(&st->entries[i]);
			continue;
		}
		st->entries[w++] = st->entries[i];
	}
	st->len = w;
}

static struct entry *
find(struct response_store *st, const char *id)
{
	size_t i;

	for (i = st->len; i > 0; i--) {
		if (strcmp(st->entries[i - 1].id, id) == 0)
			return &st->entries[i - 1];
	}
	return NULL;
}

void
store_put(struct response_store *st, const char *id,
    const struct json *response, const struct json *items,
    const struct json *messages, const struct json *system)
{
	struct json *data;
	struct entry *e;

	if (!store_id_valid(id))
		return;
	data = json_new_object();
	json_set_int(data, "created_at", unix_time());
	json_set(data, "response", json_dup(response));
	json_set(data, "items", json_dup(items));
	json_set(data, "messages", json_dup(messages));
	json_set(data, "system",
	    system != NULL ? json_dup(system) : json_new_array());
	pthread_mutex_lock(&st->lock);
	prune(st);
	if (st->len == st->cap) {
		st->cap = st->cap == 0 ? 64 : st->cap * 2;
		st->entries = xrealloc(st->entries,
		    st->cap * sizeof(*st->entries));
	}
	e = &st->entries[st->len++];
	e->id = xstrdup(id);
	e->data = data;
	e->created_at = unix_time();
	if (st->dir != NULL)
		write_file(st, id, data);
	pthread_mutex_unlock(&st->lock);
}

/* Returns the entry data, loading it from disk if needed. Locked. */
static const struct json *
lookup(struct response_store *st, const char *id)
{
	struct entry *e;
	struct json *data;
	long long created;

	if (!store_id_valid(id))
		return NULL;
	if ((e = find(st, id)) != NULL) {
		if (unix_time() - e->created_at > st->ttl)
			return NULL;
		return e->data;
	}
	if (st->dir == NULL || (data = read_file(st, id)) == NULL)
		return NULL;
	if (!json_get_int(data, "created_at", &created) ||
	    unix_time() - created > st->ttl) {
		json_free(data);
		return NULL;
	}
	if (st->len == st->cap) {
		st->cap = st->cap == 0 ? 64 : st->cap * 2;
		st->entries = xrealloc(st->entries,
		    st->cap * sizeof(*st->entries));
	}
	e = &st->entries[st->len++];
	e->id = xstrdup(id);
	e->data = data;
	e->created_at = created;
	return data;
}

struct json *
store_get_response(struct response_store *st, const char *id)
{
	const struct json *data;
	struct json *r;

	pthread_mutex_lock(&st->lock);
	data = lookup(st, id);
	r = data != NULL ? json_dup(json_get(data, "response")) : NULL;
	pthread_mutex_unlock(&st->lock);
	return r;
}

bool
store_get_history(struct response_store *st, const char *id,
    struct stored_history *h)
{
	const struct json *data;

	memset(h, 0, sizeof(*h));
	pthread_mutex_lock(&st->lock);
	data = lookup(st, id);
	if (data != NULL) {
		h->items = json_dup(json_get(data, "items"));
		h->messages = json_dup(json_get(data, "messages"));
		h->system = json_dup(json_get(data, "system"));
	}
	pthread_mutex_unlock(&st->lock);
	return data != NULL;
}

void
stored_history_free(struct stored_history *h)
{
	json_free(h->items);
	json_free(h->messages);
	json_free(h->system);
	memset(h, 0, sizeof(*h));
}

struct json *
store_find_item(struct response_store *st, const char *item_id)
{
	struct json *found;
	size_t i, j;

	found = NULL;
	pthread_mutex_lock(&st->lock);
	for (i = st->len; i > 0 && found == NULL; i--) {
		const struct json *items = json_get(st->entries[i - 1].data,
		    "items");

		for (j = 0; j < json_len(items); j++) {
			if (str_eq(json_get_str(items->kids[j], "id"),
				item_id)) {
				found = json_dup(items->kids[j]);
				break;
			}
		}
	}
	pthread_mutex_unlock(&st->lock);
	return found;
}

bool
store_delete(struct response_store *st, const char *id)
{
	struct buf path = BUF_INIT;
	bool deleted;
	size_t i;

	if (!store_id_valid(id))
		return false;
	deleted = false;
	pthread_mutex_lock(&st->lock);
	for (i = 0; i < st->len; i++) {
		if (strcmp(st->entries[i].id, id) != 0)
			continue;
		entry_free(&st->entries[i]);
		memmove(&st->entries[i], &st->entries[i + 1],
		    (st->len - i - 1) * sizeof(*st->entries));
		st->len--;
		deleted = true;
		break;
	}
	if (st->dir != NULL) {
		file_path(st, id, &path, false);
		if (unlink(buf_str(&path)) == 0)
			deleted = true;
		buf_free(&path);
	}
	pthread_mutex_unlock(&st->lock);
	return deleted;
}
