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
it needs and checks every object it reads against a list of the
members it understands: the top level, messages and input items,
content blocks and parts, tools (including namespace members),
`thinking`, `reasoning`, `text`, and `tool_choice`. An unknown field is
not swallowed: it is a DROP recorded under its path, such as
`tools.defer_loading`, and in strict mode it is a REJECT.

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
   open, and emulates stop sequences. As the design says, the backend
   keeps generating after a stop sequence matches and those tokens are
   billed; the rest of the output is suppressed and the stream runs to
   its end so the final usage is accurate.
5. While the backend is silent for `ping_interval_seconds`, the
   handler keeps the client's connection alive: a `ping` event, or an
   SSE comment before `message_start`. When that happens before the
   backend's first byte, the 200 is already committed, so a backend
   error that follows arrives as an `error` event in the stream rather
   than as an HTTP status.
6. A non-streaming Response goes through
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
   mid-conversation system messages, repairs tool pairing, keeps the
   kept thinking contiguous, sanitizes tool names, and maps the
   settings. The stored history goes in first, unchanged, so the
   prefix sent to Anthropic stays stable.
3. The backend is called. On `pause_turn` the handler appends the
   assistant content so far and calls again, up to `pause_turn_limit`
   times, within the same client response.
4. `responses_stream` emits `response.*` events numbered by
   `sequence_number` and accumulates the Response, plus the assistant
   message in Anthropic form. With `tool_choice.allowed_tools`, it
   flags a call to a tool outside the allowed set as
   `tool_choice.allowed_tools.violation`. A silent backend gets
   keep-alive comments, as in direction 1; once the response is
   committed, a backend error arrives as `response.failed`.
5. With `store` true (the Responses default), the handler writes the
   Response, the conversation's Responses items, and the Anthropic
   messages and system blocks to the store.

Reasoning round trip: a thinking block becomes a reasoning item whose
`encrypted_content` is `xlt1:` + base64 of `{"signature"}`;
redacted_thinking carries `{"data"}`. The carrier works with
`store: false` as well, so stateless clients that resend history still
round-trip.

Blocks with no Responses counterpart travel the same way. Server tool
calls and their results (web search, web fetch, code execution), MCP
blocks, and unknown blocks each get a reasoning item with an empty
summary right after them, carrying `{"blocks": [...]}`; a text block's
citations get one carrying `{"citations": [...], "part": k}`. Web
search still appears as a `web_search_call` item and its citations as
`url_citation` annotations, for the client to show; the carriers are
what come back. A client resending its history therefore gives back
exactly the blocks the model produced, and a test converts every
recorded stream's output back to check that it does.

Preserved thinking: models that keep earlier thinking check that the
prefix before each thinking block is unchanged. The conversion is
deterministic for that reason, and kept thinking stays contiguous:
when reasoning without the carrier is dropped where later thinking is
kept, all thinking before that gap is dropped too, so only the newest
run remains. With `prefix_mismatch_drop_block` in the capability
table, the request sets
`thinking.block_binding.prefix_mismatch_behavior: drop_block`, so the
backend drops blocks that fail the check instead of returning 400.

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

- **Several outputs for one call_id.** The design leaves this open.
  The first output pairs with the call; the others become plain user
  text.
- **Message item done events.** The design holds a message item's
  `output_item.done` until the next non-text block; the adapter holds
  it until a tool call or `message_delta`, so the phase is right when
  a thinking block sits between text and a tool call.
- **Annotations** are emitted at the end of their text block rather
  than when the citation arrives, because the indexes need the text.
  Web search citations become one `url_citation` spanning the cited
  block, with code point indexes.
- **Context management in direction 1.** `clear_thinking_*` keeps the
  thinking of the last `keep` assistant messages that have thinking
  (default 1). `clear_tool_uses_*` estimates the input size and, above
  the trigger (default 100,000 tokens), replaces the results of all
  but the last `keep` tool uses (default 3) with a placeholder. These
  are approximations of Anthropic's server-side behavior.
- **`truncation: auto`** becomes compaction when the capability table
  gives an `auto_compact_threshold`. Otherwise, with a `context_window`,
  the oldest turns are dropped until the estimated input and
  `max_tokens` fit; a turn goes whole, so no tool_result loses its
  tool_use, and the last user turn stays. With neither, it is dropped.
- **`pause_turn` limit.** When the continuation limit is reached, the
  response ends as `incomplete` with reason `max_output_tokens`, the
  nearest value OpenAI clients know.
- **`apply_patch`** calls are validated at the end (operation type,
  path, diff). An invalid one is sent with `status: incomplete`, so
  the client treats it as failed rather than applying it.
- **Per-turn controls.** Claude Code's `per-turn-control` beta puts an
  `output_config` on mid-conversation system messages; it is recorded
  as a DROP (`messages.output_config`). Namespace descriptions are
  dropped the same way; each member keeps its own description.
- **`item_reference`** resolves only against entries held in memory.
- **`count_tokens`** uses the backend's `/responses/input_tokens`
  endpoint when the capability table enables it. Otherwise it
  estimates, and calibrates the estimate per backend model against
  the input counts the backend reports for real requests, instead of
  running a tokenizer: no tokenizer matches every backend, and their
  vocabularies are megabytes of data.
- **Defaults.** Forced tool use is assumed unsupported
  (`supports_forced_tool: false`), because the newest Claude models
  reject it; a forced choice becomes `auto` and is recorded. Messages
  backends get `anthropic-version: 2026-10-21`, the version the design
  is written against. Both are configurable.
- **Commentary as thinking** (the design's optional CLIProxyAPI
  behavior) is off by default; `commentary_as_thinking` turns it on for
  clients that enable thinking. A commentary message becomes a
  thinking block whose signature carries `{"kind": "commentary",
  "text"}`, and the next turn restores the commentary message. The
  phase a backend reports when a message starts may change by its end
  (DeepSeek adds a message as `final_answer` and finishes it as
  `commentary`), so message text is held until the item ends unless
  `phase_at_start` says the backend commits the phase up front. Held
  text reaches the client in one piece, later than it would stream.
