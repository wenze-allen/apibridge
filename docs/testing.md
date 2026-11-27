# Testing

`make test` builds and runs every program in `tests/`; each exits
nonzero on failure. None of them needs a network. CI runs them with
both GCC and Clang under AddressSanitizer and
UndefinedBehaviorSanitizer:

    make CC=clang CFLAGS="-O1 -Werror" SANITIZE=1 test

## Suites

| Program | What it covers |
|---|---|
| `json_test` | Parser and serializer: escapes, surrogates, invalid UTF-8, depth limit, NUL in strings, member order |
| `sse_test` | SSE parsing per WHATWG: CRLF, CR, and LF line ends, BOM, comments, multi-line data, input split at every byte |
| `codec_test` | Base64 and SHA-256 test vectors, the `xlt1:` carrier, the tool name table, UTF-8 helpers |
| `config_test` | Configuration parsing, routes, the capability table, nearest effort level, usage arithmetic |
| `messages_test` | Direction 1 golden fixtures: request conversion, response conversion, stream adapter |
| `responses_test` | Direction 2 golden fixtures: request conversion, stream adapter, Message conversion |
| `server_test` | End to end: the bridge and a scripted mock backend in one process, driven over HTTP, including a slow backend and keep-alives |
| `live_test` | Optional, against a running bridge and a real backend; skipped unless `APIBRIDGE_LIVE_URL` is set |

## Golden fixtures

The conversion functions are pure, so each fixture holds one input
and its expected output. A fixture is a JSON file under
`tests/fixtures/<suite>/`:

| Suite | Input fields | Expected fields |
|---|---|---|
| `messages_request` | `request`, optional `caps`, `model`, `strict` | `expect`, `expect_notes` |
| `messages_response` | `request`, `response` | `expect`, `expect_status`, `expect_notes` |
| `messages_stream` | `request`, `events` or `sse` | `expect` (SSE as `{event, data}`), `expect_notes` |
| `responses_request` | `request`, optional `history`, `store_items`, `options` | `expect`, `expect_notes`, `expect_store` |
| `responses_stream` | `request`, `events` or `sse`, optional `continuations`, `end_paused`, `roundtrip` | `expect`, `expect_message`, `expect_notes` |
| `responses_message` | `request`, `message` | `expect`, `expect_notes` |

`expect_notes` lists the fields recorded as DROP and APPROX and, for a
rejected request, the parameter and message. Generated IDs come from a
counter in tests, so outputs are stable. A stream fixture gives either
parsed `events` or `sse`, raw SSE text, which the runner feeds through
the SSE parser in 7-byte pieces.

A `responses_stream` fixture with `"roundtrip": true` is also checked
the way a stateless client uses it: the output items of the Response
are resent as input and converted back, and the assistant blocks must
equal exactly what the backend produced.

The `recorded_*` fixtures hold real traffic, recorded on both sides of
the bridge while Claude Code 2.1.312 and Codex CLI 0.172.0 ran a tool
task against DeepSeek: each client's second-turn request, and
DeepSeek's raw stream for the first turn. They were sanitized before
being committed: system, developer, and long texts are replaced by
length placeholders, identifiers are replaced, the request echo is
removed from Responses snapshots, and Codex's connector namespaces are
left out. The structure is as the clients and the backend sent it.

To add a case, write the input fields and run the suite with
`UPDATE_FIXTURES=1`, which fills in the expected fields from the
current code:

    make build/cc/tests/messages_test
    UPDATE_FIXTURES=1 build/cc/tests/messages_test

Then read the generated output against [design.md](design.md) before
committing it: a fixture is only as good as that review. The same
command updates existing fixtures after an intended behavior change;
`git diff tests/fixtures` shows exactly what changed.

The fixtures cover the cases the design names: interleaved text and
tool calls (the Bifrost stop_reason bug), parallel tool calls with
deferred text, multi-turn thinking with tools, redacted thinking (the
Bifrost drop), tool arguments cut off by max tokens, image input,
refusal, plus stop sequences split across deltas, late tool names,
tool pairing repair, kept-thinking contiguity, `allowed_tools`
checks, unknown nested fields, `pause_turn` continuation, and every
REJECT rule.

## Live test

`live_test` checks a real model through a running bridge. It looks at
protocol structure, stop reasons, and round trips, not at exact text:
event sequences and block nesting, a two-turn tool loop with thinking
in each direction (the carrier must round-trip), `previous_response_id`
and a stateless resend, stop sequences, `max_tokens`, `count_tokens`,
and the store.

With a DeepSeek key in `deepseek-api-key-for-test.txt` at the project
root (the file is ignored by git):

    make && make test         # make test also builds the test programs
    build/cc/apibridge -c examples/deepseek.json &
    APIBRIDGE_LIVE_URL=http://127.0.0.1:8787 build/cc/tests/live_test

`APIBRIDGE_LIVE_MESSAGES_MODEL` and `APIBRIDGE_LIVE_RESPONSES_MODEL`
choose the client-side model names (defaults `claude-haiku-5-5` and
`deepseek-flash`). [examples/loopback.json](../examples/loopback.json)
sends direction 1 through the bridge's own direction 2, so one run
exercises both conversions and a carrier inside a carrier:

    build/cc/apibridge -c examples/loopback.json &
    APIBRIDGE_LIVE_URL=http://127.0.0.1:8788 \
        APIBRIDGE_LIVE_MESSAGES_MODEL=claude-opus-5-5 build/cc/tests/live_test

## Real clients

[clients.md](clients.md) shows how to run Claude Code and Codex CLI
through the bridge. Both were run against DeepSeek through
`examples/deepseek.json`, and Claude Code also through
`examples/loopback.json`, each completing a task that needs a tool
call.
