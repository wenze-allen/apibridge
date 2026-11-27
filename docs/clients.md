# Using the bridge with clients

Start the bridge with a configuration whose routes cover the model
names the client uses; see [configuration.md](configuration.md).

    build/cc/apibridge -c examples/deepseek.json

## Claude Code (direction 1)

Claude Code speaks the Anthropic Messages API. Point it at the bridge;
the routes decide which backend model serves each `claude-*` name.

    ANTHROPIC_BASE_URL=http://127.0.0.1:8787 \
    ANTHROPIC_API_KEY=any-local-value \
        claude --model claude-sonnet-5-5

When the backend has a key in the configuration, the client's key is
not forwarded, so any value works. Claude Code also makes small
requests with a Haiku model; `examples/deepseek.json` routes
`claude-*haiku*` to a faster model.

## Codex CLI (direction 2)

Codex speaks the OpenAI Responses API. Define a model provider for the
bridge, either in `~/.codex/config.toml`:

    model = "gpt-5.6"
    model_provider = "apibridge"

    [model_providers.apibridge]
    name = "apibridge"
    base_url = "http://127.0.0.1:8787/v1"
    env_key = "APIBRIDGE_KEY"
    wire_api = "responses"

or on the command line:

    APIBRIDGE_KEY=any-local-value codex exec \
        -c model_provider=apibridge \
        -c 'model_providers.apibridge={name="apibridge",base_url="http://127.0.0.1:8787/v1",env_key="APIBRIDGE_KEY",wire_api="responses"}' \
        -m gpt-5.6 "your task"

Codex warns that it has no metadata for the model name; that is
expected for a name it does not know.

## Other clients

Any client of either API works the same way: set its base URL to
`http://127.0.0.1:8787` (Anthropic SDKs) or `http://127.0.0.1:8787/v1`
(OpenAI SDKs). Responses created with `store` true can be read back
with `GET /v1/responses/{id}` and removed with
`DELETE /v1/responses/{id}`. `GET /health` reports that the bridge is
up.
