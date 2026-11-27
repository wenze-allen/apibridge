#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "tokens.h"
#include "util.h"

#define IMAGE_TOKENS	   1600
#define CALIBRATION_MODELS 64
#define MIN_OBSERVED	   50  /* smaller counts are mostly overhead */
#define WEIGHT		   0.3 /* weight of a new observation */
#define MIN_RATIO	   0.25
#define MAX_RATIO	   4.0

struct calibration {
	char *model;
	double ratio;
};

static pthread_mutex_t calibration_lock = PTHREAD_MUTEX_INITIALIZER;
static struct calibration calibrations[CALIBRATION_MODELS];
static size_t ncalibrations;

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

static struct calibration *
find_calibration(const char *model)
{
	size_t i;

	for (i = 0; i < ncalibrations; i++) {
		if (strcmp(calibrations[i].model, model) == 0)
			return &calibrations[i];
	}
	return NULL;
}

void
tokens_observe(const char *model, long long estimate, long long actual)
{
	struct calibration *c;
	double r;

	if (model == NULL || estimate < MIN_OBSERVED || actual <= 0)
		return;
	r = (double)actual / (double)estimate;
	if (r < MIN_RATIO)
		r = MIN_RATIO;
	if (r > MAX_RATIO)
		r = MAX_RATIO;
	pthread_mutex_lock(&calibration_lock);
	if ((c = find_calibration(model)) != NULL) {
		c->ratio = (1 - WEIGHT) * c->ratio + WEIGHT * r;
	} else if (ncalibrations < CALIBRATION_MODELS) {
		c = &calibrations[ncalibrations++];
		c->model = xstrdup(model);
		c->ratio = r;
	}
	pthread_mutex_unlock(&calibration_lock);
}

long long
tokens_calibrated(const char *model, long long estimate)
{
	struct calibration *c;
	double r;

	r = 1;
	pthread_mutex_lock(&calibration_lock);
	if (model != NULL && (c = find_calibration(model)) != NULL)
		r = c->ratio;
	pthread_mutex_unlock(&calibration_lock);
	return (long long)((double)estimate * r + 0.5);
}

void
tokens_reset(void)
{
	size_t i;

	pthread_mutex_lock(&calibration_lock);
	for (i = 0; i < ncalibrations; i++)
		free(calibrations[i].model);
	ncalibrations = 0;
	pthread_mutex_unlock(&calibration_lock);
}
