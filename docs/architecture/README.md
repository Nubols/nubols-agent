# Architecture

Nubols is one C++17 binary, `nubols`, with three front ends over the same
runtime: the terminal UI, batch mode (`--batch`) and the HTTP API (`--serve`).
`nubolsd` is a small companion for scheduled and file-watch hooks.

## Source map

| Directory | Owns |
| --- | --- |
| `src/cli` | Command-line options, batch output, `doctor` |
| `src/tui` | Terminal rendering, input, pickers and slash commands |
| `src/http` | HTTP routes, authentication, CORS and SSE encoding |
| `src/agent` | The turn loop (`runner.cc`), context limits and compaction, prompts, provider selection |
| `src/remote` | Provider adapters: Anthropic Messages, OpenAI Responses and Chat Completions, ChatGPT, Claude Code CLI; the model catalog and models.dev registry |
| `src/tools` | Built-in tools (files, Bash, web, subagents, configuration) and the tool registry |
| `src/session` | Saved chats, revisions, search and titles |
| `src/runtime` | Run registry, checkpoints, usage ledger and pricing, configuration documents, paths |
| `src/config` | Layered `config.json`, agent profiles, skills, MCP, hooks |
| `src/auth` | ChatGPT OAuth, saved API keys and the keychain helper |
| `src/security` | Security modes and the Landlock sandbox |
| `src/hooks`, `src/nebulad` | Hook routing, cron, inotify and Telegram sources |

Headers mirror this layout under `include/`. `include/yyjson.h` and
`include/httplib.h` are vendored third-party libraries.

## One turn

1. A front end appends your message and starts a run through `RunService`, which captures the chat's revision and checkpoints the history.
2. `run_turn` (`src/agent/runner.cc`) builds the request: the system prompt for the session's agent and security mode, the tool schemas, and the messages after compaction.
3. `make_provider_source` picks the adapter for the session's provider and returns an `EventSource`, a stream of text, thinking, tool-call, usage and error events.
4. Text streams to the front end as it arrives and is checkpointed every few seconds. Usage is recorded with its price and source.
5. Tool calls run after the stream ends, each through permission checks and, in sandbox mode, Landlock. Results are appended and the loop sends the next request until the model stops, a budget is reached, or you cancel.

Runtime services never print or encode HTTP; adapters do. See
[runtime adapters](0002-runtime-adapters.md) for the ownership rules and
`make architecture-test` for the checks that enforce them.

## Adding a provider

Most OpenAI-compatible services need no code: set `provider`, `url`, `model`
and `api_key` in `config.json` ([models](../models.md)). A built-in provider
adds an entry to `built_in_providers()` and a route in
`infer_provider_model_route()` (`src/remote/model_catalog.cc`), key lookup in
`resolve_api_key()` (`src/config/config.cc`), a doctor line, a fake-server test
like `tests/catalog_providers_test.py`, and a row in the provider table in
[models](../models.md). Run `make live-smoke` against the real service before
sending the change.
