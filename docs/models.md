# Connect a model

Nubols runs the conversation and the tools; a model provider supplies the model. You need an account or key with at least one provider. Nubols itself needs no account.

## Choose a connection

| You have | Run in Nubols | Cost |
| --- | --- | --- |
| A ChatGPT plan (Plus, Pro, Team…) | `/auth chatgpt`, then sign in in your browser | Included in your plan |
| Claude Code, signed in | `/auth claude` | Included in your Claude plan, or billed to your API key |
| An OpenCode Go subscription | `/auth opencode`, then paste the key | Included in the subscription |
| An OpenRouter key | `/auth openrouter`, then paste the key | Billed by OpenRouter per request |
| Ollama on this computer | `/auth ollama` checks the server | Free |
| An Anthropic or OpenAI API key | `/auth add` | Billed per request |
| Azure OpenAI, Vertex AI or Bedrock | `/auth add` | Billed by your cloud |
| LM Studio, vLLM, llama.cpp, or Ollama on another computer | `/auth add` | Free on your own hardware |

Not sure? A plan you already pay for (ChatGPT or Claude) costs nothing extra. Ollama runs models on your own machine for free but needs a capable computer.

## Sign in and pick a model

Start `nubols` in a project and sign in, for example:

```text
/auth chatgpt
/models
```

Every `/auth` command first checks for an existing sign-in. If you already have one, it says so and asks whether to sign in again, with **No** as the default; Esc, an empty key or a cancelled browser sign-in keeps the current one. Keys are typed into a masked prompt and saved only on this machine.

In `/models`, type to filter by name or provider (every word must match). **Enter** picks a model for this chat. **Ctrl+D** makes the highlighted model your default for new chats (saved on the Default agent, `~/.nubols/agents/default.md`); the picker stays open. **←/→** changes the highlighted model's reasoning effort; Enter uses it for this chat and Ctrl+D saves it with the default. In `/effort`, **Ctrl+D** likewise makes the highlighted effort the default. Choose the **Default** row to stop overriding it in this chat. The list loads in the background when Nubols starts, so it opens instantly.

Send a short test:

> Reply with one sentence confirming you received this message.

You should see the reply stream in. Run `nubols doctor` if something is wrong; it shows each provider's sign-in and where its key comes from. Sign-ins belong to the machine running Nubols: signing in locally does not sign in a Cloud workspace.

## ChatGPT plan

Run `/auth chatgpt` in the local TUI. Complete registration and consent in
the browser, return to Nubols, then select a model with `/models`. This
connection uses the signed-in account catalog and the public Responses API.
Existing Codex model selections use the ChatGPT plan connection after you sign in.
To stop a sign-in after closing the browser, run `/auth chatgpt cancel`.
The runtime keeps one ChatGPT registration. Use
[ChatGPT usage settings](https://chatgpt.com/settings/usage) to manage the
plan's limits and access.

In Cloud, open **Settings → Providers → Codex → Connect**, then open the
sign-in link. The browser may finish at a localhost connection error because
Nubols is running on the server. Copy that complete callback URL into the
**Callback URL** field and select **Complete sign-in**. The runtime checks the
URL against its pending OAuth state and uses its own PKCE verifier; it never
fetches the pasted address. The attempt expires after five minutes. Treat the
callback URL as sensitive and do not share it in chats or issue reports.
An older workspace must be restarted to adopt a runtime supporting this flow.

ChatGPT requests use a persistent routing affinity shared with child chats and
place reusable instructions in the initial developer input. Nubols preserves
encrypted Responses reasoning for continuation on the same provider and model;
it is not displayed or included in summaries. Cache reuse still depends on the
provider: model switches, changed instructions/tools, compaction and cache expiry
can cause misses. Usage totals include repeated input across requests; they are
not the current context size. No separate cache service is needed.

## Claude Code

Install the official Claude Code CLI and run `claude auth login` or configure
one of Claude Code's other supported authentication methods. In Nubols, use
`/auth claude` or the **Claude Code** provider card in Desktop, then choose
a model from the Claude Code catalog. The TUI and Desktop show resolved model
IDs when Claude Code provides them. Older CLIs can fall back to model aliases.
Access depends on your Claude configuration. Set `NUBOLS_CLAUDE_CODE`
to an executable path if Nubols cannot find the binary. On Windows, sessions in
WSL can use the same installation; see [Windows and WSL](windows.md).

In Cloud, the same provider card offers **Install Claude Code** and **Sign in**.
Setup runs the official CLI in your workspace's authenticated Console. Open the
URL it prints in your browser and paste the login code into that terminal if
prompted. Select **Done** when setup finishes. Closing the panel closes its
Console process; abandoned setup is limited to five minutes. The CLI and its
credentials live in your persistent home and survive workspace replacement.
Local and Cloud sign-ins are separate; Cloud does not upload Desktop credentials.

Each chat runs one Claude Code process, with Nubols' system prompt in place
of Claude Code's. Claude Code's own tools, settings files, CLAUDE.md, hooks,
memory and compaction are off; Nubols provides those. Nubols' tools are
offered to Claude as real tools (through a tool server inside Nubols, as
`mcp__nubols__<tool>`), so Claude calls them the way it is trained to. Each call
waits while Nubols runs it through its normal approvals and history, then Claude
continues the same turn. The process stays for the chat's next turn; it is
restarted with the conversation so far when the history changed (an edit,
compaction, another model or new rules), and stopped after 30 minutes unused.
Titles and summaries run as separate one-off requests. Claude Code owns
authentication and credentials. The adapter
reports token usage. Live plan windows appear in `/usage` and Desktop Usage
only when the Claude Code process reports them during a turn. Availability
varies with the CLI version and account. Nubols retains windows for the
current runtime process and drops them at their reset time. For the full plan
view, open `/usage` in Claude Code.

## OpenCode Go

Run `/auth opencode`, or use the **OpenCode Go** card in Desktop, and paste the
key from your OpenCode account. `NUBOLS_OPENCODE_GO_API_KEY` and an
organization key file (`NUBOLS_OPENCODE_GO_KEY_FILE`) also work; a key saved in
Nubols takes priority. `/models` then lists the OpenCode Go catalog as
`opencode-go/<model>`. Each model uses its own protocol (Responses, Chat
Completions or Messages), chosen automatically.

## OpenRouter

Run `/auth openrouter`, or use the **OpenRouter** card in Desktop, with a key
from https://openrouter.ai/settings/keys. `NUBOLS_OPENROUTER_API_KEY` also works;
a key saved in Nubols takes priority. `/models` then lists OpenRouter's catalog
as `openrouter/<vendor>/<model>`, with the context length OpenRouter reports.
Requests use Chat Completions at `https://openrouter.ai/api/v1`
(`NUBOLS_OPENROUTER_BASE_URL` overrides it), and `/usage` records the cost
OpenRouter reports for each request.

## Ollama

Install [Ollama](https://ollama.com), start `ollama serve` on the machine where
Nubols runs, and pull a model with tool support. `/models` lists your installed
models as `ollama/<model>` while the server answers at
`http://localhost:11434/v1`; set `NUBOLS_OLLAMA_BASE_URL` for another address.
No key is needed, and `/auth ollama` reports whether the server is reachable.

Ollama serves each model with a fixed context window (`num_ctx`). Nubols reads it
from Ollama automatically and shows it in `/context`. Give the model at least
16,384 tokens, either in its Modelfile (`PARAMETER num_ctx 32768`) or with
`OLLAMA_CONTEXT_LENGTH` for the server: Nubols' instructions and tools alone use
about 4,000 tokens, and Ollama silently cuts prompts that do not fit. When a
window is too small, Nubols says so instead of sending the request.

## Add a provider

Run `/auth add`, or use **Add provider** under Settings → Providers in Desktop
and Web, to connect:

| Type | What it asks for |
| --- | --- |
| Local or custom server | Address, and a key if the server needs one |
| Azure OpenAI | Resource name, deployment names, and a key or the Azure CLI |
| Vertex AI | Project, region, model names, and the Google Cloud CLI or an access token |
| Amazon Bedrock | Region and a Bedrock API key |
| OpenAI API, Anthropic API | A key |

You can add as many as you like, including several of the same type. **Test**
lists the models and sends one short request, which your provider may bill, and
shows the provider's own error if it fails. `/auth add` tests before saving.

`/models` then lists the provider's models as `<provider>/<model>`. Nubols asks
the provider which models it has; type their names when it cannot list them, as
with Azure deployments. For a local server, set the context size to what it
actually serves.

`/auth` lists your providers so you can edit, test or remove them. Each key is
saved apart from the other settings, is never shown again, and is only sent to
the address it was saved for: changing the address asks for the key again.
Chats that used a removed provider ask you to choose another model; adding a
provider with the same name brings them back.

An address is seen from the machine running Nubols. In a Cloud workspace,
`localhost` is that workspace, not your computer.

Providers are saved in `<nubols-dir>/providers.json`. The `config.json` and
environment settings below keep working beside them. Vertex AI covers Gemini and
partner models with its OpenAI-compatible API, not Claude; Bedrock covers the
models with its OpenAI-compatible API.

## Direct Anthropic Messages API

Configure this connection explicitly to use a Claude Console API key and API
billing. It is independent of the local Claude Code connection.

```json
{
  "provider": "anthropic",
  "url": "https://api.anthropic.com/v1/messages",
  "protocol": "anthropic_messages",
  "api_key": "$ANTHROPIC_API_KEY"
}
```

and the model on the Default agent, `~/.nubols/agents/default.md`:

```markdown
---
model: claude-opus-5-5
reasoning_effort: medium
---
```

Nubols keeps Claude Code and the Messages API as separate routes. A failed or
refused request leaves the route selected for the session. When a Claude model
declines a request on the Claude Code route, Claude Code retries it on another
Claude model, which continues the chat. Nubols says so in the reply and records
the usage under the model that answered. For direct Messages
API calls, Nubols uses provider-reported token usage and models.dev list prices
for USD estimates. A higher-context tier, such as Haiku 5.5's above 100,000
tokens, is selected when total prompt input, including cache reads and writes,
exceeds it. Estimates distinguish five-minute and one-hour cache writes when the
API reports the split. Native `api.anthropic.com` requests mark the tool catalog,
system prompt and latest cacheable message for the default five-minute prompt
cache. Compatible gateways keep their existing request shape; Nubols does not
assume they support Anthropic cache controls. Claude Code manages its own cache.
Use `model_prices` for custom tariffs
and gateway pricing. Missing required rates leave the estimate unknown.

## OpenAI API and other endpoints

Create or edit `~/.nubols/config.json`. This example is for an OpenAI-compatible Chat Completions endpoint; replace the URL:

```json
{
  "provider": "openai",
  "protocol": "chat_completions",
  "url": "https://your-provider.example/v1/chat/completions",
  "api_key": "$NUBOLS_PROVIDER_API_KEY"
}
```

Then set the model on the Default agent, `~/.nubols/agents/default.md` (or pick it with `/models` and **Ctrl+D**):

```markdown
---
model: your-model-id
---
```

Supply `NUBOLS_PROVIDER_API_KEY` in the environment that launches Nubols. This is an example user-chosen variable referenced by configuration, not an automatic provider override. Keep keys out of shared transcripts and version control.

Protocol describes the wire format; provider identity describes routing and authentication. Responses, Chat Completions and Anthropic Messages have adapters today. Recognizing another protocol name does not mean its adapter exists. See [configuration fields](config.md).

## Azure OpenAI, Vertex AI and Amazon Bedrock

Set the provider in the runtime config and the model on the Default agent, or use the matching
provider prefix in a session model slug. Set the resource variables and
credential in the runtime environment. You can supply the complete inference
endpoint as `url` in a config for that provider and set `protocol` explicitly.

| Provider ID | Resource | Model | Credential |
| --- | --- | --- | --- |
| `azure` | `AZURE_RESOURCE_NAME` | Azure deployment name | `AZURE_OPENAI_API_KEY` or `AZURE_OPENAI_AUTH_TOKEN` |
| `google-vertex` | `GOOGLE_CLOUD_PROJECT` and optional `GOOGLE_VERTEX_LOCATION` | OpenAI-compatible model ID such as `google/gemini-3.5-flash` | `GOOGLE_VERTEX_ACCESS_TOKEN` |
| `amazon-bedrock` | `AWS_REGION` or `AWS_DEFAULT_REGION` | Bedrock Mantle Chat Completions model ID | `AWS_BEARER_TOKEN_BEDROCK` |

Azure defaults to Responses v1. Vertex uses the OpenAI-compatible Chat
Completions endpoint. Bedrock uses Mantle Chat Completions and a bearer key.
For Vertex, set `GOOGLE_VERTEX_AUTH_MODE=adc` to acquire a fresh token
through `gcloud auth application-default print-access-token`. For Azure
Entra ID, set `AZURE_OPENAI_AUTH_MODE=cli` to use the active Azure CLI
account. Explicit tokens and keys take precedence. These routes use
cloud provider billing.

## Understand which setting wins

Base configuration can be overridden by an agent profile and session settings. Selecting a model for one session does not necessarily change new sessions or every profile. Ask [Configurer](configure-by-asking.md) to inspect the winning setting before editing files.

## Troubleshoot

- **Missing models:** check the login in this environment, reopen the catalog, and inspect provider errors.
- **401 or 403:** check credentials, endpoint and account access. Do not paste keys into chat.
- **Unsupported protocol:** choose an implemented adapter and matching endpoint.
- **Images rejected:** select an image-capable model; see [image input](input-images.md).
- **Local endpoint unavailable:** check reachability from the runtime. Cloud's localhost is the remote workspace, not your computer.

Next, follow the [quick start](quickstart.md) for a first task, or learn the [terminal UI](tui.md) and [permissions](permissions.md).

## Compare providers

| Provider (ID) | Sign-in | Model list | Wire protocol | Context window | Cost in `/usage` |
| --- | --- | --- | --- | --- | --- |
| ChatGPT plan (`openai-chatgpt`) | `/auth chatgpt` (browser) | Your account's catalog | Responses | Account catalog, then models.dev (OpenAI) | Subscription requests; no dollar estimate |
| Claude Code (`claude-agent`) | `/auth claude` runs `claude auth login` | Claude Code's model picker | Local `claude` CLI; Nubols' tools are listed in the prompt, replies stream as they are written, and a malformed tool call is sent back once for repair | Reported by Claude Code each reply, then models.dev (Anthropic) | Subscription with a claude.ai sign-in; the cost Claude Code reports with an API key |
| OpenCode Go (`opencode-go`) | `/auth opencode`, `NUBOLS_OPENCODE_GO_API_KEY` or a key file | OpenCode Go `/models` | Responses, Chat Completions or Messages, per model | models.dev (OpenCode Go) | Subscription requests |
| Anthropic API (`anthropic`) | `api_key` in config | Configured model | Messages | models.dev (Anthropic) | Estimated USD from models.dev at `api.anthropic.com`; `model_prices` for gateways |
| OpenAI API (`openai`) | `api_key` in config | Configured model | Responses or Chat Completions (`protocol`) | models.dev (OpenAI) | Estimated USD from models.dev at `api.openai.com`; `model_prices` for gateways |
| Azure OpenAI (`azure`) | `AZURE_OPENAI_API_KEY`, `AZURE_OPENAI_AUTH_TOKEN` or the Azure CLI | Deployment name | Responses | models.dev (Azure, then OpenAI by deployment name) | Estimated USD from models.dev when the deployment is named after the model |
| Vertex AI (`google-vertex`) | `GOOGLE_VERTEX_ACCESS_TOKEN` or application default credentials | Configured `google/…` model | Chat Completions | models.dev (Vertex AI) | Estimated USD from models.dev |
| Amazon Bedrock (`amazon-bedrock`) | `AWS_BEARER_TOKEN_BEDROCK` | Mantle model ID | Chat Completions | models.dev (Bedrock) | Estimated USD from models.dev |
| OpenRouter (`openrouter`) | `/auth openrouter` or `NUBOLS_OPENROUTER_API_KEY` | OpenRouter `/models` | Chat Completions | Reported by OpenRouter's catalog | The cost OpenRouter reports for each request |
| Ollama (`ollama`) | None; `/auth ollama` checks the server | Your installed models | Chat Completions | The model's `num_ctx` from Ollama's `/api/show`, else `OLLAMA_CONTEXT_LENGTH`, else the model's maximum | Free while it runs on this machine |
| Other OpenAI-compatible endpoint (LM Studio, vLLM, llama.cpp…) | `api_key` in config, if required | Configured model | Chat Completions or Responses (`protocol`) | `model_context_limits` or `context_limit`, else the 300,000-token default | Free at a loopback address; otherwise USD with `model_prices` |

Which credential wins when several are set is described in [environment precedence](environment.md#precedence). Setup for each provider is above.

## Context windows and prices

`/context`, auto-compaction and the space reserved for a reply depend on the model's context window. Nubols uses the first of:

1. Your configuration: an agent's `context_limit`, then `context_limit`, then `model_context_limits` in `config.json`.
2. A window the provider reported, such as Claude Code's per-reply `contextWindow` or the ChatGPT account catalog. Nubols remembers these in `<nubols-dir>/cache/context-windows.json`, so they apply after a restart.
3. For Ollama, the window it actually serves: the model's `num_ctx` from `/api/show`, else `OLLAMA_CONTEXT_LENGTH` when it is set for Nubols too, else the model's trained maximum (labelled "the server may serve less"). Ollama silently drops the start of a prompt that exceeds `num_ctx`, so set it to at least 16,384: Nubols' instructions and tool schemas alone use about 4,000 tokens.
4. The [models.dev](https://models.dev) catalog: a trimmed copy for the providers above is compiled into Nubols, so it works offline from the first run.
5. A 300,000-token default, labelled "default limit (model window unknown)" in `/context`.

`/context` names the source it used, for example "window from models.dev bundled 2026-11-27".

Until a provider reports usage, context size is estimated at 4 bytes per token. After that, `/context` and auto-compaction start from the provider's measured input for the messages it saw and estimate only the messages added since. Windows under 32,000 tokens reserve at most a quarter for the reply (half otherwise). When instructions and tools alone do not fit, a turn fails with a message that names both sizes instead of sending a prompt the server would cut.

The same catalog supplies API list prices for `/usage` cost estimates when no `model_prices` entry is configured; see [usage pricing](config.md#usage-pricing-snapshots).

The TUI and `nubols --serve` refresh the catalog in the background at most once a day, on a model request made at least 30 seconds after they start; no thread waits while idle. The download (about 7 MB, or nothing when unchanged) is trimmed to token limits and prices and saved as `<nubols-dir>/cache/models.json`; it replaces the compiled-in copy when newer. A failed download keeps the current data. Batch runs never download. Turn the refresh off with `NUBOLS_MODELS_FETCH=0` or `"model_registry_fetch": false`, or point it at a mirror with `NUBOLS_MODELS_URL`.

Maintainers update the compiled-in copy with `scripts/update-model-registry.py`, which rewrites `resources/models/registry.json` and lists the models.dev providers Nubols uses.
