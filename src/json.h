/*
 * JSON document tree (RFC 8259). Objects keep member order, so a
 * conversion that runs twice on the same input emits the same bytes.
 * Numbers keep their source text, so large integers pass through
 * unchanged. Strings are UTF-8 and may contain NUL.
 *
 * A node inserted into an array or object belongs to its parent;
 * json_free() on the root frees the whole tree.
 */
#ifndef JSON_H
#define JSON_H

#include <stdbool.h>
#include <stddef.h>

#include "buf.h"

enum json_type {
	JSON_NULL,
	JSON_BOOL,
	JSON_NUMBER,
	JSON_STRING,
	JSON_ARRAY,
	JSON_OBJECT,
};

struct json {
	struct json **kids; /* array elements or object members */
	size_t nkids;
	size_t cap;
	char *key; /* member name when the parent is an object */
	size_t key_len;
	char *str; /* string value, or the text of a number */
	size_t len;
	enum json_type type;
	bool boolean;
};

#define JSON_MAX_DEPTH 256

/*
 * Parses len bytes. On failure returns NULL and, when err is not NULL,
 * writes a message into err.
 */
struct json *json_parse(const char *text, size_t len, char *err, size_t errlen);
void json_free(struct json *j);

struct json *json_new_null(void);
struct json *json_new_bool(bool v);
struct json *json_new_int(long long v);
struct json *json_new_str(const char *s);
struct json *json_new_strn(const char *s, size_t len);
struct json *json_new_array(void);
struct json *json_new_object(void);
struct json *json_dup(const struct json *j);

bool json_is(const struct json *j, enum json_type type);
/* True when j is a string equal to s. */
bool json_is_str(const struct json *j, const char *s);
/* True when j is absent or null. */
bool json_is_none(const struct json *j);

/* Member lookup; the last member wins when a name repeats. */
struct json *json_get(const struct json *obj, const char *key);
/* String member, or NULL when absent or not a string. */
const char *json_get_str(const struct json *obj, const char *key);
/* Boolean member, or def when absent or not a boolean. */
bool json_get_bool(const struct json *obj, const char *key, bool def);
/* Integer member; returns false when absent or not an integer. */
bool json_get_int(const struct json *obj, const char *key, long long *out);
bool json_int_value(const struct json *j, long long *out);
double json_number_value(const struct json *j);
struct json *json_at(const struct json *arr, size_t i);
size_t json_len(const struct json *j);

/*
 * Sets a member, taking ownership of val. An existing member keeps its
 * position. Returns val.
 */
struct json *json_set(struct json *obj, const char *key, struct json *val);
struct json *json_set_str(struct json *obj, const char *key, const char *s);
struct json *json_set_int(struct json *obj, const char *key, long long v);
struct json *json_set_bool(struct json *obj, const char *key, bool v);
/* Inserts a new member at position i, taking ownership of val. */
struct json *json_insert_member(struct json *obj, size_t i, const char *key,
    struct json *val);
/* Appends to an array, taking ownership of val. Returns val. */
struct json *json_push(struct json *arr, struct json *val);
/* Inserts into an array at index i, taking ownership of val. */
struct json *json_insert(struct json *arr, size_t i, struct json *val);
/* Detaches a member or element and returns it; the caller owns it. */
struct json *json_take(struct json *obj, const char *key);
struct json *json_take_at(struct json *arr, size_t i);
void json_del(struct json *obj, const char *key);

/* Appends compact JSON text to out. */
void json_dump(const struct json *j, struct buf *out);
/* Returns compact JSON text; the caller frees it. */
char *json_dumps(const struct json *j);
/* Appends s as a quoted JSON string. */
void json_quote(struct buf *out, const char *s, size_t len);

#endif
