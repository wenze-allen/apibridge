/* Base64 (RFC 4648, standard alphabet) and SHA-256 (FIPS 180-4). */
#ifndef CODEC_H
#define CODEC_H

#include <stdbool.h>
#include <stddef.h>

#include "buf.h"

#define SHA256_LEN 32

void base64_encode(struct buf *out, const void *data, size_t len);
/* Appends the decoded bytes; returns false on malformed input. */
bool base64_decode(struct buf *out, const char *s, size_t len);
void sha256(const void *data, size_t len, unsigned char digest[SHA256_LEN]);

#endif
