/*
 * Allocation wrappers, string helpers, UTF-8 helpers, and identifiers.
 * The allocation wrappers abort on exhaustion, so callers never check
 * for NULL.
 */
#ifndef UTIL_H
#define UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void *xmalloc(size_t len);
void *xcalloc(size_t nmemb, size_t len);
void *xrealloc(void *ptr, size_t len);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t len);
_Noreturn void die(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* NULL-safe equality. */
bool str_eq(const char *a, const char *b);
bool str_has_prefix(const char *s, const char *prefix);
/* Finds needle in the first len bytes of hay. */
const char *mem_find(const char *hay, size_t len, const char *needle,
    size_t needle_len);

/*
 * Length of the UTF-8 sequence starting at s, or 0 when the bytes are
 * not a valid, shortest-form encoding of a Unicode scalar value.
 */
size_t utf8_seq_len(const unsigned char *s, size_t avail);
/* Encodes cp into out and returns the number of bytes written. */
size_t utf8_encode(uint32_t cp, char out[4]);
/* Number of code points in a valid UTF-8 string. */
size_t utf8_count(const char *s, size_t len);
/* Largest prefix length <= len that does not split a character. */
size_t utf8_floor(const char *s, size_t len);

/*
 * Writes 2 * nbytes random hex digits and a NUL into out. After
 * id_set_deterministic(), the digits come from a counter instead, so
 * tests produce stable output.
 */
void random_hex(char *out, size_t nbytes);
void id_set_deterministic(void);
/* Returns prefix followed by 24 random hex digits. */
char *id_new(const char *prefix);

long long unix_time(void);
/* Monotonic clock in milliseconds. */
long long mono_ms(void);

#endif
