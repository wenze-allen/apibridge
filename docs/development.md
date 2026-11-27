# Development

## The C standard

The code follows the shared C standard: `STANDARD.md` and
`ACCEPTANCE_CRITERIA.md` in the `c-standards` repository, at commit
`454f771`. Its `tooling/` and `ci/` directories are copied unchanged
into this repository, as the standard expects. In short:

- C17, compiled cleanly by both GCC and Clang with the warning flags
  in `tooling/Makefile`, and `-Werror` in CI (AC-1).
- Formatted by `tooling/.clang-format`, FreeBSD style(9) (AC-2).
- Clean under `tooling/.clang-tidy` (AC-3). A suppression must be
  inline and give its reason; there are none so far.
- Tests pass under AddressSanitizer and UndefinedBehaviorSanitizer
  with both compilers (AC-4).
- Every dependency beyond libc and POSIX is listed in the README with
  its reason (AC-5).

POSIX.1-2008 is the platform baseline (`-D_POSIX_C_SOURCE=200809L`);
Linux and the BSDs are the targets.

## Building

    make                      # build/cc/apibridge
    make CC=clang             # build/clang/apibridge
    make test                 # all tests
    make SANITIZE=1 test      # with the sanitizers
    make format               # apply clang-format
    make format-check tidy    # AC-2 and AC-3
    ci/ci.sh                  # everything CI runs

The project `Makefile` names the sources and links libcurl through
pkg-config; the targets come from the shared `tooling/Makefile`.

## Layout

    src/            the program; see architecture.md for each module
    tests/          test programs and tests/check.h, the test helpers
    tests/fixtures/ golden conversion fixtures, one JSON file per case
    examples/       example configurations
    docs/           this documentation
    tooling/, ci/   copied from c-standards

## Conventions

- Names are lower case with underscores, using the abbreviations of
  libc and POSIX (`buf`, `len`, `fd`). Module prefixes name the
  client-facing API: `messages_` for direction 1, `responses_` for
  direction 2.
- Allocation failure aborts (`xmalloc` and friends), so callers never
  check for NULL from an allocation.
- Conversion modules never perform I/O. A new mapping goes into a
  `*_request.c`, `*_response.c`, or `*_stream.c` module, records any
  APPROX, DROP, or REJECT through `struct degrade`, reads backend
  differences from `struct model_caps`, and gets a fixture.
- A new backend difference becomes a capability field in `config.c`,
  documented in [configuration.md](configuration.md), not a model-name
  check in a converter.

## Adding a mapping

1. Find the row in [design.md](design.md), or write down the decision
   in [architecture.md](architecture.md) when the design does not
   cover it.
2. Implement it in the converter or stream adapter for that direction.
3. Add a fixture with the input and generate its expected output, as
   described in [testing.md](testing.md); review that output.
4. Run `ci/ci.sh`.
