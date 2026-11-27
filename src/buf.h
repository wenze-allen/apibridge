/*
 * Growable byte buffer. The bytes are always followed by a NUL, so
 * data can be used as a C string when it holds text.
 */
#ifndef BUF_H
#define BUF_H

#include <stddef.h>
#include <stdio.h>

struct buf {
	char *data;
	size_t len;
	size_t cap;
};

#define BUF_INIT { NULL, 0, 0 }

void buf_free(struct buf *b);
void buf_reset(struct buf *b);
void buf_add(struct buf *b, const void *data, size_t len);
void buf_adds(struct buf *b, const char *s);
void buf_addc(struct buf *b, char c);
void buf_addf(struct buf *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
/* Removes the first n bytes. */
void buf_consume(struct buf *b, size_t n);
/* Returns the contents as a C string; never NULL. */
const char *buf_str(const struct buf *b);
/* Appends everything readable from fp; returns -1 on a read error. */
int buf_read_file(struct buf *b, FILE *fp);
/* Returns the contents as an allocated C string and empties b. */
char *buf_detach(struct buf *b);

#endif
