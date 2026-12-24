# Environment variables

Nubols-owned runtime settings use the `NUBOLS_` prefix. Provider-specific
settings no longer read their former unprefixed names: values configured for
another program must not silently change Nubols. Update shell exports, service
configuration, and launcher settings to the names below.

## Precedence

The most specific, most deliberate source wins, the same way for every setting:

1. A command-line flag, such as `--workspace` or `--nubols-dir`.
2. An explicit in-app sign-in: `/auth opencode`, `/auth openrouter`, `/auth firecrawl`, or the
   matching Desktop/Web settings form. Stored sign-ins live beneath
   `<nubols-dir>/oauth` with owner-only permissions.
3. The provider's environment variable, such as `NUBOLS_OPENCODE_GO_API_KEY`.
4. A mounted key file, such as `NUBOLS_OPENCODE_GO_KEY_FILE`.
5. Project configuration, then user configuration (`config.json`).

Provider-specific sources are checked before the generic `NUBOLS_API_KEY` and
`api_key` fallbacks. A sign-in ranks above the environment because launchers and
organization workspaces set environment variables as shared defaults, while a
sign-in is a person's own choice. Settings without a sign-in, such as
`NUBOLS_MODEL`, follow the same order without step 2, so they override the
default saved from `/models`; the picker says so when that happens. ChatGPT
uses only its stored browser sign-in, and Claude Code owns its own login.

## Runtime settings

| Variable | Purpose |
| --- | --- |
| `NUBOLS_WORKSPACE_ROOT` | Initial workspace directory; `--workspace` takes priority. |
| `NUBOLS_DIR` | Persistent configuration/session directory; `--nubols-dir` takes priority. |
| `NUBOLS_MODEL` | Override the global model default. |
| `NUBOLS_URL` | Override the configured provider URL default. |
| `NUBOLS_RUN_MAX_REQUESTS` | Cap model requests per turn (default: no cap). |
| `NUBOLS_RUN_MAX_SECONDS` | Cap a turn's elapsed seconds (default: no limit; overrides `run_max_seconds`). |
| `NUBOLS_API_KEY` | API key fallback when a provider-specific key is unavailable. |
| `NUBOLS_OPENCODE_GO_API_KEY` | OpenCode Go key; a stored member key takes priority. |
| `NUBOLS_OPENCODE_GO_KEY_FILE` | Organization key file, after stored member key and provider env override. |
| `NUBOLS_OPENCODE_GO_BASE_URL` | OpenCode Go gateway override; defaults to the public gateway. |
| `NUBOLS_OPENROUTER_API_KEY` | OpenRouter key; a key saved with `/auth openrouter` takes priority. |
| `NUBOLS_OPENROUTER_BASE_URL` | OpenRouter API override; defaults to `https://openrouter.ai/api/v1`. |
| `NUBOLS_OLLAMA_BASE_URL` | Ollama's OpenAI-compatible API; defaults to `http://localhost:11434/v1`. |
| `NUBOLS_FIRECRAWL_API_KEY` | Optional Firecrawl key for web tools; a key stored with `/auth firecrawl` takes priority. |
| `NUBOLS_FIRECRAWL_API_URL` | Firecrawl endpoint override; defaults to the public API. |
| `NUBOLS_CREDENTIAL_HELPER` | Absolute path of a program that stores keys saved with `/auth` or the settings UI in an OS keychain instead of `<nubols-dir>/oauth`; see [keychain storage](#keychain-storage). |
| `NUBOLS_MODELS_PREFETCH` | Set to `0` to stop the TUI loading the `/models` list in the background at launch and after messages, which makes the picker open instantly. |
| `NUBOLS_MODELS_FETCH` | Set to `0` to stop the daily background refresh of the models.dev context-window catalog. |
| `NUBOLS_MODELS_URL` | Catalog URL for that refresh, such as an internal mirror; defaults to `https://models.dev/api.json`. |
| `NUBOLS_COMMAND_LOGS` | Set to `0` to stop keeping the full output of long agent shell commands. By default, output beyond the 16 KiB preview is kept in `<nubols-dir>/logs/commands/` (owner-only), deleted with the chat that refers to it, and swept after 30 days. |
| `NUBOLS_PRIVATE_RUNTIME` | Set to `1` to give a terminal a runtime of its own instead of [sharing the local runtime](connections.md#the-shared-local-runtime). |
| `NUBOLS_SHARED_RUNTIME_IDLE_SECONDS` | How long the shared local runtime stays after its last frontend closes and its last turn ends; default 30. |
| `NUBOLS_HTTP_PORT` | Process-only HTTP port override, 1–65535; does not modify saved configuration. |
| `NUBOLS_HTTP_BIND` | HTTP bind address; default is loopback. |
| `NUBOLS_HTTP_TOKEN` | HTTP bearer token override; otherwise use the protected token file. |
| `NUBOLS_HTTP_ALLOWED_ORIGINS` | Comma-separated explicit CORS origins. |
| `NUBOLS_RUNTIME_METADATA` | JSON installation metadata supplied by a trusted runtime launcher. |
| `NUBOLS_SYSTEM_CONTEXT` | JSON deployment context supplied by a trusted runtime launcher. |

## Keychain storage

By default, API keys saved with `/auth` or the Desktop and Web settings forms
(OpenCode Go, OpenRouter, Firecrawl and the providers you add) are owner-only (0600) files in
`<nubols-dir>/oauth`. To keep them in an OS keychain, point
`NUBOLS_CREDENTIAL_HELPER` at a helper program, much like Git credential
helpers. On Linux with GNOME Keyring or KWallet, use the included libsecret
helper (it needs `secret-tool`, from the `libsecret-tools` package):

```sh
export NUBOLS_CREDENTIAL_HELPER="$PWD/scripts/nubols-credential-libsecret"
```

A helper is run as `helper get NAME`, `helper store NAME` or `helper erase NAME`,
where `NAME` is `nubols/<provider>`. `get` prints the key; `store` reads it from
standard input; each exits 0 on success. Keys never appear in arguments or the
environment. A saved key moves to the keychain the next time you save it, and a
file saved earlier keeps working until then. ChatGPT and Claude Code sign-ins
are unchanged: ChatGPT tokens stay in `<nubols-dir>/oauth`, and Claude Code
manages its own. `nubols doctor` shows which storage is active.

## Standard variables and explicit references

Standard process/terminal variables retain their standard names: `HOME`, `PATH`,
`TERM`, `EDITOR`, `VISUAL`, and `NO_COLOR`. The allocator honors the existing
system variables `MALLOC_ARENA_MAX` and `GLIBC_TUNABLES`. Those are platform
conventions, not Nubols-owned settings.

User-authored MCP environments and explicit `$VARIABLE` references in config
remain user-controlled and can refer to any environment variable. Never put
real keys or tokens in tracked examples, logs, or release packages.

## Build metadata

`NUBOLS_BUILD_VERSION`, `NUBOLS_BUILD_REVISION` and `NUBOLS_BUILD_DIRTY` are compiled metadata macros, not supported runtime environment overrides. Use `nubols --version` to inspect the running build.

Source-export builds may supply `NUBOLS_SOURCE_REVISION` (40 lowercase hexadecimal characters) and `NUBOLS_SOURCE_DIRTY` (`true` or `false`) while generating the version header. A real Git checkout remains authoritative. These are build-time provenance inputs, not runtime version overrides.
