# Shared Makefile for C projects. A project's Makefile sets these
# variables and then includes this file:
#
#	PROG = hello
#	MAIN = src/main.c        # defines main()
#	SRCS = src/a.c src/b.c   # every other source
#	CPPFLAGS = -Iinclude
#	include tooling/Makefile
#
# Tests are the programs in tests/*.c. Each exits nonzero on failure.
# Targets: all test format format-check tidy clean
# Command-line variables: CC CFLAGS SANITIZE=1

CC       ?= cc
CFLAGS   ?= -O2
CSTD      = -std=c17
WARNINGS  = -Wall -Wextra -Wpedantic -Wshadow -Wconversion \
            -Wsign-conversion -Wdouble-promotion -Wformat=2 -Wundef \
            -Wcast-qual -Wwrite-strings -Wstrict-prototypes \
            -Wmissing-prototypes -Wimplicit-fallthrough -Wvla
SANITIZERS = -fsanitize=address,undefined -fno-sanitize-recover=all \
             -fno-omit-frame-pointer -g
# Feature test macros for the POSIX baseline. A project that needs
# more sets its own.
FEATURE_MACROS ?= -D_POSIX_C_SOURCE=200809L

TOOLING := $(dir $(lastword $(MAKEFILE_LIST)))
HDRS    ?= $(wildcard include/*.h src/*.h)
TESTS    = $(wildcard tests/*.c)
BUILD   := build/$(notdir $(CC))

# A CFLAGS given on the command line beats a plain +=, hence override.
ifeq ($(SANITIZE),1)
BUILD := $(BUILD)-san
override CFLAGS  += $(SANITIZERS)
override LDFLAGS += $(SANITIZERS)
endif

ALL_CFLAGS = $(CSTD) $(WARNINGS) $(CFLAGS) $(FEATURE_MACROS) $(CPPFLAGS) \
             -MMD -MP
ALL_SRCS   = $(MAIN) $(SRCS) $(TESTS)
OBJS       = $(patsubst %.c,$(BUILD)/%.o,$(SRCS))
MAIN_OBJ   = $(patsubst %.c,$(BUILD)/%.o,$(MAIN))
TEST_PROGS = $(patsubst %.c,$(BUILD)/%,$(TESTS))

.PHONY: all test format format-check tidy clean

all: $(BUILD)/$(PROG)

$(BUILD)/$(PROG): $(MAIN_OBJ) $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(BUILD)/tests/%: $(BUILD)/tests/%.o $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

test: $(TEST_PROGS)
	@status=0; for t in $(TEST_PROGS); do \
		if $$t; then echo "PASS $$t"; else echo "FAIL $$t"; status=1; fi; \
	done; exit $$status

format:
	clang-format -i --style=file:$(TOOLING).clang-format $(ALL_SRCS) $(HDRS)

format-check:
	clang-format --dry-run --Werror --style=file:$(TOOLING).clang-format \
		$(ALL_SRCS) $(HDRS)

tidy:
	clang-tidy --config-file=$(TOOLING).clang-tidy -warnings-as-errors='*' \
		$(ALL_SRCS) -- $(CSTD) $(FEATURE_MACROS) $(CPPFLAGS)

clean:
	rm -rf build

-include $(OBJS:.o=.d) $(MAIN_OBJ:.o=.d) $(TEST_PROGS:=.d)
