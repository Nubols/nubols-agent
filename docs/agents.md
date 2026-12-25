# Agents

An **agent** is a named configuration profile stored as a Markdown file with YAML frontmatter. It defines exactly what a session can do: which tools it has, which MCP servers, which skills, which hooks.

## Choose a profile

- **Default:** uses the ordinary capability catalog, subject to selections and exclusions. Configuration tools are opt-in even here.
- **Named profile:** explicitly selects native tools, MCPs, skills, commands and hooks. Omitted native tools are unavailable. Model and generation settings inherit when omitted.
- **Default agent file:** `.nubols/agents/default.md` customizes Default (model, effort, security, prompt) with different omission rules; see below.

Project `AGENTS.md` rules always apply. Rule files in `.nubols/rules/` have a separate rule: an agent body replaces the ones it does not select, and an explicit `rules:` list opts files back in. Without a body or selector, your rule files stay active.

For a practical profile, follow [permissions](permissions.md#select-tools-explicitly). For setup by conversation, use [Configurer](configure-by-asking.md). The rest of this page is the file-format reference.

---

## File location

Agent files live in `.nubols/agents/` and follow the same hierarchy as the rest of the config:

```
~/.nubols/agents/reviewer.md      ← global, available in every project
.nubols/agents/build.md           ← workspace-specific
.nubols/agents/plan.md
```

The file stem (`build`, `reviewer`, …) is the agent's name used to reference it from the CLI, API, and hooks.

---

## Format

The minimal agent is just a prompt — no frontmatter required:

```markdown
You are a focused code reviewer. Only suggest changes, never apply them.
```

A fully-specified agent (all fields optional):

```markdown
---
model: qwen/qwen3-coder-480b-a35b-instruct
temperature: 0.2
max_tokens: 8192
thinking: false
context_limit: 60000
auto_summarize: true
security_mode: sandbox
description: Reviews code for quality and security

tools:
  read_file: allow

mcp:
  - github

rules:
  - coding-style

skills:
  - code-review

hooks:
  - webhook-github
  - cron-daily
---

You are a code reviewer. Focus on correctness, security, and existing patterns.
Provide feedback without making direct changes.
```

---

## Frontmatter fields

### Config overrides

All fields are optional. When absent a named agent inherits the [Default agent](#default-agent)'s value.

| Field | Type | Description |
|-------|------|-------------|
| `model` | string | Model identifier (e.g. `gpt-4o`, `claude-sonnet-4-6`) |
| `temperature` | number | Generation randomness (0.0–2.0) |
| `max_tokens` | integer | Max tokens per response |
| `thinking` | boolean | When set, explicitly enables (`true`) or disables (`false`) the model's thinking/reasoning step. Omit to use the model's own default. Set `false` for models that think by default (e.g. Qwen3) when you don't want the overhead. |
| `reasoning_effort` | string | Requested effort; accepted values and applicability depend on provider/model. Session overrides take precedence. |
| `context_limit` | integer | Overrides the displayed context limit. Auto-compaction triggers at 80% of the input budget; for models with an unknown window it uses 250,000 estimated tokens |
| `auto_summarize` | boolean | Auto-compact when over `context_limit` |
| `base_instructions` | boolean | `false` uses the body in place of Nubols' own instructions. Default `true`. See [Body](#body). |
| `security_mode` | string | `default`, `sandbox`, or `full`. A session override takes precedence. |
| `description` | string | Human-readable description (shown in `GET /sessions`) |
| `icon` | string | Icon the apps show for the agent (for example `search`, `code`, `rocket`); chosen by clicking the icon on its card. Unknown names show the usual robot. |
| `color` | string | Color of that icon: `blue`, `teal`, `green`, `yellow`, `orange`, `pink` or `purple`; chosen with the icon. Without one, or with an unknown name, it has the color of the text around it. |

### tools

Controls which native tools are available in the session. **Absent = no tools.**

Only listed tools appear in the model's tool list. Unlisted tools cannot be called.

```yaml
tools:
  bash: allow       # run without any prompt
  read_file: allow
  edit_file: ask    # exact-match create/edit, always confirm
  search_files: allow
  list_files: allow
  create_subagent: allow
  list_subagents: allow
  control_subagent: allow
```

| Value | Behaviour |
|-------|-----------|
| `allow` | Run without any confirmation prompt |
| `ask` | Request confirmation; full mode skips prompts for available tools |
| `deny` | Exclude the tool |

Common native tool names include `bash`, `terminal`, `read_file`, `edit_file`,
`search_files`, `list_files`, `web_search`, `web_fetch`, `create_subagent`,
`list_subagents`, `control_subagent`, `load_skill`, and `load_mcp`.
`update_subagent` is only available inside subagent sessions. Configuration tools
`inspect_configuration`, `configure`, and the legacy `set_agent` require an
explicit `allow` or `ask` entry, including in unrestricted default profiles.
Full security mode skips permission prompts for available tools; it does not
add tools omitted or denied by a profile.

`load_skill` is added automatically when `skills:` is non-empty — no need to list it explicitly.
`load_mcp` is similarly added when the session has an enabled MCP selection.
Parent-side subagent tools follow the normal permission map; configured agents
must list them explicitly. `update_subagent` is intrinsic to child sessions so a
child can always report completion.

### Native file tools

- `read_file` returns bounded UTF-8 line ranges and reports truncation.
- `edit_file` creates a missing file or atomically replaces exact `old_text` in
  an existing file. It refuses blind overwrites and ambiguous matches.
- `search_files` performs bounded recursive regex or fixed-string searches.
- `list_files` provides bounded directory listings with optional recursion and
  glob filtering.

### Subset selectors

**For agent sessions, absent = empty.** Only what is explicitly listed is active.

| Field | Description |
|-------|-------------|
| `mcp` | MCP server names to enable. Absent = no MCP tools. |
| `skills` | Skill names this session can use via `load_skill`. Absent = no skills. |
| `hooks` | Hook names this session reacts to. Absent = the same hooks as a chat without a profile (those with `"default": true`); an explicit list, even empty, restricts it to the hooks named. |
| `commands` | Custom command names. Absent = no custom commands. |
| `rules` | Rule file names from `.nubols/rules/`. Omit with no body to keep your rules; a body replaces the ones not listed. Project `AGENTS.md` rules always apply. |

## Default agent

Default is an ordinary built-in agent profile. Nubols embeds one with no
settings; `.nubols/agents/default.md` overrides it. Like any same-name agent, a
project-level `default.md` replaces the global one as a whole: fields it omits
are not taken from `~/.nubols/agents/default.md`.

Default is where every chat's inherited model, reasoning effort, security mode,
thinking and generation settings live; `config.json` only holds runtime and
provider settings (see [configuration](config.md)). `/models`, `/effort`,
`/config`, Desktop and web all edit this file, creating
`~/.nubols/agents/default.md` from the built-in profile on first save:

```markdown
---
model: opencode-go/gpt-5.6-luna
reasoning_effort: high
security_mode: sandbox
---
Answer briefly.
```

Default keeps its own omission rules: omitted selectors keep the ordinary
catalog, and an explicit empty list such as `skills: []` disables that
category. Without a `model:`, Nubols warns at startup and `nubols doctor` asks
you to set one on the Default agent. The older `.nubols/default-agent.md` file
and agent keys in `config.json` are ignored and reported as leftovers.

### Body

Everything after the closing `---` is the agent's instructions. They follow Nubols' own instructions (how to work, edit, communicate and use tools) and **replace** the rule files that would otherwise be loaded.

Two variables are filled in: `{{date}}` (such as `2026-12-25`) and `{{model}}`. Any other braces stay as written.
Nubols' own instructions leave the date out: when it changes, the provider's cache of the
prompt no longer matches, so the next message of each chat is read again at full price.

To use the body **in place of** Nubols' own instructions, set `base_instructions: false`:

```markdown
---
base_instructions: false
---

You are a release bot. Today is {{date}}.
```

The Default agent is edited the same way. The apps show Nubols' instructions as its text; saving a changed text writes this setting, and **Reset** goes back to the text Nubols ships, which updates with each release. An edited text does not. Default keeps its rule files either way.

The working directory, security mode, skills, MCP servers and project `AGENTS.md` rules are always added after the instructions.

If `rules:` is also set, those rule files come first, then the body. This lets a custom persona reuse shared guidelines.

---

## Starting a session with an agent

### CLI — at startup

```bash
./nubols --agent reviewer
```

Starts the TUI with the `reviewer` agent active from the first turn.

### CLI — switching agents at runtime

Inside the TUI, use the `/agent` command:

```
/agent              # show current agent
/agents             # list available agents
/agent default      # restore Default without a named agent file
/agent reviewer     # switch to the reviewer agent immediately
```

The resolved profile takes effect on the next message. Explicit session overrides can still take precedence. The info line updates to reflect the change.

### HTTP API — first message

Start `nubols --serve` separately. These examples require the runtime token.
For the default persistent directory:

```sh
export NUBOLS_HTTP_TOKEN="$(cat ~/.nubols/http-token)"
```

Pass `agent` (name) or `agent_md` (raw markdown) in the first POST. Subsequent messages to the same chat ignore the field — the session config is already set.

```bash
# by name
curl -X POST http://localhost:7777/chat/my-build \
  -H "Authorization: Bearer $NUBOLS_HTTP_TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"message": "review this PR", "agent": "reviewer"}'

# inline
curl -X POST http://localhost:7777/chat/my-build \
  -H "Authorization: Bearer $NUBOLS_HTTP_TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"message": "start", "agent_md": "---\nmodel: gpt-4o\ntools:\n  read_file: allow\n---\nYou are a planner."}'
```

### HTTP API — change agent mid-session

```bash
curl -X PUT http://localhost:7777/chat/my-build/agent \
  -H "Authorization: Bearer $NUBOLS_HTTP_TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"agent": "build"}'
```

Takes effect on the next turn.

### Configurer — inspect, change, verify

Use `/agent configurer`, or start with `nubols --configurer`. The tracked profile
in `resources/agents/configurer.md` is compiled into the binary; local/global
`.nubols/agents/configurer.md` files override it. Registration is independent of the CLI flag, so
switching profiles needs no restart. Ordinary agents receive no configuration
tool schemas; any custom profile may explicitly opt in.

Before writing an agent or hook, Configurer clarifies missing purpose, scope,
permissions, and trigger/routing requirements. It uses supplied requirements
without repeating questions. New agents inherit the model: `model:` and optional
generation/security overrides are omitted unless explicitly requested or agreed.
Documentation examples are syntax references, not templates to copy. The profile
contains the common agent/hook format facts; detailed guides are read only for
missing details.

Configurer uses `inspect_configuration` for effective settings, winning files,
active-rule provenance, available capability definitions, and reload diagnostics.
It also reports executable/install paths, release and API versions, Git revision,
build status, state directory, global/project creation paths, capability search
order, and an index of documentation embedded in the binary.
Call `inspect_configuration({"documentation":"hooks"})` (or another listed topic)
to read one guide. Omit `documentation` or use `""` to inspect the actual setup;
blank values do not request a guide. Unknown topics return the valid topic index.
No checkout, network, or extra tool is required; the initial
inspection does not inject guide contents. Bundled docs match the compiled source,
not an unrelated checkout. It returns names and sources rather than credentials
or skill assets. `configure`
accepts a typed `changes` object, validates the whole request before mutation,
and returns effective values, sources, and the resulting tool list.

```json
{"changes":{"auto_compact":false,"token_budget_enabled":true,"token_budget_tokens":250000}}
```

Supported changes: auto-compact, hooks, token budget and sizes, turn-end scrolling,
full conversation screen, reasoning effort, security mode, and named agent
selection (`agent: "default"` restores the default profile). These call the same
neutral runtime service as the built-in `/config`, `/security`, `/effort`, and
`/agent`, bypassing custom slash-command overrides. Screen preference also saves
the default for fresh chats, matching `/config` behavior.

Use existing file tools to create or edit skills, agents, rules, commands, hooks,
and MCP definitions. Read the relevant documentation on demand, then inspect
again: catalogs fingerprint definitions and reload on inspection/next request.
Sibling skill assets remain lazy. Empty `changes` requests reload/inspection.
Settings affect subsequent requests; security and turn limits use the next turn's
snapshot. Agent handoff can revoke configuration tools, so its result includes
verification of the resulting profile. The legacy `set_agent` supports inline
markdown and is also opt-in.

---

## Hook ownership

A session receives a hook event only when the hook name appears in its `hooks:` list. The default session (no agent) additionally receives any hook with `"default": true` in `hooks.json`.

```yaml
hooks:
  - webhook-github   # this session handles GitHub webhook events
  - cron-hourly      # and the hourly cron job
```

Hook names must match the `"name"` field in `hooks.json`. See [hooks.md](hooks.md) for details.

---

## Listing available agents

```bash
curl http://localhost:7777/sessions \
  -H "Authorization: Bearer $NUBOLS_HTTP_TOKEN"  # live sessions with agent info
```

Agent files can be listed from the shell:

```bash
ls ~/.nubols/agents/ .nubols/agents/ 2>/dev/null
```
