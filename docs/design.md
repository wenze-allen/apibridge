> This is the design specification apibridge implements, converted
> from the original document of the same title. Where the
> implementation deviates from it or goes beyond it, see
> [architecture.md](architecture.md#deviations-and-extensions).

# OpenAI Responses ↔ Anthropic Messages Conversion: Design, Field Mappings, and Degradation Rules

Nov 27, 2026 · Allen

## Overview: design principles

Both directions use the same skeleton: parse with the official SDK
types, convert with pairwise pure functions, stream through one stateful
adapter, and run every field through a degradation table. This is
distilled from how NeMo Gym, ccproxy-api, Bifrost, and LiteLLM do it,
and from the bugs they hit.

1. **Convert pairwise, with no intermediate format.** LiteLLM and
   Bifrost talk to dozens of providers, so they convert into their own
   intermediate format first, which keeps only what every provider
   shares. With just two formats, direct functions such as
   messages_to_responses lose the least information.
2. **Use the official SDK types as the schema.** On the way in, use
   MessageCreateParams / RawMessageStreamEvent from anthropic; on the
   way out, ResponseCreateParams / ResponseStreamEvent from openai (and
   the reverse). Unknown fields are not silently swallowed; they go
   through the degradation table.
3. **The conversion layer is pure functions and never touches HTTP.**
   This is NeMo Gym's approach: take and return dicts or Pydantic
   objects, and keep transport, retries, and validation outside. That is
   what makes unit tests on recorded traffic possible.
4. **Streaming is a stateful adapter.** The interface is feed(event) ->
   list[event] plus finish() -> list[event]. Internally it tracks which
   block is open, accumulated usage, and whether a tool call has
   appeared. ccproxy-api and CLIProxyAPI split it this way.
5. **Carry opaque data that only the same backend understands.** The
   other side cannot decode a thinking signature or encrypted reasoning,
   but it must be sent back unchanged next turn. NeMo wraps it in a
   string field of the other format behind a prefix and unwraps it next
   turn.

Every field in the mapping tables gets one of five levels, used
throughout the doc:

| Level | Meaning | Example |
|---|---|---|
| MAP | Semantically equivalent; only the name or structure changes | system ↔ instructions |
| APPROX | A counterpart exists but the semantics differ; approximate and log | budget_tokens ↔ reasoning.effort |
| CARRY | Meaningful only to the same backend; carry it opaquely for the round trip | thinking signature, encrypted_content |
| DROP | No counterpart, and dropping it does not break correctness; drop and log | top_k |
| REJECT | No counterpart, and dropping it would make the result wrong; return 400 | Server-side tools the client expects to run |

APPROX and DROP must leave a trace in the logs or a response header (for
example x-translator-dropped: top_k). Turning them into REJECT is a
config option that can only move in the stricter direction.

## Direction 1 approach: Messages client → Responses backend

The core of this direction is "stateless calls, with encrypted reasoning
carried inside thinking blocks." A Messages client sends the full
history every turn, so the backend call always uses store: false, never
previous_response_id, and gets reasoning.encrypted_content back. The
typical case is Claude Code on GPT models; LiteLLM takes this path too
when a /v1/messages request targets an openai/* model.

1. **Parse the request**: validate with MessageCreateParams. Accept both
   x-api-key and Authorization: Bearer for auth (SDKs send the latter
   from API version 2026-10-21 on). Use the anthropic-version and
   anthropic-beta headers only to tell what the client expects; do not
   forward them.
2. **Route the model**: map claude-* names to backend models in config
   outside the converter; the conversion functions do not know model
   names.
3. **Convert the request**: system → instructions (or the first
   developer message); flatten messages into input items.
4. **Fixed fields**: add store: false. OpenAI then returns
   reasoning.encrypted_content by default; you can still send include:
   ["reasoning.encrypted_content"] as a safeguard.
5. **Streaming**: the adapter turns response.* events into message_start
   → content_block_* → message_delta → message_stop.
6. **Non-streaming**: convert the Response object into a Message in one
   pass.
7. **Side endpoint**: /v1/messages/count_tokens needs its own
   implementation. Call the backend's token-counting endpoint if it has
   one; otherwise estimate with a tokenizer.

Step 3's flattening is where structure most often goes wrong. Anthropic
groups content blocks by role, while Responses is a flat list of items,
so one message often becomes several items, and their order must be
kept:

- assistant [thinking, text, tool_use, tool_use] → reasoning, message
  (output_text), function_call, function_call
- user [tool_result, tool_result, text] → function_call_output,
  function_call_output, message (input_text)

function_call_output is a top-level item; it cannot sit inside a user
message.

## Direction 1: request field mappings (Anthropic → Responses)

Most fields are MAP; the real decisions are thinking, cache_control,
stop_sequences, and server-side tools. The tables follow both providers'
docs as of 2026-11; some choices follow LiteLLM's
responses_adapters/transformation.py.

### Top-level parameters

| Anthropic | Responses | Level | Notes |
|---|---|---|---|
| model | model | MAP | Renamed through the outer routing table |
| max_tokens | max_output_tokens | MAP | Both count reasoning tokens toward the limit; Responses minimum is 16 |
| system (string) | instructions | MAP |  |
| system (blocks) | instructions or a developer message | APPROX | Without cache_control, join with \n into instructions. With it, emit the first developer message instead so the breakpoints have somewhere to go; OpenAI also documents that from GPT-6.2 on, top-level instructions sit after input and cache breakpoints and are billed as uncached input |
| stream | stream | MAP |  |
| temperature, top_p | Same names | MAP | DROP when the backend model rejects them (per model config) |
| top_k | — | DROP | LiteLLM also drops it silently |
| stop_sequences | — | APPROX | Responses has no stop parameter. The adapter scans output text, truncates on a hit, and returns stop_reason: stop_sequence. Backend tokens are still billed |
| metadata.user_id | safety_identifier + prompt_cache_key | MAP | prompt_cache_key replaces the old user. Both are truncated to 64 characters: the API reference gives safety_identifier a 128 limit, but OpenAI rejects longer than 64, and Claude Code sends 150+ (a JSON string with device_id, account_uuid, and session_id). prompt_cache_key is truncated to 64 as LiteLLM does |
| service_tier | service_tier | APPROX | auto → auto, standard_only → default |
| output_config.format | text.format | MAP | {type: json_schema, name, schema, strict}; send strict: false explicitly when it is not given |
| context_management | context_management | APPROX | Only compact_* becomes {type: compaction, compact_threshold}; apply clear_tool_uses_* and clear_thinking_* locally before conversion (as LiteLLM does) |
| mcp_servers | tools[type=mcp] | APPROX | name → server_label, url → server_url |
| container | — | REJECT | No cross-provider equivalent for execution containers |
| (always added) | store: false, include: ["reasoning.encrypted_content"] | — | With store: false OpenAI already returns encrypted_content by default, so include is only a safeguard; turn it off for non-reasoning models via the capability table |

### thinking → reasoning

| Anthropic | Responses | Level | Notes |
|---|---|---|---|
| thinking: {type: adaptive} + output_config.effort | reasoning.effort | MAP | low / medium / high / xhigh / max map by name |
| thinking: {type: enabled, budget_tokens} | reasoning.effort | APPROX | Legacy form; bucket it: ≥ 10000 high, ≥ 5000 medium, ≥ 2000 low, otherwise minimal (same as LiteLLM) |
| thinking: {type: disabled} or absent | reasoning.effort: none | APPROX | Use minimal if the backend model does not support none |
| thinking.display: summarized | reasoning.summary: auto | APPROX |  |
| thinking.display: omitted | No summary | APPROX | The thinking block's text is an empty string; only the signature remains |
| (history carries thinking from earlier turns) | reasoning.context: all_turns | APPROX | Optional. Lets OpenAI use reasoning from earlier turns, closer to Claude keeping prior thinking. Already the default on GPT-5.6; earlier models default to current_turn. The API skips reasoning from another model family on its own |

### content blocks → input items

| Anthropic block | Responses item | Level | Notes |
|---|---|---|---|
| user text | input_text in message(user) | MAP |  |
| image (base64 / url) | input_image | MAP | base64 becomes a data URI |
| image / document (file_id) | — | REJECT | The two providers' file stores do not interoperate |
| document (PDF base64) | input_file.file_data | APPROX | citations config is DROP; title, page numbers, and citation locations cannot be restored |
| tool_result | Top-level function_call_output | MAP | call_id = tool_use_id; content is a string or an input_text / input_image array |
| tool_result.is_error | — | APPROX | Responses has no error flag; prepend an error marker line to the output |
| assistant text (a tool_use follows in the same turn) | message(assistant), phase: commentary | APPROX | OpenAI asks you to keep phase when replaying; Anthropic has no such field, so infer it from position |
| assistant text (last text of the turn) | message(assistant), phase: final_answer | APPROX | Same as above |
| tool_use | Top-level function_call | MAP | call_id = id, arguments = JSON.stringify(input) |
| thinking (signature with the xlt1: prefix) | reasoning item | CARRY | Restore id and encrypted_content |
| thinking / redacted_thinking (no prefix) | — | DROP | Came from a real Claude; OpenAI cannot use it |
| server_tool_use, *_tool_result | — | DROP | Records of Anthropic server tools in history |
| cache_control on any block | prompt_cache_breakpoint on a content part | APPROX | No ttl (5-minute default) → 30m, 1h → 12h. OpenAI allows at most 4 cache writes per request and implicit mode takes one, leaving 3 explicit breakpoints; keep the last 3 if there are more. Breakpoints go on content blocks inside an input message (OpenAI's examples use input_text); those on tools are DROP |

### tools and tool_choice

| Anthropic | Responses | Level | Notes |
|---|---|---|---|
| Custom tool {name, description, input_schema} | {type: function, name, description, parameters} | MAP | Send strict explicitly: when it is omitted, OpenAI turns strict on whenever the schema is compatible |
| web_search_* | {type: web_search} | APPROX | allowed_domains → filters.allowed_domains; max_uses → max_tool_calls (the latter is one limit shared by all built-in tools) |
| Other server tools (code_execution, web_fetch, bash, text_editor, computer, memory) | — | REJECT | Do not pretend to support them |
| tool_choice: auto | "auto" | MAP |  |
| tool_choice: any | "required" | MAP |  |
| tool_choice: {type: tool, name} | {type: function, name} | MAP |  |
| tool_choice: none | "none" | MAP |  |
| disable_parallel_tool_use: true | parallel_tool_calls: false | MAP |  |

## Direction 1: response and streaming mappings (Responses → Anthropic)

stop_reason must depend on whether a function_call appeared anywhere in
the output, not only on the final status. Bifrost's stop_reason bug came
from forgetting this in streams that mix text and tool calls.

### Non-streaming: Response → Message

| Responses | Anthropic | Level | Notes |
|---|---|---|---|
| id | id | APPROX | Add a msg_ prefix; clients treat it as an opaque string |
| model | model | APPROX | Return the name the client requested, so the client's model logic is not confused |
| reasoning item | thinking block | CARRY | thinking = summary texts joined by blank lines, signature = xlt1: + {id, encrypted_content} |
| message.output_text | text block | MAP |  |
| output_text.annotations | — | DROP | Anthropic citations need its own encrypted_index, which cannot be forged |
| message.refusal | text block + stop_reason: refusal | APPROX |  |
| function_call | tool_use block | MAP | id = call_id, input = JSON.parse(arguments); on a parse failure use {} and log |
| web_search_call and other built-in tool records | — | DROP | The results are already reflected in the text |
| usage | usage | APPROX | See "Hard parts shared by both directions" for the arithmetic |

Order for deciding stop_reason:

1. status: failed → produce no message; return an Anthropic error
   instead.
2. incomplete_details.reason: max_output_tokens → max_tokens. This
   reason also covers running out of context window, so it cannot be
   turned back into model_context_window_exceeded.
3. incomplete_details.reason: content_filter, or a refusal part in the
   output → refusal.
4. The adapter's emulated stop sequence matched → stop_sequence, with
   stop_sequence set to the matched string.
5. A function_call appeared in the output → tool_use.
6. max_messages, steered, or an unknown reason → end_turn, and log it
   (CLIProxyAPI also maps unknown reasons to end_turn). steered relates
   to WebSocket response.steer, not to running out of tokens.
7. Anything else → end_turn.

### Streaming: response.* → Anthropic SSE

Adapter state: the next block index, the currently open block (keyed by
output_index + content_index), whether a function_call has been seen,
and the stop-sequence scan buffer. Only one Anthropic block may be open
at a time; close the old one before opening a new one.

| Responses event | Anthropic events emitted |
|---|---|
| response.created | message_start (content: []; usage starts at 0 as a provisional value, and the final value arrives in message_delta) |
| response.in_progress | Ignore; never send a second message_start |
| output_item.added (reasoning) | content_block_start thinking (thinking: "", signature: ""); any encrypted_content here is only a fallback |
| reasoning_summary_text.delta | content_block_delta + thinking_delta |
| reasoning_summary_part.added (from the 2nd part on) | thinking_delta with \n\n; one reasoning item stays one thinking block |
| output_item.done (reasoning) | If no summary delta arrived, backfill it from the item. Send signature_delta exactly once, using the encrypted_content from done, then content_block_stop |
| content_part.added (output_text / refusal) | content_block_start text |
| output_text.delta, refusal.delta | text_delta (through the stop-sequence scanner first, which holds back a tail of the longest stop string's length − 1) |
| content_part.done | content_block_stop |
| output_item.done (message) | If no text was streamed, emit it from the full content (CLIProxyAPI); if part was streamed, verify the prefix and emit only the missing suffix (Bifrost) |
| output_item.added (function_call) | Create state, aliased by output_index / call_id / item_id. If it has a name and no other tool is open, send content_block_start tool_use (id = call_id, input: {}) and record "tool seen" |
| function_call_arguments.delta | The active call sends input_json_delta; other parallel calls are buffered |
| function_call_arguments.done | Do not close the block. If no delta ever arrived, send the full arguments once (LiteLLM) |
| output_item.done (function_call) | content_block_stop, then open the next queued call |
| Built-in tool events (web_search_call.*) | Ignore |
| response.completed / response.incomplete | Flush unclosed tools and deferred events first, then send message_delta (stop_reason, stop_sequence, final usage) and message_stop |
| response.failed, error | event: error, with type mapped from the error code to api_error / overloaded_error / rate_limit_error; no message_stop |
| EOF before a terminal event | event: error (truncated) |
| Backend silent for a long time | Send ping periodically |

Rules taken from existing projects:

- **Allocate block indexes yourself**: one Responses item can expand
  into several Anthropic blocks, so output_index cannot be used as the
  index directly (Bifrost).
- **Serialize parallel tool calls**: only one tool_use block sends
  input_json_delta at any time. Text and reasoning events that arrive
  while it is open go to a deferred queue and are replayed in order once
  the tool queue drains; errors and terminal events are never deferred
  (CLIProxyAPI).
- **Names can arrive late**: a function_call may be added before it has
  a name. Create its state without taking a block index; drop and log
  any call still unnamed at the terminal event.
- **Commentary**: by default a phase: commentary message is plain text.
  CLIProxyAPI turns it into thinking with a private marker and restores
  the phase on replay; that can be an option.

## Direction 1: degradation rules

The default is "DROP and log what you do not recognize; REJECT what you
know you cannot do." Every decision reads the backend model's capability
table instead of being hard-coded in the conversion functions.

| Situation | Default handling | What the client gets |
|---|---|---|
| container, file_id sources, unsupported server tools | REJECT | 400 invalid_request_error naming the field |
| top_k, citations config, cache_control on non-text blocks | DROP | Normal response; a header lists the dropped fields |
| Backend model rejects temperature / top_p | DROP | Same as above |
| thinking / redacted_thinking without the xlt1: prefix | DROP | Same as above |
| Backend does not support effort: none / xhigh / max | APPROX: nearest available level | Same as above |
| Backend does not support prompt_cache_breakpoint | DROP | Same as above; only prompt_cache_key automatic caching remains |
| stop_sequences | APPROX: adapter scans and truncates | Normal response, stop_reason: stop_sequence |
| Backend returns 400 over invalid encrypted_content (defensive only: OpenAI documents that reasoning from another model family is skipped automatically, without an error) | Remove all reasoning items and retry once | Normal response; log the retry |
| function_call.arguments is not valid JSON (usually hit max tokens) | APPROX: input: {} | stop_reason: max_tokens, so the client handles it |
| /v1/messages/count_tokens | APPROX: backend counting endpoint or a local tokenizer | Return {input_tokens} |

Two switches:

- strict: turns every request-side APPROX and DROP into REJECT. Use it
  in testing to find what the client actually sends that you do not
  handle.
- Model capability table: one entry per backend model, with fields such
  as supports_sampling, supports_encrypted_reasoning, effort_levels,
  supports_cache_breakpoint. A new model only needs a config change, not
  a code change.

## Direction 2 approach: Responses client → Messages backend

This direction adds two jobs that direction 1 does not have:
implementing Responses' server-side state yourself, and keeping the
prefix sent to Anthropic identical in content and order every turn. The
typical case is Codex CLI on Claude; ferryllm, sandbox0-ai/llmproxy, and
Bifrost's /v1/responses all work in this direction.

1. **Parse the request**: validate with ResponseCreateParams. Scan first
   for anything to REJECT (conversation, background, prompt, hosted
   tools) and return 400 early.
2. **Expand history**: if there is a previous_response_id, load the
   previous turn's full input + output items from the local store and
   put them before this request's input. The previous turn's top-level
   instructions do not carry over; use only this request's. A developer
   message in the original input stays in the history. Resolve
   item_reference in this step too.
3. **Route the model**: as in direction 1, outside the converter.
4. **Convert the request**: group the flat items by role into messages;
   join instructions and any leading system / developer messages into
   system. A system / developer message mid-conversation becomes a
   system message inside messages when the model supports it and the
   position is legal: it cannot be first, must directly follow a user
   turn, must precede an assistant turn or end the array, and cannot sit
   between a tool_use and its tool_result. Sonnet 5 does not support it.
   Otherwise it becomes tagged user text. Hoisting every system message
   to the top level is what some projects do (Anthropic's own OpenAI
   compatibility layer included), not an official equivalence.
5. **Caching**: Responses clients expect automatic caching. The simplest
   route is a top-level cache_control, which turns on Anthropic's
   automatic caching and takes one of the 4 breakpoint slots; convert
   the client's own prompt_cache_breakpoint into explicit breakpoints,
   at most 4 in total.
6. **Streaming**: the adapter turns Anthropic events into response.*,
   numbers each event with sequence_number, and accumulates a full
   Response for the final response.completed.
7. **Write back to the store**: when store is true (the Responses
   default), save this turn's input + output items for the next turn's
   previous_response_id and for GET /v1/responses/{id} (OpenAI itself
   keeps responses for 30 days by default). Anthropic's Message threads
   beta cannot replace this store: it is best-effort, expires after 5
   idle minutes, is deleted within at most 1 hour, returns 404
   thread_not_found when it cannot continue, and Anthropic asks
   applications to keep their own full history anyway.

### Grouping rules

Responses items are flat; Anthropic wants alternating user / assistant
turns:

- Consecutive reasoning, assistant message, and function_call items →
  one assistant message, with blocks in item order.
- Consecutive function_call_output items → tool_result blocks in one
  user message (Bifrost's approach). User text that follows right after
  is merged in, after all the tool_result blocks.
- Every tool_use needs a matching tool_result in the next user message,
  or Anthropic returns 400.

### Prefix stability

Models that keep earlier thinking run a prefix check: if the content or
order of system, tools, or an earlier message changes, the check fails.
Whether a failure returns 400 depends on the model: Fable 5.2 and Mythos
5.2 / 5.1 return 400, Opus 5.5, Sonnet 5.5, and Haiku 5.5 may or may
not, and Opus 5 does not check. The beta setting
thinking.block_binding.prefix_mismatch_behavior: drop_block drops the
invalid blocks and lets the request succeed. The check compares parsed
JSON, so whitespace and object key order do not matter. The conversion
must therefore be deterministic:

- Keep tools in the order the client sent them; deduplicating or
  filtering changes the prefix.
- Put nothing that changes per turn into system, such as timestamps or
  request IDs.
- The same history must produce the same content and order whether the
  client resends it or it is expanded from the store. Store the
  converted Anthropic blocks directly instead of reconverting each time.
- The tool name table (next section) must rebuild to the same result
  from the same request.

## Direction 2: request field mappings (Responses → Anthropic)

This direction has noticeably more REJECT and DROP: the Responses
surface is large, and new Claude models reject all sampling parameters.

### Top-level parameters

| Responses | Anthropic | Level | Notes |
|---|---|---|---|
| model | model | MAP | Through the routing table |
| instructions | system | MAP |  |
| input (string) | One user message | MAP |  |
| max_output_tokens | max_tokens | MAP | Required by Anthropic; use the capability table's default when absent |
| stream | stream | MAP |  |
| temperature, top_p | — | DROP | 5.x and other new models return 400 on non-default values; from API version 2026-10-21 every model rejects them |
| top_logprobs, include: message.output_text.logprobs | — | REJECT | Anthropic has no logprobs |
| reasoning.effort | thinking: {type: adaptive} + output_config.effort | MAP | low / medium / high / xhigh / max by name |
| reasoning.effort: minimal | effort: low | APPROX |  |
| reasoning.effort: none | thinking: {type: disabled} | APPROX | Only on models that can turn thinking off; otherwise effort: low |
| reasoning.effort (older models) | thinking: {type: enabled, budget_tokens} | APPROX | For models that only support enabled, use per-level budgets from the capability table, minimum 1024 |
| reasoning.summary (auto / concise / detailed) | thinking.display: summarized | APPROX | When absent, use omitted to cut time to first token |
| reasoning.context, reasoning.mode | — | DROP |  |
| text.format: json_schema | output_config.format | MAP |  |
| text.format: json_object | output_config.format + {type: object} | APPROX |  |
| text.verbosity | — | DROP | OpenRouter maps it to effort, but that collides with reasoning.effort; not recommended |
| parallel_tool_calls: false | tool_choice.disable_parallel_tool_use: true | MAP | Add it only when tools remain and tool_choice is not none (CLIProxyAPI) |
| max_tool_calls | web search max_uses | APPROX | No counterpart for other tools; DROP |
| safety_identifier (or the old user) | metadata.user_id | MAP |  |
| prompt_cache_key | — | DROP | Handled by automatic cache_control instead |
| service_tier | service_tier | APPROX | auto → auto, default → standard_only, anything else → auto |
| metadata, stream_options | — | DROP |  |
| context_management: [{type: compaction, compact_threshold}] | context_management.edits: [{type: compact_20260112, trigger: {type: input_tokens, value}}] | APPROX | The reverse of LiteLLM's direction 1 mapping; Anthropic's trigger must be at least 50,000 tokens, so raise lower values (OpenAI allows as low as 1,000) |
| truncation: auto | — | APPROX | Use the compaction row above, or drop the oldest turns locally |
| store, previous_response_id | — | APPROX | Implemented by the local store; not sent to the backend |
| conversation, background, prompt | — | REJECT | Unless you also implement the matching management APIs |

### input items → messages / content blocks

| Responses item | Anthropic | Level | Notes |
|---|---|---|---|
| input_text in message(user) | user text block | MAP |  |
| input_text.prompt_cache_breakpoint | cache_control | APPROX | ttl 30m → no ttl (5-minute default), 12h → 1h; at most 4 together with automatic caching |
| input_image (data URI / URL) | image block (base64 / url) | MAP | detail is DROP |
| input_file (file_data / file_url) | document block | APPROX | PDF and text/plain can be converted |
| input_image / input_file (file_id) | — | REJECT |  |
| input_audio | — | DROP | If a user turn becomes empty as a result, REJECT (CLIProxyAPI checks turn by turn) |
| Leading message(system / developer) | system | MAP |  |
| Mid-conversation message(system / developer) | A system message inside messages | MAP | The position must be legal (see step 4 of the direction 2 approach); otherwise merge it into the next user turn's text inside a tag (APPROX). System messages carry operator authority, so never put tool output in them; hoisting to the top-level system changes the prefix |
| output_text in message(assistant) | assistant text block | MAP | phase cannot be sent, but keep it in the store and return it unchanged on GET |
| assistant refusal part | assistant text block | APPROX | The refusal type signal is lost |
| reasoning (encrypted_content with xlt1:) | thinking / redacted_thinking | CARRY | Restore signature or data; the order must not change |
| reasoning (no prefix, or summary only) | — | DROP | A signature cannot be forged |
| function_call | assistant tool_use | MAP | id = call_id; input = JSON.parse(arguments), or {} if that is not a valid JSON object (CLIProxyAPI); name goes through the name table |
| function_call_output | user tool_result | MAP | tool_use_id = call_id; status: incomplete → is_error: true; pairing rules are in the degradation section |
| custom_tool_call / custom_tool_call_output | tool_use / tool_result | APPROX | Wrap the free text as {input: "<raw text>"} |
| item_reference | Resolved from the store | APPROX | REJECT if the store does not have it |
| compaction (from OpenAI) | — | DROP | Cannot be decrypted |
| Hosted tool records (file_search_call, code_interpreter_call, …) | — | DROP |  |

### tools and tool_choice

| Responses | Anthropic | Level | Notes |
|---|---|---|---|
| {type: function, name, description, parameters, strict} | {name, description, input_schema, strict} | MAP | If parameters is null, use {type: object, properties: {}} |
| Tool names (including names qualified by a namespace) | Names from the name table | APPROX | Anthropic tool names are capped at 64 characters. Valid names stay as they are; others are sanitized, then made unique with a prefix of at most 53 characters plus a 10-hex-digit SHA-256 suffix. The table is rebuilt from the same request's tools and history and reversed on the response path (CLIProxyAPI) |
| {type: custom} (free text / grammar) | Custom tool with a required input: string | APPROX | The grammar constraint is lost; do not treat it as an ordinary JSON function |
| shell, local_shell, apply_patch (client-executed) | Custom tool with a synthesized schema | APPROX | Convert back to the matching call item type on the response path, one by one; CLIProxyAPI has a dedicated schema and end validation for apply_patch |
| web_search | web_search_20250305 | APPROX | Keep allowed_domains, user_location, max_uses; drop the declaration entirely when external_web_access: false (CLIProxyAPI) |
| mcp | mcp_servers | APPROX | REJECT if require_approval is not never |
| file_search, code_interpreter, image_generation, computer*, tool_search, programmatic_tool_calling | — | REJECT |  |
| tool_choice: auto / none | auto / none | MAP |  |
| tool_choice: required | any | MAP | Opus 5.5, Sonnet 5.5, and others reject forced tool use: downgrade to auto by default, configurable to REJECT |
| tool_choice: {type: function, name} | {type: tool, name} | MAP | Reverse it through the name table first and confirm the tool is still available; the forced-tool limit above applies |
| tool_choice: allowed_tools | — | APPROX | Filtering tools changes the prefix. By default keep the full tools list and have the adapter check whether the model called a disallowed tool; CLIProxyAPI filters directly |

## Direction 2: response and streaming mappings (Anthropic → Responses)

The adapter in this direction must emit and accumulate at the same time:
Responses .done events carry the full content, and the final
response.completed carries the whole Response.

### Non-streaming: Message → Response

| Anthropic | Responses | Level | Notes |
|---|---|---|---|
| id | id | APPROX | Generate your own resp_…, matching the store key |
| — | created_at | — | Use the real timestamp, not 0 |
| model | model | APPROX | Return the name the client requested |
| (request parameters) | instructions, tools, tool_choice, reasoning, text, etc. | MAP | The Response object echoes the request settings; fill them from what the client sent |
| thinking | reasoning item | CARRY | summary = [{type: summary_text, text}], encrypted_content = xlt1: + signature; with display: omitted, summary is an empty array |
| redacted_thinking | reasoning item | CARRY | Empty summary, encrypted_content = xlt1: + data |
| Consecutive text blocks | One message item, one output_text part per block | MAP |  |
| (phase) | message.phase | APPROX | A tool_use follows in the same turn → commentary; the last text → final_answer |
| text.citations | output_text.annotations (url_citation) | APPROX | Compute start / end indexes on the joined text; sandbox0-ai/llmproxy does this |
| tool_use | function_call | MAP | Generate id as fc_…; call_id = tool_use.id; arguments = JSON.stringify(input); restore the name through the name table |
| tool_use (synthesized shell / apply_patch tools) | The matching call item | APPROX | Convert back using the rules from the request side |
| server_tool_use + web_search_tool_result | web_search_call | APPROX | action.query comes from input.query; sources keep only url and title |
| container and other fields | — | DROP |  |
| usage | usage | MAP | See "Hard parts shared by both directions" for the arithmetic |

### Terminal status

| stop_reason | status | incomplete_details.reason |
|---|---|---|
| end_turn, tool_use, stop_sequence | completed | — |
| max_tokens | incomplete | max_output_tokens |
| model_context_window_exceeded | incomplete | max_output_tokens (OpenAI itself uses this reason when the context runs out) |
| refusal | incomplete | content_filter |
| pause_turn | Not returned to the client | The converter appends the assistant content and calls again, up to a limit. This is a design choice: CLIProxyAPI only supports the client resending |

### Streaming: Anthropic SSE → response.*

Every emitted event carries an increasing sequence_number, starting at
0. The adapter accumulates the text of each part, the arguments of each
call, and the summary and signature of each reasoning item.

| Anthropic event | Responses events emitted |
|---|---|
| message_start | response.created (status: in_progress, output: []), response.in_progress |
| content_block_start thinking | output_item.added reasoning (id: rs_…, summary: []); with display: summarized, also reasoning_summary_part.added |
| thinking_delta | reasoning_summary_text.delta |
| signature_delta | Buffer only; no event |
| content_block_stop (thinking) | reasoning_summary_text.done, reasoning_summary_part.done, output_item.done (with summary and encrypted_content) |
| content_block_start redacted_thinking | Arrives whole, with no deltas: send output_item.added + output_item.done right away |
| content_block_start text | If no message item is open, send output_item.added message first; then content_part.added output_text |
| text_delta | output_text.delta |
| citations_delta | output_text.annotation.added |
| content_block_stop (text) | output_text.done (full text), content_part.done. Hold the message item's output_item.done until the next non-text block or message_delta |
| content_block_start tool_use | output_item.added function_call (arguments: "", status: in_progress) |
| input_json_delta | function_call_arguments.delta |
| content_block_stop (tool_use) | function_call_arguments.done (the full string, no need to parse it), output_item.done |
| server_tool_use and web_search_tool_result | output_item.added web_search_call, web_search_call.in_progress / searching / completed, output_item.done |
| message_delta | Record stop_reason and cumulative usage |
| message_stop | response.completed or response.incomplete (with the full Response) |
| ping | Not forwarded |
| error, or EOF without message_stop | response.failed (with error) |

Fine-grained tool streaming allows the accumulated arguments to still be
incomplete JSON. This direction is the easy side of that: Responses
arguments is a string anyway, so pass it through and let the client deal
with it.

## Direction 2: degradation rules

Defaults in this direction are stricter than in direction 1. Responses
clients often assume the server does work for them (keeping state,
running tools); when the converter cannot, it has to say so.

| Situation | Default handling | What the client gets |
|---|---|---|
| previous_response_id not in the store | REJECT | 400, code: previous_response_not_found |
| conversation, background, prompt, an unresolvable item_reference | REJECT | 400, with param naming the field |
| Hosted tools (file_search, code_interpreter, image_generation, computer*) | REJECT | Same as above |
| top_logprobs, the logprobs include | REJECT | Same as above |
| temperature, top_p | DROP | Normal response; new Claude models reject all sampling parameters |
| Forced tool use (required / a named function) on a model that rejects it | APPROX: downgrade to auto | Normal response, logged; configurable to REJECT |
| The last input item is an assistant message (prefill) | REJECT | Claude 4.6 and later reject prefill. CLIProxyAPI removes the trailing assistant message instead, except when replaying a paused server tool |
| Only reasoning items left at the end of the input | DROP | Same as CLIProxyAPI stripping trailing thinking |
| Reasoning without the prefix, OpenAI compaction items | DROP | Normal response; a header lists the dropped fields |
| User text with non-empty citations, a document inside an assistant message | Strip during conversion | From API version 2026-10-21 these two inputs are rejected |
| max_output_tokens absent | Capability table default | Normal response |
| pause_turn | Continue internally; stop after the turn limit | incomplete |
| text.verbosity, reasoning.context / mode, metadata, prompt_cache_key, stream_options | DROP | Normal response |

### Tool pairing repair

Anthropic requires every tool_use to have a matching tool_result in the
next user message, with tool_result blocks before any plain text.
Responses history does not guarantee that, so borrow CLIProxyAPI's
approach:

1. Reserve every explicit call_id first, so an ID that a later output
   references cannot be taken by another result.
2. Match results without an ID by tool name, then FIFO.
3. Turn outputs that match no call into plain user text; give calls with
   no output an is_error: true interruption marker (CLIProxyAPI uses
   "Tool call was interrupted before any output was recorded.").
4. Move the real tool_result blocks to the front of that user message's
   content.

Steps 3 and 4 rewrite the meaning of the history, not just move fields,
so log every time they fire. CLIProxyAPI's code has no explicit rule for
several outputs with the same call_id; you need to decide that yourself.

### Store

- Store the converted Anthropic blocks and also the original Responses
  items (including phase). The first feeds the next turn; the second is
  returned unchanged on GET /v1/responses/{id}.
- Make the expiry configurable; DELETE /v1/responses/{id} must really
  delete.
- Requests with store: false are not written, but encrypted_content
  still carries the xlt1: carrier, so stateless clients that resend
  history can still round-trip.

## Hard parts shared by both directions

Whether reasoning survives the round trip unchanged is the dividing line
for converter quality; usage accounting and error formats come next.

### Reasoning round trip

In a tool-use loop, Anthropic requires the previous assistant turn's
thinking blocks (with signature) to be sent back unchanged. With store:
false, Responses carries reasoning state back through the reasoning
item's encrypted_content. Each side's data is understood only by the
backend that produced it, so this is CARRY, not MAP.

Approach (borrowed from NeMo Gym's prefix carrier):

- Define a prefix such as xlt1:, followed by base64(JSON).
- Direction 1: reasoning item → thinking block. thinking = the joined
  summary text, signature = xlt1: + {id, encrypted_content}. Next turn,
  a signature with the prefix is restored into a reasoning item.
- Direction 2: thinking block → reasoning item. summary = the thinking
  text, encrypted_content = xlt1: + {signature}; redacted_thinking →
  empty summary, encrypted_content = xlt1: + {data}.
- Foreign data without the prefix (for example, after a mid-conversation
  model switch) → DROP; do not force it on the other side.
- Kept thinking must stay contiguous: you may drop the oldest, the
  newest, or all of it, but not a segment in the middle.
- With store: false, OpenAI already returns encrypted_content by
  default, so include is only a safeguard. While streaming, use the
  reasoning item from output_item.done; the ciphertext in added may be
  incomplete.
- The carrier only means this converter recognizes the data and can send
  it back unchanged. It is not a signature the other service can verify.

Cautionary examples: Bifrost once dropped redacted_thinking on its
Responses path, and multi-turn tool use got 400s from upstream as a
result. LiteLLM turns assistant thinking into output_text, which makes
reasoning visible as text.

### Usage and cache accounting

Responses input_tokens includes cache hits; Anthropic input_tokens does
not, and cache reads and writes are two separate fields.

| Direction | Arithmetic |
|---|---|
| Responses → Anthropic | input_tokens = input − cached_tokens − cache_write_tokens (floor 0); cache_read_input_tokens = cached_tokens; cache_creation_input_tokens = cache_write_tokens; thinking_tokens = reasoning_tokens (capped at output) |
| Anthropic → Responses | input_tokens = input + cache_creation + cache_read; cached_tokens = cache_read; cache_write_tokens = cache_creation; reasoning_tokens = output_tokens_details.thinking_tokens |

The 5-minute / 1-hour sub-counts inside cache_creation are only a
breakdown; do not add them to the total again. Streaming usage is
cumulative, and a missing field, null, and 0 are three different cases:
for a missing field or null, omit the field so you do not overwrite a
count the client already has (Bifrost's approach); output 0 only for a
real 0.

### Error formats

- Anthropic: {"type":"error","error":{"type","message"}}; in a stream,
  event: error.
- OpenAI: {"error":{"message","type","param","code"}}; in a stream, a
  response.failed or error event.
- HTTP status codes mostly match. Turn Anthropic's 529 (overloaded) into
  503 for OpenAI clients so their retry logic kicks in.

### Stream termination and SSE parsing

- Only a protocol terminal event (message_stop, response.completed /
  incomplete / failed) ends a stream. If the network hits EOF before a
  terminal event, return a truncation error; do not invent a successful
  ending (Bifrost's SendStreamTruncatedError does exactly this).
- SSE separates events with a blank line and joins multiple data: lines
  with LF; line endings may be CRLF, CR, or LF. Strip exactly one space
  after the colon, treat lines starting with a colon as comments, and
  ignore a leading BOM. If the stream ends in the middle of an event,
  that incomplete event is not dispatched. Network read chunks are not
  event boundaries, so buffer yourself.
- If a refusal is only revealed at the end, text already sent cannot be
  taken back; the adapter can only add the refusal status at the end.
- When you synthesize deltas yourself, split on Unicode characters and
  never cut a multi-byte UTF-8 character (Bifrost sends one empty chunk
  first, then a chunk every 8 runes).
- In C: the data passed to libcurl's write callback is not
  NUL-terminated, can be any length (at most CURL_MAX_WRITE_SIZE,
  usually 16K), and does not line up with events. Returning
  CURL_WRITEFUNC_PAUSE means the chunk was not consumed, and it is
  delivered again after resuming; on resume, the write callback may run
  before curl_easy_pause returns.

### IDs

Keep tool call IDs one to one: tool_use.id ↔ call_id, the same string
both ways. Responses item ids (fc_…, msg_…, rs_…) are a separate field;
direction 2 must generate them and must not reuse call_id as an item id.

### Testing strategy

- Record real client requests (Claude Code, Codex CLI) and the backend's
  raw SSE as fixtures.
- The conversion functions are pure, so each fixture gets one golden
  output.
- Must-test cases: interleaved text and tool calls, parallel tool calls,
  multi-turn thinking + tools, redacted thinking, tool arguments cut off
  by max tokens, image input, and refusal.

## Reference projects

No single project can be copied wholesale, but each has a mechanism or
two worth borrowing. The CLIProxyAPI, Bifrost, and LiteLLM details cited
here come from a separate ChatGPT research report and were checked
against the source code at the fixed commits it cites. Only the code was
read; no tests were run. The one claim that could not be found in the
code (keeping the last of several outputs for the same call) has been
removed.

| Project | Worth borrowing | Watch out for |
|---|---|---|
| [NeMo Gym ](https://docs.nvidia.com/nemo/gym/v0.6.0/nemo-gym/nemo_gym/anthropic_converter.md)[anthropic_converter](https://docs.nvidia.com/nemo/gym/v0.6.0/nemo-gym/nemo_gym/anthropic_converter.md) (Python, Apache-2.0) | Pure functions, four conversion entry points, prefix carrier, cache usage arithmetic | Sends only non-streaming requests downstream; its SSE is synthesized from the complete response |
| [ccproxy-api](https://caddyglow.github.io/ccproxy-api/reference/ccproxy/llms/formatters/anthropic_to_openai/streams) (Python) | pydantic types, formatters split by direction, stateful stream adapters | Details not verified in depth here |
| [CLIProxyAPI](https://pkg.go.dev/github.com/router-for-me/CLIProxyAPI/v6@v6.2.38/internal/translator/codex/claude) (Go, MIT) | Reversible tool name table, tool pairing repair, queued parallel tool calls with deferred events, stop classification | Conversion functions take and return raw JSON bytes, with no types |
| [Bifrost](https://docs.getbifrost.ai/providers/supported-providers/anthropic) (Go, Apache-2.0) | Self-allocated block indexes, done events that emit only the missing suffix, missing / null / 0 distinction in usage, EOF treated as truncation | Once dropped redacted_thinking ([#5093](https://github.com/maximhq/bifrost/issues/5093)), and got stop_reason wrong in mixed streams ([#3638](https://github.com/maximhq/bifrost/issues/3638)); both make good test cases |
| [LiteLLM](https://docs.litellm.ai/docs/anthropic_unified/messages_to_responses_mapping) (Python, MIT core) | Documented mapping table, budget_tokens bucketing, metadata.user_id → prompt_cache_key, full arguments sent when only done arrives | Turns thinking into output_text; the reverse route detours through Chat Completions |
| [sandbox0-ai/llmproxy](https://github.com/sandbox0-ai/llmproxy) (Go) | Maps hosted web search / fetch and citations back to Responses shapes | Direction 2 only |
| [ferryllm](https://docs.rs/crate/ferryllm/0.3.1/source/docs/codex-bridge.md) (Rust) | Codex → Claude bridge, unified IR architecture | Small project, still at 0.x |

### Sources

Official pages and specs opened and checked:

- [Anthropic:
  Thinking](https://platform.claude.com/docs/en/build-with-claude/thinking)
- [Anthropic: Extended
  thinking](https://platform.claude.com/docs/en/build-with-claude/extended-thinking)
- [Anthropic:
  Effort](https://platform.claude.com/docs/en/build-with-claude/effort)
- [Anthropic: Prefix checks on thinking
  blocks](https://platform.claude.com/docs/en/build-with-claude/preserved-thinking/prefix-checks)
- [Anthropic: Migrating to API version
  2026-10-21](https://platform.claude.com/docs/en/api/migration-2026-10-21)
- [Anthropic: Mid-conversation system
  messages](https://platform.claude.com/docs/en/build-with-claude/mid-conversation-system-messages)
- [Anthropic: Message
  threads](https://platform.claude.com/docs/en/build-with-claude/message-threads)
- [Anthropic: Prompt
  caching](https://platform.claude.com/docs/en/build-with-claude/prompt-caching)
- [OpenAI: Create a model
  response](https://developers.openai.com/api/reference/resources/responses/methods/create)
- [OpenAI: Response
  object](https://developers.openai.com/api/docs/api-reference/responses/object)
- [OpenAI: Responses streaming
  events](https://developers.openai.com/api/reference/resources/responses/streaming-events)
- [OpenAI: Reasoning
  models](https://developers.openai.com/api/docs/guides/reasoning)
- [OpenAI: Conversation
  state](https://developers.openai.com/api/docs/guides/conversation-state)
- [OpenAI: Prompt
  caching](https://developers.openai.com/api/docs/guides/prompt-caching)
- [WHATWG: Server-sent
  events](https://html.spec.whatwg.org/multipage/server-sent-events.html)
- [libcurl:
  CURLOPT_WRITEFUNCTION](https://curl.se/libcurl/c/CURLOPT_WRITEFUNCTION.html)
- [libcurl:
  curl_easy_pause](https://curl.se/libcurl/c/curl_easy_pause.html)
- [LiteLLM: v1/messages → /responses Parameter
  Mapping](https://docs.litellm.ai/docs/anthropic_unified/messages_to_responses_mapping)
- [NeMo Gym:
  anthropic_converter](https://docs.nvidia.com/nemo/gym/v0.6.0/nemo-gym/nemo_gym/anthropic_converter.md)

Source code checked at fixed commits:

- [CLIProxyAPI: tool name
  table](https://github.com/router-for-me/CLIProxyAPI/blob/47f18e4d82bd72f7d2b5ecf5ede93e4837a4625e/internal/translator/claude/openai/responses/claude_openai-responses_tool_names.go)
- [CLIProxyAPI: Responses → Claude
  request](https://github.com/router-for-me/CLIProxyAPI/blob/47f18e4d82bd72f7d2b5ecf5ede93e4837a4625e/internal/translator/claude/openai/responses/claude_openai-responses_request.go)
- [CLIProxyAPI: tool output
  pairing](https://github.com/router-for-me/CLIProxyAPI/blob/47f18e4d82bd72f7d2b5ecf5ede93e4837a4625e/internal/translator/common/responses.go)
- [CLIProxyAPI: Responses → Claude
  streaming](https://github.com/router-for-me/CLIProxyAPI/blob/47f18e4d82bd72f7d2b5ecf5ede93e4837a4625e/internal/translator/codex/claude/codex_claude_response.go)
- [Bifrost:
  responses.go](https://github.com/maximhq/bifrost/blob/bc7126590d1ddc6d9367b3c77c7b9b55436767de/core/providers/anthropic/responses.go)
- [Bifrost:
  anthropic.go](https://github.com/maximhq/bifrost/blob/bc7126590d1ddc6d9367b3c77c7b9b55436767de/core/providers/anthropic/anthropic.go)
- [Bifrost:
  streamdeltausage.go](https://github.com/maximhq/bifrost/blob/bc7126590d1ddc6d9367b3c77c7b9b55436767de/core/providers/anthropic/streamdeltausage.go)
- [LiteLLM: Responses streaming
  adapter](https://github.com/BerriAI/litellm/blob/f9db8ce20ae9b8997cb276b2bacd90992f940d0c/litellm/llms/anthropic/messages/responses_adapters/streaming_iterator.py)
