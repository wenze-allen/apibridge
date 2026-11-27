/*
 * Opaque reasoning carrier. Reasoning state that only the producing
 * backend can read travels through the other format inside a string
 * field: "xlt1:" followed by base64 of a JSON object. In direction 1
 * the object holds a Responses reasoning item's id and
 * encrypted_content and sits in a thinking block's signature. In
 * direction 2 it holds a thinking signature or redacted_thinking data
 * and sits in a reasoning item's encrypted_content.
 *
 * The carrier only lets this bridge recognize data it emitted. It is
 * not a signature that the other service can verify.
 */
#ifndef CARRIER_H
#define CARRIER_H

#include "json.h"

#define CARRIER_PREFIX "xlt1:"

/* Returns the carrier string for obj; the caller frees it. */
char *carrier_encode(const struct json *obj);
/* Returns the carried object, or NULL when s is not a valid carrier. */
struct json *carrier_decode(const char *s);

#endif
