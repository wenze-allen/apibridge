#include <string.h>

#include "tokens.h"

#define IMAGE_TOKENS 1600

struct tally {
	long long ascii;
	long long other;
	long long fixed;
};

static bool
is_binary_key(const char *key)
{
	return key != NULL &&
	    (strcmp(key, "data") == 0 || strcmp(key, "file_data") == 0 ||
		strcmp(key, "image_url") == 0 ||
		strcmp(key, "encrypted_content") == 0 ||
		strcmp(key, "signature") == 0);
}

static void
walk(const struct json *j, struct tally *t)
{
	size_t i;

	switch (j->type) {
	case JSON_STRING:
		if (is_binary_key(j->key)) {
			if (strcmp(j->key, "image_url") == 0 ||
			    strcmp(j->key, "data") == 0)
				t->fixed += IMAGE_TOKENS;
			return;
		}
		for (i = 0; i < j->len; i++) {
			unsigned char c = (unsigned char)j->str[i];

			if (c < 0x80)
				t->ascii++;
			else if ((c & 0xc0) != 0x80)
				t->other++;
		}
		break;
	case JSON_ARRAY:
	case JSON_OBJECT:
		for (i = 0; i < j->nkids; i++) {
			/* Member names and structure cost a little each. */
			if (j->type == JSON_OBJECT)
				t->ascii += (long long)j->kids[i]->key_len;
			walk(j->kids[i], t);
		}
		break;
	case JSON_NULL:
	case JSON_BOOL:
	case JSON_NUMBER:
		t->ascii += 2;
		break;
	}
}

long long
tokens_estimate(const struct json *j)
{
	struct tally t = { 0, 0, 0 };

	if (j == NULL)
		return 0;
	walk(j, &t);
	return (t.ascii + 3) / 4 + t.other + t.fixed;
}
