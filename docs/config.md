# Configuration reference

For initial setup, start with [connect a model](models.md). For changes without hand-editing JSON, use [Configurer](configure-by-asking.md). This page covers file locations, precedence and fields.

Desktop/runtime hosts can override the HTTP listening port for one process with
`NUBOLS_HTTP_PORT` (an integer from 1 to 65535). It takes precedence over the
saved `port` setting when running `nubols --serve` and does not modify that setting.

## Runtime paths

Nubols keeps configuration, sessions, local runtime state, capability files,
and recorded workspace changes beneath one `.nubols/` directory. Standalone
launches preserve the existing defaults: the workspace is the launch directory
and the persistent directory is `~/.nubols`.

Launchers and workspace workers can select both boundaries explicitly:

```bash
nubols --serve \
  --workspace /home/nubols/workspace \
  --nubols-dir /home/nubols/.nubols
```

Equivalent environment variables are `NUBOLS_WORKSPACE_ROOT` and `NUBOLS_DIR`.
Command-line values take precedence. Relative paths are resolved against the
launch directory before Nubols switches to the configured workspace.

These options are organization-neutral. Local use needs no Nubols account,
but HTTP clients, including desktop hosts, still authenticate with the runtime
bearer token. Cloud organization identity remains outside the binary.

Runtime and installation settings live in `config.json` files placed inside
`.nubols/` directories: provider credentials and endpoints, server, paths,
hooks/MCP and command rules. Model, reasoning effort, security mode, thinking
and generation settings belong to an [agent profile](agents.md); the ones every
chat inherits come from the Default agent, `.nubols/agents/default.md`
(see [Default agent](agents.md#default-agent)).

## Where to put config.json

The agent merges config files from multiple locations, with closer files winning:

```
~/.nubols/config.json          ← global (your default for every project)
/your/project/.nubols/config.json   ← project-level override
/your/project/subdir/.nubols/config.json  ← subdirectory override
```

The agent walks from your current working directory up to your home directory,
loading every `.nubols/config.json` it finds. Scalar values (strings, numbers,
booleans) from inner directories override the outer ones. Arrays (like
`safe_commands`) are concatenated.

You only need to specify the fields you want to override — everything else falls
through to the outer config.

---

## Fields

### Connection

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `provider` | string | `""` | Provider identity and authentication profile. Wire format is resolved separately from the model route. |
| `protocol` | string | inferred | Optional wire override: `responses`, `chat_completions`, or `messages` (also accepted as `openai_responses`, `openai_chat_completions`, `anthropic_messages`) have runtime adapters today; `converse`, `invoke`, `interactions`, and `generate_content` are recognized but fail at request time until adapters ship. |
| `url` | string | `"http://localhost:8000/agent"` | Full provider endpoint URL. |
| `api_key` | string | `""` | API key sent as `Authorization: Bearer <key>`. Can be a literal value or a `"$ENV_VAR"` reference (e.g. `"$OPENAI_API_KEY"`). |
| `opencode_go_api_key` | string | `""` | OpenCode Go key. `NUBOLS_OPENCODE_GO_API_KEY` takes precedence; `api_key` remains the fallback. |
| `providers.<id>.api_key` | string | `""` | Provider-scoped personal key for custom provider packs. Environment references such as `"$MY_KEY"` are supported. |

### Model, generation and security (on the agent)

`model`, `reasoning_effort`, `security_mode`, `thinking`, `temperature` and
`max_tokens` are [agent fields](agents.md#frontmatter-fields). Set the defaults
on the Default agent (`.nubols/agents/default.md`, or `/models`, `/effort` and
`/config`). `NUBOLS_MODEL` still overrides the Default model for one process.

`config.json` no longer reads these keys. Older homes that still have them (or
a `.nubols/default-agent.md`) start normally; Nubols prints a warning at
startup and `nubols doctor` lists each ignored key. Move the values to
`agents/default.md` and delete them from `config.json`.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `top_p` | number | `0.95` | Nucleus sampling threshold. Most models work fine with the default. |

### Context window

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `context_limit` | integer | provider-reported window, then the models.dev catalog, otherwise `300000` | Total context window override. Generation space and a safety margin are reserved before sending input. See [context windows](models.md#context-windows-and-prices). |
| `model_registry_fetch` | boolean | `true` | Refresh the models.dev context-window catalog in the background at most daily, on model requests (TUI and `--serve` only). `NUBOLS_MODELS_FETCH=0` also disables it. |
| `auto_summarize` | boolean | `true` | Compact before each request at the threshold described below. Original transcripts remain intact. |
| `model_context_limits` | object | `{}` | Per-model context windows that override provider-reported and catalog windows, e.g. `{ "local-model": 32768 }`. |

Unknown model windows use a 300,000-token fallback and auto-compact at 250,000 tokens, capped by the available input budget. Explicit context overrides keep the normal 80% input-budget compaction trigger.

### Server

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `port` | integer | `7777` | Port the HTTP API listens on. |
| `http_bind` | string | `"127.0.0.1"` | Interface/address for the API and webhook server. Set explicitly for external access. Environment: `NUBOLS_HTTP_BIND`. |
| `http_token` | string | generated | Bearer token required by every non-health endpoint. Supports `$ENV_VAR`; `NUBOLS_HTTP_TOKEN` takes priority. When absent, an owner-only token is created at `~/.nubols/http-token`. |
| `http_allowed_origins` | array of strings | `[]` | Exact browser origins allowed by CORS. Wildcards are rejected. Environment: comma-separated `NUBOLS_HTTP_ALLOWED_ORIGINS`. |

`hide_thinking` defaults to `true`: the model's thinking is not shown, and
Nubols does not ask OpenAI models for thinking summaries. OpenAI holds a reply
back until its summary is written, so asking for one makes the text arrive late
and all at once. Turn **Hide thinking** off in `/config` or in the app's
Settings > Sessions, or run `/config hide-thinking off`, to always ask for
summaries and show thinking. The model thinks the same either way; reasoning
effort sets how much.

Thinking output is streamed to the active client for progress display, but is not
stored in chat files and is never included in later provider requests.

### Tool permissions

These are arrays of shell glob patterns. The agent checks every `bash` command
against them before running.

Leading/trailing whitespace is ignored. A safe pattern never makes a compound
command, pipeline, redirection, or command substitution automatically safe;
those still require approval. Unsafe patterns are checked first and cannot be
overridden by interactive approval or an agent-level `bash: allow`.
Explicit safe patterns may approve commands that are conservatively classified
as unsafe by Nubols' built-in defaults; explicit `unsafe_commands` still win.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `safe_commands` | array of strings | `[]` | Commands that run without asking. Example: `["git *", "ls *"]`. |
| `unsafe_commands` | array of strings | `[]` | Commands that are always blocked, even if the user tries to approve them. Example: `["rm -rf *"]`. |

---

## Provider quick-start

### What "provider" means

Provider identity, authentication, model routing, and wire protocol are separate:

- **`"openai"` / `"nvidia"`** — legacy identities default to OpenAI streaming chat completions
  format (`POST /v1/chat/completions`). This works with OpenAI itself, any
  OpenAI-compatible endpoint (Groq, Together, Fireworks, NVIDIA NIM, Ollama,
  LM Studio, vLLM, etc.).
- **`"openai-chatgpt"`** (legacy alias `"codex"`) — ChatGPT plan sign-in over
  OpenAI Responses, with ChatGPT account headers. The Responses converter itself is shared with API-key providers.
- **`"opencode-go"`** — a built-in provider pack whose models route individually
  to Responses, Chat Completions, or Anthropic Messages endpoints.
- **empty / anything else** — sends requests to a simple internal SSE format
  understood by `tests/fixtures/provider_server.py` (the offline mock, useful for development).

Explicit `protocol` is useful for custom endpoints. Prefer the built-in model
catalog when available: it prevents a model from being sent to the wrong format.

---

## Examples

### OpenCode Go

The OpenCode Go `/v1/models` endpoint is public, so Nubols discovers its current
model list even before a generation key is configured. Generation activates
once the key is available:

```bash
export NUBOLS_OPENCODE_GO_API_KEY=your-opencode-go-key
```

Or reference it from personal config:

```json
{
  "provider": "opencode-go",
  "opencode_go_api_key": "$NUBOLS_OPENCODE_GO_API_KEY"
}
```

On the Default agent (`~/.nubols/agents/default.md`):

```markdown
---
model: opencode-go/gpt-5.6-luna
---
```

Nubols strips the `opencode-go/` catalog prefix before sending the model ID.
OpenCode's model response currently identifies models but does not include the
wire endpoint. Nubols therefore applies OpenCode Go's documented endpoint
families: `gpt-*` uses Responses, `minimax-*` and `qwen*` use Messages, and the
remaining models use Chat Completions. This keeps the list dynamic while
avoiding one hardcoded entry per model.

---

### OpenAI (GPT-4o)

```json
{
  "provider": "openai",
  "url":      "https://api.openai.com/v1/chat/completions",
  "api_key":  "$OPENAI_API_KEY"
}
```

On the Default agent (`~/.nubols/agents/default.md`):

```markdown
---
model: gpt-4o
thinking: false
---
```

Set the key in your shell:
```bash
export OPENAI_API_KEY=sk-...
```

---

### Anthropic Messages API

Use `provider: "anthropic"` with `protocol: "anthropic_messages"` for the
native API at `https://api.anthropic.com/v1/messages`. Set a full Claude model
ID and supply a Claude Console API key via `api_key`, for example
`"$ANTHROPIC_API_KEY"`. See the [direct Anthropic setup](models.md#direct-anthropic-messages-api).

### Anthropic via OpenAI-compatible proxy

Anthropic's native API uses a different format, but services like
[openrouter.ai](https://openrouter.ai) expose Claude models through an
OpenAI-compatible endpoint:

```json
{
  "provider": "openai",
  "url":      "https://openrouter.ai/api/v1/chat/completions",
  "api_key":  "$OPENROUTER_API_KEY"
}
```

On the Default agent (`~/.nubols/agents/default.md`):

```markdown
---
model: anthropic/claude-sonnet-4-5
thinking: false
---
```

---

### NVIDIA NIM (Qwen3, DeepSeek, Llama)

NVIDIA's API gateway hosts many open-weight models. Thinking-capable models like
DeepSeek R1 and Qwen3 support the `thinking` / `reasoning_effort` fields.

```json
{
  "provider":        "nvidia",
  "url":             "https://integrate.api.nvidia.com/v1/chat/completions",
  "api_key":         "$NVIDIA_API_KEY"
}
```

On the Default agent (`~/.nubols/agents/default.md`):

```markdown
---
model: qwen/qwen3-coder-480b-a35b-instruct
thinking: false
reasoning_effort: high
---
```

To enable the thinking step:
```json
{
  "provider":        "nvidia",
  "url":             "https://integrate.api.nvidia.com/v1/chat/completions",
  "api_key":         "$NVIDIA_API_KEY"
}
```

On the Default agent (`~/.nubols/agents/default.md`):

```markdown
---
model: deepseek-ai/deepseek-r1
thinking: true
reasoning_effort: high
---
```

---

### Groq (fast Llama / Mixtral inference)

```json
{
  "provider": "openai",
  "url":      "https://api.groq.com/openai/v1/chat/completions",
  "api_key":  "$GROQ_API_KEY"
}
```

On the Default agent (`~/.nubols/agents/default.md`):

```markdown
---
model: llama-3.3-70b-versatile
thinking: false
---
```

---

### Ollama (local models, no key needed)

Ollama runs on your machine and exposes an OpenAI-compatible endpoint on port 11434.

```json
{
  "provider":    "openai",
  "url":         "http://localhost:11434/v1/chat/completions",
  "api_key":     ""
}
```

On the Default agent (`~/.nubols/agents/default.md`):

```markdown
---
model: llama3.2
thinking: false
max_tokens: 4096
---
```

---

### LM Studio (local models, no key needed)

LM Studio's local server uses the same format as Ollama.

```json
{
  "provider":    "openai",
  "url":         "http://localhost:1234/v1/chat/completions",
  "api_key":     ""
}
```

On the Default agent (`~/.nubols/agents/default.md`):

```markdown
---
model: lmstudio-community/Meta-Llama-3.1-8B-Instruct-GGUF
thinking: false
---
```

---

### Mock server (offline development)

Leave `provider` unset (or set to `"mock"`) and point `url` at the local
`tests/fixtures/provider_server.py`. No API key needed.

```json
{
  "url": "http://localhost:8000/agent"
}
```

Run the mock server:
```bash
python3 tests/fixtures/provider_server.py
```

---

## Layered override example

Global default in `~/.nubols/config.json` — the endpoint and command rules:

```json
{
  "provider":    "openai",
  "url":         "https://api.openai.com/v1/chat/completions",
  "api_key":     "$OPENAI_API_KEY",
  "safe_commands": ["git *", "ls *", "cat *", "echo *"]
}
```

with a cheap model on the global Default agent, `~/.nubols/agents/default.md`:

```markdown
---
model: gpt-4o-mini
max_tokens: 8192
---
```

A project switches to a more capable model with its own
`/your/project/.nubols/agents/default.md`. Like any same-name agent, it replaces
the global Default as a whole, so repeat every field it needs:

```markdown
---
model: gpt-4o
max_tokens: 16384
---
```

## Run budgets

Runs pause with a recoverable failure when a budget is reached. Send a message
in the same session to continue. These bounds include provider retries; zero disables request, elapsed-time and
repetition bounds. The token bound is disabled unless `run_token_budget_enabled`
is true (`/config` sets it for every chat). Tokens use provider usage when available, otherwise an estimate.

| Field | Default | Meaning |
|---|---|---|
| `NUBOLS_RUN_MAX_REQUESTS` (environment) | none | Model requests per turn; unset or 0 means no cap. Batch jobs use `--max-requests`. |
| `run_max_seconds` | none | Elapsed seconds per turn; unset or 0 means no limit. `NUBOLS_RUN_MAX_SECONDS` overrides it. At the limit the turn (or subagent) pauses with its work saved. Batch jobs use `--timeout`. |
| `run_token_budget_enabled` | false | Enable the cumulative token limit |
| `run_max_total_tokens` | 1000000 | Enabled token budget size (50k–5M) |
| `run_max_repeated_results` | 3 | Identical results for the same tool and arguments |
| `run_max_cost_usd` | none | Estimated API dollars per turn; the run pauses with `cost_budget` |
| `daily_max_cost_usd` | none | Estimated API dollars per local calendar day across every chat; runs stop with `daily_cost_budget` |

Dollar limits use the same estimates as `/usage`: the cost a provider reports,
else the models.dev catalog or `model_prices`. Subscription plans (ChatGPT,
Claude Code with a claude.ai sign-in, OpenCode Go) and local models cost
nothing here and never trigger them. A limit is checked before each model
request, so the request that crosses it completes. The daily total is read when
a run starts; spend in other chats running at the same moment counts from
their next run. For batch jobs, `--max-cost` caps the whole job.

The elapsed budget signals the same cancellation flag used by tools and provider
streams. User input and completed tool results are
checkpointed so an interrupted run can be resumed without replaying known effects.

Before summarizing anything, once a context passes 60% of the compaction
threshold, old command outputs are cleared in one batch: each `bash` result
older than the recent tail is replaced by its exit code, line count and log
path, while every message stays. A batch only happens when it saves at least a
tenth of the threshold, and where it ends is saved, so requests after it repeat
the same prefix and keep the provider's prompt cache. The original transcript
is never changed.

Compaction keeps a recent tail of about 15,000 tokens (an eighth of the input
budget for small windows), which can end inside the current turn, and the
user's latest request word for word. It chooses prefix boundaries without
separating tool calls from results. It summarizes the complete selected text in bounded
fragments, carries forward previous memory, and never executes tools. Failure
keeps the prior summary. If active input still cannot fit, the run fails with
`context_budget` instead of sending an oversized request. Token estimates include
system instructions, tool schemas, and message framing; they remain estimates.

### Usage pricing snapshots

`model_prices` optionally supplies USD API rates **per million tokens**, keyed
by `provider/model` (the provider prefix is included exactly once):

```json
{
  "model_prices": {
    "local/my-model": {
      "currency": "USD",
      "input_per_million": 1.0,
      "output_per_million": 3.0,
      "cached_input_per_million": 0.25,
      "source": "my API contract"
    }
  }
}
```

Nubols captures the provider, model, and rates at the start of each request.
The usage log stores provider-reported token counts and the resulting API cost
estimate. Changing configuration only affects future requests.

Use `cache_write_input_per_million` for a single cache-write rate. If the API
reports writes by lifetime, set `cache_write_5m_per_million` and
`cache_write_1h_per_million`. To set higher-context rates, add a
`context_tiers` array to the model entry. Each tier has an
`above_input_tokens` threshold and a complete set of applicable rates.
Nubols picks the highest threshold strictly below the total prompt size.
Prompt size includes uncached input, cache reads, and cache writes.

When a provider reports what a request cost, Nubols records that amount
instead of an estimate: Claude Code signed in with an API key reports
`total_cost_usd`, and OpenRouter endpoints are asked for `usage.cost`. On a
Claude subscription the reported figure is notional and is not counted.

A custom provider at a loopback address (`localhost`, `127.0.0.1`, `[::1]` or a
`*.localhost` name), such as Ollama or LM Studio, is recorded as local and free.
Built-in providers such as `openai` are never assumed free, since a local proxy
may front a paid API; give a local proxy a `model_prices` entry if it charges.

`/usage` and the Desktop dashboard show where each priced amount came from:
reported by the provider, a models.dev list price, your `model_prices` rates,
or a local model.

Without a `model_prices` entry, Nubols uses list prices from the
[models.dev catalog](models.md#context-windows-and-prices) for the Anthropic
and OpenAI APIs (only at `api.anthropic.com` and `api.openai.com`; a gateway in
front of them may charge differently), Claude Code with an API key, Azure
OpenAI, Vertex AI and Amazon Bedrock. Catalog prices include cache reads, cache
writes and context tiers. For Anthropic models, one-hour cache writes are
priced at twice the input rate, as Anthropic charges. The usage log records
which catalog copy priced each request. A configured `model_prices` entry
takes precedence. Estimates remain unknown when a required token count or rate
is missing, such as a cache-write count without its five-minute/one-hour
split. Subscription requests are tracked separately from API dollar totals.
Service tiers (priority, flex, batch) and regional surcharges are not modelled.

`scroll_chat_on_turn_end` defaults to `false`. In the TUI, finishing a turn
preserves a scrolled-back review viewport until you submit another prompt or
return to the bottom. Enable **Scroll chat on turn end** in `/config` to restore
automatic scrolling on completion; the setting is saved with the session.

`conversation_screen` defaults to `false`. The **Full conversation screen** checkbox
in `/config` enables the alternate-screen renderer between turns as well as during
runs. The mouse wheel and Page Up/Down scroll the conversation while idle.
The input prompt scrolls with the conversation; editing the draft returns to the
bottom. This also applies during turns with the option disabled. Native
terminal scrollback returns when the option is disabled or Nubols exits. The
choice is saved per session and as the default for new sessions.
`/config conversation-screen on|off` also sets it.
Interactive `!` commands and external draft editors temporarily receive the
normal terminal; the conversation screen resumes when they finish.

### Configuration agent

`/agent configurer` provides inspection and validated changes through opt-in
configuration tools. See [Configurer](agents.md#configurer--inspect-change-verify).
Ordinary agents do not carry these tool schemas. Full security mode preserves
agent tool selection; it bypasses prompts only for available tools.

See [environment variables](environment.md) for the complete runtime variable
reference and the provider-variable prefix change.

### Changes from another process

Session settings refresh when their settings file changes. Model, effort,
capability selections, agent, security, numeric options and cwd changes take
effect without restarting. Unchanged settings checks do not parse usage ledgers;
usage-only updates preserve intentional in-memory overrides. Clearing a saved
setting restores inheritance. Active turns keep their request snapshot; the next
request resolves the refreshed settings. Skill and MCP selectors patch separate
fields, and loading an MCP merges its name into the fresh persisted list.

### New-chat initialization

TUI and hook promotion, manual transient renaming, and subagent creation reserve
both history and initial settings under the same pair of storage locks. Existing
history, settings, or recovery backups occupy the name; initialization cannot
replace them. Transient options, compact state and usage are copied before the
chat is published, so later peer edits are not followed by a cached settings
flush. Title discovery skips the entire occupied namespace.

The two files are individually atomic, not a single filesystem transaction. A
process killed between their writes can leave a settings-only reservation; that
name remains occupied to protect the saved state rather than silently reusing it.

Metadata changes (titles, subagent progress/completion and reports) mutate freshly
read metadata under the same history/settings locks. Updating one field preserves
peer fields; a terminal transition is claimed once before its notification is
emitted. Missing or renamed chats are not recreated by stale metadata writers.

### Concurrent writers and editors

All runtime adapters use shared configuration services. Writes hold a stable
sidecar lock across the fresh read, validation, mutation and atomic replacement.
Independent Nubols processes therefore preserve unrelated settings updates.
Agent, skill, rule and command documents use content revisions; hook and MCP
entries also protect shared fields and retain omitted credentials. HTTP saves
require the revision captured when opening the editor: a stale save or delete
returns `409 Conflict`, and a missing precondition returns `428`. The frontend
keeps the draft on conflict so it can be reconciled with the latest source.
File-tool configuration edits use the same validation and conflict checks.

Persistent turns additionally hold a per-chat process and filesystem lease.
Different chats can run concurrently; two processes using the same chat queue
and load its latest history after admission. HTTP/batch cancellation and TUI
Ctrl+C cancel queued admission before provider work. OS closure releases the
lease after a process exits or is killed. Sidecar files are deliberately retained:
unlinking them would allow competing lock inodes. History checkpoints require
the captured revision, rejecting stale drafts rather than overwriting peer data.
