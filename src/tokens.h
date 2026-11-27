/*
 * Token estimate for when no backend counting endpoint exists. Text
 * is counted at four bytes of ASCII per token and one token per
 * non-ASCII character; images count a fixed amount. The result is an
 * approximation, good enough for context-window bookkeeping.
 */
#ifndef TOKENS_H
#define TOKENS_H

#include "json.h"

long long tokens_estimate(const struct json *j);

#endif
