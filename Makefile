# apibridge: OpenAI Responses <-> Anthropic Messages translating proxy.
# The shared template in tooling/ supplies the targets: all, test,
# format, format-check, tidy, clean.

PROG = apibridge
MAIN = src/main.c
SRCS = $(filter-out $(MAIN),$(sort $(wildcard src/*.c)))
HDRS = $(wildcard src/*.h tests/*.h)

# libcurl is linked from the system (STANDARD.md, DEPENDENCIES).
CURL_CFLAGS != pkg-config --cflags libcurl
CURL_LIBS   != pkg-config --libs libcurl

CPPFLAGS = -Isrc $(CURL_CFLAGS)
LDLIBS   = $(CURL_LIBS) -lpthread

include tooling/Makefile
