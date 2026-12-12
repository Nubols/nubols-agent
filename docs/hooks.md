# Hook reference

For a first automation, follow [automate work](automation.md). This reference covers fields and routing. The runtime must remain running; hooks do not install a service.

Hooks let the agent react to external events without a human in the loop. When a hook fires it runs an agent turn in the owning session(s) — the same `run_turn()` that handles interactive messages, with access to all tools and MCP servers configured for that session.

---

## hooks.json

Hooks are defined in `.nubols/hooks.json`. The runtime catalog loads the file hierarchically (global → ancestors → session cwd). Closer definitions override hooks with the same name; unnamed hooks are combined. Malformed definitions produce source diagnostics. Catalog reads detect additions, edits and deletions without restarting. The existing hook worker reconciles local sources about once per second, across the workspace and live session cwds. Unchanged cron schedules retain their timing; deleted sources stop, file watches are reconciled, and Telegram credential changes cancel and reconnect the poller. Webhook paths are resolved on each request through one stable handler. The HTTP bind address and port remain startup settings. Inherited definitions run once; relative file watches resolve separately in each project. Queued events from changed definitions are discarded before dispatch.

```json
{
  "port": 7777,
  "telegram_token": "$TELEGRAM_BOT_TOKEN",
  "hooks": [
    {
      "name":    "webhook-github",
      "event":   "webhook",
      "path":    "/webhook/github",
      "default": true,
      "prompt":  "Push by {{pusher.name}}: {{head_commit.message}}"
    }
  ]
}
```

| Field | Description |
|-------|-------------|
| `port` | HTTP server port for webhooks and API (default: 7777) |
| `telegram_token` | Telegram Bot API token, shared across all telegram hooks |
| `hooks` | Array of hook definitions |

---

## Hook fields

| Field | Required | Description |
|-------|----------|-------------|
| `name` | recommended | Unique name. Sessions claim hooks by this name. |
| `event` | yes | `"webhook"` \| `"telegram"` \| `"cron"` \| `"file"` |
| `default` | no | If `true`, also fire in the default (TUI) session. Default: `false`. |
| `prompt` | yes | Template string rendered with event payload variables. |
| `filter` | no | JSON object — all fields must match the payload for the hook to fire. |

---

On Linux, `file` hooks are notified of changes immediately (inotify). On macOS they check the watched path once a second, so a change can take up to a second to start its turn.

## Session routing

Hooks are routed to sessions, not to named chats. A session "owns" a hook by listing its name in the `hooks:` selector of its `agent.md`:

```yaml
# .nubols/agents/ci-monitor.md
---
hooks:
  - webhook-github
  - cron-nightly
---
You are a CI monitor. React to build events.
```

When `webhook-github` fires:

1. Every session that listed `webhook-github` in its `hooks:` list receives the event and runs a turn in its own chat, with its own config and tools.
2. If the hook has `"default": true`, the default session **also** receives the event — in addition to any claiming sessions, not instead of them. A default session whose agent profile has an explicit `hooks:` list receives only the hooks it lists; a profile without `hooks:` receives default hooks like a chat without a profile.

### Default session

- **TUI mode**: the default session is the chat currently open in the terminal. A hook for that chat runs as one of its turns, like a message you typed: the `[hook]` header and its input in gray, then the reply, streamed, with any approval asked right there. If you are typing, your draft is kept for after the turn. Hooks for other chats run in the background.

### While the agent is working

- **Notices** (a background terminal or subagent finished) join the running turn before the agent's next step; nothing is interrupted.
- **Other hooks** never interrupt. They wait in the same queue as your messages, in arrival order, shown as `[hook] <name>`, and run after the turn.
- Ctrl+S steers with your first queued message: the running turn takes it at once, ahead of any hooks (a streaming answer is cut, a running command moves to a background terminal); Ctrl+Y takes back only your own messages. Queued hooks cannot be removed; pause hooks to stop them.
- A file hook fires once per change, even when one save is several file-system events.
- Desktop and the web interface show the same queue above the composer: messages you send while the agent works, and waiting hooks, in run order. **Steer** and **Edit** apply to your messages only. See the API's [chat queue](api.md#chat-queue).
- **Serve mode (`--serve`)**: the default session is a fixed chat named `"default"`.

### Unnamed hooks

Hooks without a `name` field cannot be claimed by sessions. They always behave as if `"default": true` and fire only in the default session.

---

## Event types

### `webhook`

Webhook reception requires `nubols --serve`. A normal TUI launch opens
no port and reports configured webhook hooks as inactive. Cron, file and
Telegram hooks continue to work without serving HTTP.

Listens for HTTP POST requests on a specific path. Webhook requests require the
same `Authorization: Bearer <token>` header as other non-health HTTP endpoints.

```json
{
  "name":    "webhook-github",
  "event":   "webhook",
  "path":    "/webhook/github",
  "default": false,
  "filter":  { "ref": "refs/heads/main" },
  "prompt":  "Push by {{pusher.name}} to {{ref}}: {{head_commit.message}}"
}
```

| Field | Description |
|-------|-------------|
| `path` | URL path the agent listens on |
| `filter` | All fields must match the payload (AND logic) |
| `prompt` | Template rendered with the flattened webhook body |

Template variables use dot-notation: `{{head_commit.message}}`, `{{repository.full_name}}`, `{{sender.login}}`, etc.

### `telegram`

Long-polls the Telegram Bot API for incoming messages. Set the bot token at the top level: `"telegram_token": "$TELEGRAM_BOT_TOKEN"`.

```json
{
  "name":    "telegram-inbox",
  "event":   "telegram",
  "default": true,
  "prompt":  "{{from.first_name}} says: {{text}}"
}
```

Available variables: `{{text}}`, `{{from.first_name}}`, `{{from.username}}`, `{{from.id}}`, plus any field from the Telegram `message` object in dot notation.

### `cron`

Fires on a repeating interval **or** at a specific time of day. Both fields may appear together on the same hook.

**Interval** — `every`

```json
{
  "name":   "cron-hourly",
  "event":  "cron",
  "every":  "1h",
  "prompt": "Summarize what changed in the last hour. Run git log --oneline -20."
}
```

`every` takes a positive whole number with `s`, `m`, `h` or `d` (for example `30s`, `5m`, `1h`, `1d`); a number without a suffix is seconds.

**Specific time** — `at`

```json
{
  "name":   "cron-standup",
  "event":  "cron",
  "at":     "09:00",
  "prompt": "Good morning. Summarize open PRs and any CI failures."
}
```

`at` accepts `HH:MM` in 24-hour local time. The hook fires once per day when the clock matches. Use `"at": "00:00"` for midnight.

**Both together**

```json
{
  "name":   "cron-combined",
  "event":  "cron",
  "every":  "30m",
  "at":     "08:00",
  "prompt": "Periodic check."
}
```

When both fields are set the hook registers two independent triggers on the same hook definition: one on the interval, one at the fixed time.

### `file`

Fires when a file or directory is modified (Linux inotify).

```json
{
  "name":       "watch-trigger",
  "event":      "file",
  "path":       "/tmp/trigger",
  "default":    true,
  "prompt":     "The file {{path}} was modified. Check what changed."
}
```

Available variables: `{{path}}` (watched path), `{{file}}` (filename within directory).

---

## Template syntax

Prompts use `{{key}}` or `{{a.b.c}}` placeholders filled from the event payload.

```
{{ref}}                      → "refs/heads/main"
{{head_commit.message}}      → "fix bug"
{{repository.full_name}}     → "acme/widgets"
{{sender.login}}             → "octocat"
```

Unknown keys are left as `{{key}}` in the rendered string.

---

## Filters

The optional `filter` object specifies payload fields that must match for the hook to fire. All fields must match (AND logic).

```json
"filter": {
  "ref":    "refs/heads/main",
  "action": "push"
}
```

---

## How the agent sees events

When a hook fires the rendered content is injected into the target chat as a
structured event message — a message with role `"event"` carrying the hook
name, source, and rendered content. The structure tells the LLM this turn was
triggered automatically. The agent then responds and calls tools as normal.

---

## Example — multi-session hook routing

```json
{
  "hooks": [
    {
      "name":    "webhook-github",
      "event":   "webhook",
      "path":    "/webhook/github",
      "default": true,
      "filter":  { "ref": "refs/heads/main" },
      "prompt":  "Main branch push: {{head_commit.message}}"
    },
    {
      "name":   "cron-hourly",
      "event":  "cron",
      "every":  "1h",
      "prompt": "Hourly check: summarize open issues."
    },
    {
      "name":   "cron-standup",
      "event":  "cron",
      "at":     "09:00",
      "prompt": "Good morning. What needs attention today?"
    }
  ]
}
```

With two sessions:

```yaml
# .nubols/agents/ci-monitor.md
---
hooks:
  - webhook-github
  - cron-hourly
---
You are a CI monitor.
```

```yaml
# .nubols/agents/notifier.md
---
hooks:
  - webhook-github
---
You are a notification router.
```

When a push to `main` arrives:

| Session | Fires? | Reason |
|---------|--------|--------|
| `ci-monitor` chat | ✓ | claimed `webhook-github` |
| `notifier` chat | ✓ | claimed `webhook-github` |
| default (TUI) session | ✓ | `"default": true` |

When the hourly cron fires:

| Session | Fires? | Reason |
|---------|--------|--------|
| `ci-monitor` chat | ✓ | claimed `cron-hourly` |
| default session | ✗ | no `"default": true` |
