/*
 * Token estimate for when no backend counting endpoint exists. Text
 * is counted at four bytes of ASCII per token and one token per
 * non-ASCII character; images count a fixed amount.
 *
 * Each backend model has its own tokenizer, so the estimate is
 * calibrated: every reply reports the real input count, and the ratio
 * between that count and the estimate, averaged per model, scales the
 * estimates that follow. The estimate converges on the backend's own
 * count without a tokenizer or an extra request.
 */
#ifndef TOKENS_H
#define TOKENS_H

#include "json.h"

long long tokens_estimate(const struct json *j);
/* Records the input count the backend reported for an estimate. */
void tokens_observe(const char *model, long long estimate, long long actual);
/* The estimate scaled by what was observed for the model. */
long long tokens_calibrated(const char *model, long long estimate);
/* Forgets every observation; for tests. */
void tokens_reset(void);

#endif
