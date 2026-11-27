/*
 * Degradation record for one request. Every field a conversion cannot
 * carry exactly gets one of the levels from the design: MAP and CARRY
 * need no record, APPROX and DROP are logged and listed in response
 * headers, and REJECT fails the request with a 400.
 *
 * In strict mode a request-side APPROX or DROP becomes a REJECT, so a
 * test run finds what clients send that the bridge does not handle.
 * Response-side records never reject.
 */
#ifndef DEGRADE_H
#define DEGRADE_H

#include <stdbool.h>

#include "buf.h"
#include "json.h"

struct degrade {
	struct buf dropped; /* comma-separated field names */
	struct buf approx;
	char *param; /* the field that caused a REJECT */
	char *message;
	char *code; /* machine-readable reason, may be NULL */
	int status; /* HTTP status of the REJECT */
	bool strict;
	bool response_side; /* set once request conversion is done */
	bool rejected;
};

void degrade_init(struct degrade *d, bool strict);
void degrade_free(struct degrade *d);
void degrade_drop(struct degrade *d, const char *field, const char *why);
void degrade_approx(struct degrade *d, const char *field, const char *why);
/*
 * Records a REJECT. The first REJECT wins. Returns false so callers can
 * write "return degrade_reject(...)".
 */
bool degrade_reject(struct degrade *d, const char *param, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
bool degrade_reject_code(struct degrade *d, int status, const char *code,
    const char *param, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));
/*
 * Records a DROP for every member of obj whose name is not among the
 * space-separated names in known, as "where.name".
 */
void degrade_unknown(struct degrade *d, const struct json *obj,
    const char *where, const char *known);
/* Appends the x-translator-* response header lines to out. */
void degrade_headers(const struct degrade *d, struct buf *out);

#endif
