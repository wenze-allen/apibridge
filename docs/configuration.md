# Configuration

apibridge reads one JSON file, given with `-c` (default
`apibridge.json` in the working directory). `apibridge -t -c FILE`
checks a file and exits. Relative paths in the file, such as
`api_key_file`, are relative to the file's directory.

    apibridge [-tv] [-c config] [-l host:port]

`-l` overrides `listen`; `-v` turns on debug logging.

## Example

    {
      "listen": "127.0.0.1:8787",
      "backends": {
        "openai": {
          "protocol": "responses",
          "base_url": "https://api.openai.com/v1",
          "api_key_env": "OPENAI_API_KEY"
        },
        "anthropic": {
          "protocol": "messages",
          "base_url": "https://api.anthropic.com/v1",
          "api_key_env": "ANTHROPIC_API_KEY"
        }
      },
      "routes": [
        { "api": "messages", "model": "claude-*",
          "backend": "openai", "target_model": "gpt-5.6" },
        { "api": "responses", "model": "gpt-*",
          "backend": "anthropic", "target_model": "claude-opus-5-5" }
      ],
      "models": {
        "gpt-5.6": { "supports_reasoning_context": true }
      }
    }

[examples/deepseek.json](../examples/deepseek.json) routes both
directions to DeepSeek, and
[examples/loopback.json](../examples/loopback.json) chains both
directions through the bridge itself.

## Top-level fields

| Field | Default | Meaning |
|---|---|---|
| `listen` | `127.0.0.1:8787` | Address and port; `[::1]:8787` for IPv6, `:8787` for all IPv4 addresses |
| `log_level` | `info` | `error`, `warn`, `info`, or `debug` |
| `strict` | `false` | Turn every request-side APPROX and DROP into a 400 |
| `reject_forced_tool` | `false` | Reject forced tool use on models that do not support it, instead of using `auto` |
| `pause_turn_limit` | `5` | Backend calls added to continue after `pause_turn` |
| `ping_interval_seconds` | `10` | Idle time before a stream gets a keep-alive (`0` disables it); before the backend's first byte this commits the 200, and a later backend error then arrives in the stream |
| `max_body_bytes` | 33554432 | Largest request body accepted |
| `client_api_keys` | none | When set, clients must send one of these keys in `x-api-key` or `Authorization: Bearer` |
| `store` | see below | The direction 2 response store |
| `backends` | none | Named backends, see below |
| `routes` | none | Model routes, in order, see below |
| `models` | none | The capability table, see below |
| `model_defaults` | built in | Overrides for the defaults every `models` entry starts from |

### store

| Field | Default | Meaning |
|---|---|---|
| `ttl_seconds` | 2592000 (30 days) | Age at which an entry expires |
| `max_entries` | 10000 | Entries kept in memory; the oldest go first |
| `dir` | none | Directory where entries are also written as files, so they survive a restart |

## Backends

`backends` maps a name to a backend:

| Field | Meaning |
|---|---|
| `protocol` | `responses` (OpenAI Responses API) or `messages` (Anthropic Messages API) |
| `base_url` | URL up to and including the version, e.g. `https://api.openai.com/v1`; the bridge appends `/responses` or `/messages` |
| `api_key` | The key itself |
| `api_key_env` | An environment variable holding the key |
| `api_key_file` | A file holding the key |
| `anthropic_version` | `anthropic-version` header for Messages backends; default `2026-10-21` |
| `anthropic_beta` | `anthropic-beta` header for Messages backends |
| `headers` | Extra request headers, as an object |
| `timeout_seconds` | Limit for a non-streaming call, and the stall limit for a stream; default 600 |
| `connect_timeout_seconds` | Default 30 |

With no key configured, the bridge forwards the client's own
credential, taken from `x-api-key` or `Authorization: Bearer`. A
converted request never forwards the client's `anthropic-version` or
`anthropic-beta` headers; a passthrough route forwards the client's
`anthropic-beta` when the backend sets none.

## Routes

Each request is routed by the API the client speaks and the model it
names; the first matching route wins.

| Field | Meaning |
|---|---|
| `api` | `messages` for `/v1/messages`, `responses` for `/v1/responses` |
| `model` | `fnmatch(3)` pattern on the client's model name; default `*` |
| `backend` | A backend name |
| `target_model` | The backend model; omitted, the client's name is kept |

A route whose backend speaks the same API as the client is a
passthrough: the request is forwarded with only the model renamed.

## Capability table

`models` maps an `fnmatch(3)` pattern on the backend model name to the
capabilities of that model. The first matching pattern wins; a model
that matches none gets `model_defaults`. Each entry starts from the
defaults and overrides the fields it names.

Fields used when the model is behind a Responses backend (direction
1):

| Field | Default | Meaning |
|---|---|---|
| `supports_sampling` | `false` | Accepts `temperature` and `top_p` (also used in direction 2) |
| `supports_reasoning` | `true` | Accepts the `reasoning` parameter |
| `supports_encrypted_reasoning` | `true` | Returns and accepts `encrypted_content` |
| `supports_cache_breakpoint` | `false` | Accepts `prompt_cache_breakpoint` on content parts |
| `supports_phase` | `true` | Accepts `phase` on replayed assistant messages |
| `supports_reasoning_context` | `false` | Accepts `reasoning.context: all_turns` |
| `commentary_as_thinking` | `false` | Shows `phase: commentary` messages as thinking blocks, for clients that enable thinking |
| `phase_at_start` | `false` | The phase in `output_item.added` is final, so commentary can stream as thinking without holding message text until the item ends |
| `supports_input_tokens` | `false` | Has `/responses/input_tokens`, used by `count_tokens`; otherwise `count_tokens` estimates, calibrated against the counts the backend reports |
| `effort_levels` | all | Accepted levels among `none`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max` |

Fields used when the model is behind a Messages backend (direction 2):

| Field | Default | Meaning |
|---|---|---|
| `thinking_mode` | `adaptive` | `adaptive` (thinking plus effort), `enabled` (budget tokens), or `none` |
| `effort_levels` | all | Accepted effort levels; only `low` and above apply here |
| `thinking_budgets` | 1024 to 65536 | Budget per level when `thinking_mode` is `enabled` |
| `can_disable_thinking` | `true` | Accepts `thinking: {type: disabled}` |
| `supports_thinking_display` | `true` | Accepts `thinking.display` |
| `supports_forced_tool` | `false` | Accepts `tool_choice` `any` or a named tool; otherwise a forced choice becomes `auto` (the newest Claude models reject it) |
| `supports_mid_system` | `false` | Accepts `system`-role messages inside `messages` |
| `supports_auto_cache` | `true` | Accepts the top-level `cache_control` that turns on automatic caching |
| `supports_web_search` | `true` | Offers the Anthropic web search server tool |
| `default_max_tokens` | 32000 | `max_tokens` when the client sends no `max_output_tokens` |
| `auto_compact_threshold` | 0 | When above 0, `truncation: auto` becomes compaction at this many tokens |
| `context_window` | 0 | The model's context window in tokens; without a compaction threshold, `truncation: auto` drops the oldest turns to fit it |
| `prefix_mismatch_drop_block` | `false` | Sends `thinking.block_binding.prefix_mismatch_behavior: drop_block`, so kept thinking that fails the prefix check is dropped instead of a 400; set `anthropic_beta` on the backend if the model needs the beta header |

When a requested effort level is not accepted, the nearest accepted
level is used, the higher one on a tie, and the change is recorded as
APPROX.

## Response headers

Every converted response lists what was approximated or dropped:

    x-translator-dropped: top_k,temperature
    x-translator-approx: stop_sequences,reasoning.effort

The log carries the same records with their reasons.
