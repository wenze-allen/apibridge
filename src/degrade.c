#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "degrade.h"
#include "log.h"
#include "util.h"

void
degrade_init(struct degrade *d, bool strict)
{
	memset(d, 0, sizeof(*d));
	d->strict = strict;
}

void
degrade_free(struct degrade *d)
{
	buf_free(&d->dropped);
	buf_free(&d->approx);
	free(d->param);
	free(d->message);
	free(d->code);
	memset(d, 0, sizeof(*d));
}

static bool
list_has(struct buf *list, const char *field)
{
	const char *p, *end;
	size_t n;

	n = strlen(field);
	p = buf_str(list);
	end = p + list->len;
	while (p < end) {
		const char *comma = memchr(p, ',', (size_t)(end - p));
		size_t len = comma != NULL ? (size_t)(comma - p) :
					     (size_t)(end - p);

		if (len == n && memcmp(p, field, n) == 0)
			return true;
		if (comma == NULL)
			break;
		p = comma + 1;
	}
	return false;
}

static void
record(struct degrade *d, struct buf *list, const char *level,
    const char *field, const char *why)
{
	if (d->strict && !d->response_side) {
		degrade_reject(d, field,
		    "%s is not supported in strict mode: %s", field, why);
		return;
	}
	log_info("%s %s: %s", level, field, why);
	if (list_has(list, field))
		return;
	if (list->len > 0)
		buf_addc(list, ',');
	buf_adds(list, field);
}

void
degrade_drop(struct degrade *d, const char *field, const char *why)
{
	record(d, &d->dropped, "DROP", field, why);
}

void
degrade_approx(struct degrade *d, const char *field, const char *why)
{
	record(d, &d->approx, "APPROX", field, why);
}

static void reject_va(struct degrade *d, int status, const char *code,
    const char *param, const char *fmt, va_list ap)
    __attribute__((format(printf, 5, 0)));

static void
reject_va(struct degrade *d, int status, const char *code, const char *param,
    const char *fmt, va_list ap)
{
	struct buf msg = BUF_INIT;
	char tmp[512];

	if (d->rejected)
		return;
	vsnprintf(tmp, sizeof(tmp), fmt, ap);
	buf_adds(&msg, tmp);
	d->rejected = true;
	d->status = status;
	d->param = param != NULL ? xstrdup(param) : NULL;
	d->code = code != NULL ? xstrdup(code) : NULL;
	d->message = buf_detach(&msg);
	log_info("REJECT %s: %s", param != NULL ? param : "-", d->message);
}

bool
degrade_reject(struct degrade *d, const char *param, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	reject_va(d, 400, NULL, param, fmt, ap);
	va_end(ap);
	return false;
}

bool
degrade_reject_code(struct degrade *d, int status, const char *code,
    const char *param, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	reject_va(d, status, code, param, fmt, ap);
	va_end(ap);
	return false;
}

static bool
word_listed(const char *list, const char *word, size_t len)
{
	const char *p, *end;

	p = list;
	while (*p != '\0') {
		while (*p == ' ')
			p++;
		end = p;
		while (*end != '\0' && *end != ' ')
			end++;
		if ((size_t)(end - p) == len && memcmp(p, word, len) == 0)
			return true;
		p = end;
	}
	return false;
}

void
degrade_unknown(struct degrade *d, const struct json *obj, const char *where,
    const char *known)
{
	struct buf field = BUF_INIT;
	size_t i;

	if (!json_is(obj, JSON_OBJECT))
		return;
	for (i = 0; i < obj->nkids; i++) {
		const struct json *m = obj->kids[i];

		if (word_listed(known, m->key, m->key_len))
			continue;
		buf_reset(&field);
		buf_addf(&field, "%s.%s", where, m->key);
		degrade_drop(d, buf_str(&field), "unknown field");
	}
	buf_free(&field);
}

void
degrade_headers(const struct degrade *d, struct buf *out)
{
	if (d->dropped.len > 0)
		buf_addf(out, "x-translator-dropped: %s\r\n", d->dropped.data);
	if (d->approx.len > 0)
		buf_addf(out, "x-translator-approx: %s\r\n", d->approx.data);
}
