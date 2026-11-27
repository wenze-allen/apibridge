#include <string.h>

#include "sse.h"

void
sse_init(struct sse_parser *p, sse_event_fn *fn, void *arg)
{
	memset(p, 0, sizeof(*p));
	p->fn = fn;
	p->arg = arg;
}

void
sse_free(struct sse_parser *p)
{
	buf_free(&p->line);
	buf_free(&p->data);
	buf_free(&p->type);
}

static int
dispatch(struct sse_parser *p)
{
	const char *type;
	size_t len;
	int rc;

	if (!p->has_data) {
		buf_reset(&p->type);
		return 0;
	}
	len = p->data.len;
	/* The data buffer ends with the LF added after the last line. */
	if (len > 0 && p->data.data[len - 1] == '\n')
		len--;
	type = p->type.len > 0 ? buf_str(&p->type) : "message";
	rc = p->fn(p->arg, type, buf_str(&p->data), len);
	buf_reset(&p->data);
	buf_reset(&p->type);
	p->has_data = false;
	return rc;
}

static int
process_line(struct sse_parser *p, const char *line, size_t len)
{
	const char *colon, *value;
	size_t name_len, value_len;

	if (!p->seen_first_line) {
		p->seen_first_line = true;
		if (len >= 3 && memcmp(line, "\xef\xbb\xbf", 3) == 0) {
			line += 3;
			len -= 3;
		}
	}
	if (len == 0)
		return dispatch(p);
	if (line[0] == ':')
		return 0;
	colon = memchr(line, ':', len);
	if (colon != NULL) {
		name_len = (size_t)(colon - line);
		value = colon + 1;
		value_len = len - name_len - 1;
		if (value_len > 0 && value[0] == ' ') {
			value++;
			value_len--;
		}
	} else {
		name_len = len;
		value = line + len;
		value_len = 0;
	}
	if (name_len == 4 && memcmp(line, "data", 4) == 0) {
		buf_add(&p->data, value, value_len);
		buf_addc(&p->data, '\n');
		p->has_data = true;
	} else if (name_len == 5 && memcmp(line, "event", 5) == 0) {
		buf_reset(&p->type);
		buf_add(&p->type, value, value_len);
	}
	/* id and retry do not matter to a proxy; other fields are ignored. */
	return 0;
}

int
sse_feed(struct sse_parser *p, const char *bytes, size_t len)
{
	size_t i, start;
	int rc;

	start = 0;
	for (i = 0; i < len; i++) {
		char c = bytes[i];

		if (c != '\r' && c != '\n')
			continue;
		if (c == '\n' && p->after_cr && i == start &&
		    p->line.len == 0) {
			/* Second half of a CRLF split across reads. */
			p->after_cr = false;
			start = i + 1;
			continue;
		}
		buf_add(&p->line, bytes + start, i - start);
		p->after_cr = c == '\r';
		if (c == '\r' && i + 1 < len && bytes[i + 1] == '\n') {
			i++;
			p->after_cr = false;
		}
		start = i + 1;
		rc = process_line(p, buf_str(&p->line), p->line.len);
		buf_reset(&p->line);
		if (rc != 0)
			return rc;
	}
	if (start < len) {
		buf_add(&p->line, bytes + start, len - start);
		p->after_cr = false;
	}
	return 0;
}

void
sse_write(struct buf *out, const char *type, const struct json *data)
{
	buf_adds(out, "event: ");
	buf_adds(out, type);
	buf_adds(out, "\ndata: ");
	json_dump(data, out);
	buf_adds(out, "\n\n");
}

void
sse_write_comment(struct buf *out, const char *text)
{
	buf_adds(out, ": ");
	buf_adds(out, text);
	buf_adds(out, "\n\n");
}
