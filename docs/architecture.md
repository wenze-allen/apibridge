# Architecture

This document describes how apibridge implements the design in
[design.md](design.md): the process model, the modules, the flow of a
request in each direction, and where the implementation deviates from
or extends the design.

## Process model

apibridge is one process. The main thread accepts connections and
starts one thread per client connection. That thread reads requests,
converts them, calls the backend with libcurl, converts the reply, and
writes it back. Each thread keeps its own libcurl easy handle, so a
client connection that makes many requests reuses its backend
connection; DNS results and TLS sessions are shared by all threads.
The only shared mutable state is the response store, which has its own
lock.

    client ──HTTP/1.1──▶ http.c ──▶ server.c (route, auth)
                                       │
                 ┌─────────────────────┴─────────────────────┐
                 ▼                                           ▼
       messages_handler.c                         responses_handler.c
       /v1/messages                               /v1/responses
                 │ messages_request.c                        │ responses_request.c
                 ▼                                           ▼
       upstream.c ──▶ Responses backend          upstream.c ──▶ Messages backend
                 │ sse.c + messages_stream.c                 │ sse.c + responses_stream.c
                 ▼   or messages_response.c                  ▼   + response_store.c
              client                                      client

## Modules

The `messages_` prefix marks direction 1, where the client speaks the
Anthropic Messages API; the `responses_` prefix marks direction 2,
where the client speaks the OpenAI Responses API.

| File | Responsibility |
|---|---|
| `main.c` | Command line, configuration, signals, server start |
| `config.c` | Configuration file, routes, backends, capability table |
| `http.c` | HTTP/1.1 server: parsing, chunked bodies, keep-alive, streaming |
| `server.c` | Routing, client authentication, same-API passthrough |
| `upstream.c` | Backend client over libcurl |
| `sse.c` | Server-sent events parser and writer |
| `messages_request.c` | Direction 1: Messages request → Responses request |
| `messages_response.c` | Direction 1: Response → Message; error bodies |
| `messages_stream.c` | Direction 1: `response.*` events → Messages events |
| `messages_handler.c` | Direction 1 endpoints and backend calls |
| `responses_request.c` | Direction 2: Responses request → Messages request |
| `responses_stream.c` | Direction 2: Messages events → `response.*` events; Message → Response |
| `responses_handler.c` | Direction 2 endpoints, `pause_turn`, store write-back |
| `response_store.c` | Store behind `previous_response_id` and GET/DELETE |
| `carrier.c` | The `xlt1:` carrier for opaque reasoning state |
| `degrade.c` | APPROX/DROP/REJECT records and response headers |
| `tool_names.c` | Reversible tool name table |
| `usage.c` | Usage and cache accounting in both directions |
| `tokens.c` | Token estimate for `count_tokens` |
| `json.c`, `buf.c`, `codec.c`, `util.c`, `log.c` | JSON tree, buffers, base64 and SHA-256, helpers, logging |

## How the design maps onto C

**Pairwise conversion.** There is no intermediate format. Each
direction has its own request converter and stream adapter.

**Schema.** C has no SDK types, so each converter validates the fields
it needs and checks the top-level fields against a list of known
names. An unknown field is not swallowed: it is a DROP, recorded like
any other.

**Pure conversion.** The `*_request.c`, `*_response.c`, and
`*_stream.c` modules take and return JSON trees and never perform I/O.
Store lookups reach the direction 2 converter through a callback in
`struct responses_opts`. The handlers own all I/O. This is what lets
the fixture tests run each conversion without a network.

**Stream adapters.** The design's `feed(event) -> list[event]` and
`finish() -> list[event]` become `*_stream_feed(s, event, out)` and
`*_stream_finish(s, out)`, which append SSE text to a buffer that the
handler writes to the client.

**Non-streaming direction 2.** A complete Message is replayed through
the same stream adapter as synthesized events, so streaming and
non-streaming responses are built by the same code and cannot drift
apart.

**Degradation table.** `struct degrade` records every APPROX and DROP
with its reason, logs it, and lists the field names in the response
headers `x-translator-dropped` and `x-translator-approx`. A REJECT
carries a parameter name and message and becomes a 400. With
`"strict": true`, every request-side APPROX and DROP becomes a REJECT.

**Capability table.** Every decision that depends on the backend model
reads `struct model_caps`. A new model needs a configuration entry,
not a code change. See [configuration.md](configuration.md).

## Direction 1: Messages client, Responses backend

1. `messages_handler.c` parses the body, routes the model, and picks
   the capability entry for the backend model.
2. `messages_convert_request()` builds the Responses request. Every
   call is stateless: `store: false`, the full history in `input`, and
   `include: ["reasoning.encrypted_content"]`.
3. The backend is called. When it returns 400 over
   `encrypted_content`, the handler removes every reasoning item and
   retries once.
4. A stream goes through `messages_stream`. The adapter allocates
   block indexes itself, keeps one block open at a time, serializes
   parallel tool calls, defers text that arrives while a tool block is
   open, emulates stop sequences, and sends `ping` while the backend is
   silent.
5. A non-streaming Response goes through
   `messages_convert_response()`.

Reasoning round trip: a Responses reasoning item becomes a thinking
block whose signature is `xlt1:` + base64 of
`{"id", "encrypted_content"}`. When the client sends that thinking
block back, the reasoning item is restored. Thinking without the
prefix came from a real Claude and is dropped.

## Direction 2: Responses client, Messages backend

1. `responses_handler.c` parses the body and routes the model. With a
   `previous_response_id`, it loads the stored Anthropic messages and
   system blocks of the conversation.
2. `responses_convert_request()` resolves `item_reference` items,
   groups the flat items into alternating turns, places
   mid-conversation system messages, repairs tool pairing, sanitizes
   tool names, and maps the settings. The stored history goes in
   first, unchanged, so the prefix sent to Anthropic stays stable.
3. The backend is called. On `pause_turn` the handler appends the
   assistant content so far and calls again, up to `pause_turn_limit`
   times, within the same client response.
4. `responses_stream` emits `response.*` events numbered by
   `sequence_number` and accumulates the Response, plus the assistant
   message in Anthropic form.
5. With `store` true (the Responses default), the handler writes the
   Response, the conversation's Responses items, and the Anthropic
   messages and system blocks to the store.

Reasoning round trip: a thinking block becomes a reasoning item whose
`encrypted_content` is `xlt1:` + base64 of `{"signature"}`;
redacted_thinking carries `{"data"}`. The carrier works with
`store: false` as well, so stateless clients that resend history still
round-trip.

## Deviations and extensions

### Extensions beyond the design

- **Mid-conversation system messages in direction 1.** Claude Code
  sends `system`-role messages inside `messages`. Each becomes a
  developer message at the same position, and its `cache_control`
  becomes a breakpoint.
- **Raw reasoning text.** Some Responses backends (DeepSeek) stream
  `reasoning_text` content instead of summaries. Direction 1 streams it
  as thinking and records `"kind": "reasoning_text"` in the carrier, so
  the next turn restores it as content rather than as a summary.
- **Namespace tools in direction 2.** Codex sends `namespace` tools
  that group function tools. Each member becomes one Anthropic tool
  named `<namespace>__<name>` through the name table; calls come back
  as `function_call` items carrying the member name and `namespace`.
- **Thinking that was not requested.** A backend that cannot turn
  reasoning off still returns reasoning. When the Anthropic client did
  not enable thinking, that reasoning is dropped from the reply.
- **Usage completeness.** A non-streaming Message always reports
  `input_tokens` and `output_tokens`, and `message_delta` always
  carries `output_tokens`, because Anthropic SDKs read them
  unconditionally. Other missing counts are omitted, as the design
  says.
- **Tool pairing repairs** are recorded as `tool_pairing` in
  `x-translator-approx` as well as in the log.
- **Same-API passthrough.** A route whose backend speaks the client's
  API forwards the request with only the model renamed.
- **Client keys and store persistence** are configuration options; see
  [configuration.md](configuration.md).

### Where the implementation differs

- **Stop sequences.** After a match the backend keeps generating;
  later output is suppressed, and the stream runs to its end so that
  the final usage is accurate. The client therefore waits for the rest
  of the generation, which is billed.
- **Several outputs for one call_id.** The design leaves this open.
  The first output pairs with the call; the others become plain user
  text.
- **`allowed_tools`** keeps the full tool list, as the design says, but
  the adapter does not check whether the model called a disallowed
  tool.
- **Context management in direction 1.** `clear_thinking_*` keeps the
  thinking of the last `keep` assistant messages that have thinking
  (default 1). `clear_tool_uses_*` estimates the input size and, above
  the trigger (default 100,000 tokens), replaces the results of all
  but the last `keep` tool uses (default 3) with a placeholder. These
  are approximations of Anthropic's server-side behavior.
- **`truncation: auto`** becomes compaction only when the capability
  table gives an `auto_compact_threshold`; otherwise it is dropped.
- **`pause_turn` limit.** When the continuation limit is reached, the
  response ends as `incomplete` with reason `max_output_tokens`, the
  nearest value OpenAI clients know.
- **Web search citations** become one `url_citation` spanning the
  cited text block, with code point indexes.
- **Anthropic MCP tool records** (`mcp_tool_use`, `mcp_tool_result`)
  are kept in the stored Anthropic message but produce no Responses
  item.
- **`item_reference`** resolves only against entries held in memory.
- **`count_tokens`** uses the backend's `/responses/input_tokens`
  endpoint when the capability table enables it; otherwise it
  estimates (see `tokens.c`).
- **Not implemented:** the CLIProxyAPI option that turns commentary
  into thinking, and the prefix-check beta setting
  `thinking.block_binding.prefix_mismatch_behavior`.
