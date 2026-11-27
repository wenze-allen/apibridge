#include <string.h>

#include "carrier.h"
#include "codec.h"
#include "util.h"

char *
carrier_encode(const struct json *obj)
{
	struct buf text = BUF_INIT, out = BUF_INIT;

	json_dump(obj, &text);
	buf_adds(&out, CARRIER_PREFIX);
	base64_encode(&out, text.data, text.len);
	buf_free(&text);
	return buf_detach(&out);
}

struct json *
carrier_decode(const char *s)
{
	struct buf raw = BUF_INIT;
	struct json *obj;
	size_t plen;

	plen = strlen(CARRIER_PREFIX);
	if (s == NULL || strncmp(s, CARRIER_PREFIX, plen) != 0)
		return NULL;
	if (!base64_decode(&raw, s + plen, strlen(s + plen))) {
		buf_free(&raw);
		return NULL;
	}
	obj = json_parse(buf_str(&raw), raw.len, NULL, 0);
	buf_free(&raw);
	if (obj != NULL && obj->type != JSON_OBJECT) {
		json_free(obj);
		return NULL;
	}
	return obj;
}
