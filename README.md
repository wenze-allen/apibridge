# apibridge

apibridge is a translating proxy between the OpenAI Responses API and
the Anthropic Messages API, written in C. It works in both directions:

- **Direction 1:** a Messages client, such as Claude Code, in front of
  a Responses backend.
- **Direction 2:** a Responses client, such as Codex CLI, in front of
  a Messages backend.

Both directions handle streaming, tool calls, multi-turn reasoning,
prompt caching, and usage accounting. Each conversion follows the
field mappings and degradation rules in
[docs/design.md](docs/design.md): what cannot be carried exactly is
approximated, dropped, or rejected, and the response headers say
which.

## Building

You need a C17 compiler (GCC or Clang), GNU Make, pkg-config, libcurl,
and a POSIX system (Linux or a BSD).

    make
    make test

The binary is `build/cc/apibridge`.

## Running

    build/cc/apibridge -c config.json

The configuration names the backends, routes client model names to
them, and describes each backend model's capabilities. See
[docs/configuration.md](docs/configuration.md) and the files in
[examples/](examples/). [docs/clients.md](docs/clients.md) shows how
to point Claude Code and Codex CLI at the bridge.

The bridge serves `POST /v1/messages`, `POST /v1/messages/count_tokens`,
`POST /v1/responses`, `GET` and `DELETE /v1/responses/{id}`, and
`GET /health`.

## Dependencies

- **libcurl**: the HTTP and TLS client that calls the backends. It is
  linked from the system through pkg-config, because TLS is
  security-sensitive and should receive the distribution's updates.

Everything else uses only libc and POSIX (sockets and threads).

## Documentation

- [docs/design.md](docs/design.md): the conversion design, field
  mappings, and degradation rules
- [docs/architecture.md](docs/architecture.md): how the code
  implements the design, and where it deviates
- [docs/configuration.md](docs/configuration.md): configuration
  reference
- [docs/clients.md](docs/clients.md): using Claude Code, Codex CLI,
  and other clients
- [docs/testing.md](docs/testing.md): test suites, fixtures, and live
  tests
- [docs/development.md](docs/development.md): the C standard, the
  build, and conventions
