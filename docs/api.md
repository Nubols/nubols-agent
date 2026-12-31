# HTTP API

The agent exposes a REST + SSE API on `127.0.0.1:7777` by default. The port and
bind address are configurable with `port` and `http_bind` in `config.json`.

All responses are JSON unless noted. Except for `GET /`, `GET /health`, and the
explicit liveness/readiness probes, every endpoint requires
`Authorization: Bearer <token>`. Set the token with
`NUBOLS_HTTP_TOKEN` or `http_token`; otherwise Nubols creates an owner-only token
at `~/.nubols/http-token`.

CORS is disabled unless exact origins are listed in `http_allowed_origins` or
`NUBOLS_HTTP_ALLOWED_ORIGINS`. Wildcard origins are rejected. To expose the API
on another interface, set `http_bind` explicitly; authentication remains required.

```bash
export NUBOLS_HTTP_TOKEN="$(cat ~/.nubols/http-token)"
```

---

## Phones

Only the shared local runtime (the desktop app's and terminal's) has these routes. See
[Use Nubols from your phone](phone.md).

| Route | Purpose |
| --- | --- |
| `GET /phone-access` | `on`, `ready` (a phone can connect), `problem` (`code`, `message`, `url`), the `phones`, a `request` (`name`, `number`) that waits for an answer, `account`, the computer's `name`, and the `host` a phone reaches it at |
| `PUT /phone-access` | `{"on": true}` publishes the runtime on the user's Tailscale network, `false` withdraws it. `{"account": true}` lets the Nubols Cloud page ask to connect without a code, from the owner's own Tailscale account. `{"name"}` names this computer on the other devices `icon` and `color` (lowercase names, or empty) are how the interface shows the computer |
| `POST /phone-access/code` | A link with a new one-time code; it replaces the last one |
| `POST /phone-access/claim` | `{"code", "name", "key"}` returns the device's `id` and the `number` both screens show. `key` is its P-256 public key, uncompressed, in base64. The Cloud page leaves out `code` while `account` is on. Takes no bearer token |
| `POST /phone-access/session` | `{"id"}` returns `accepted`, and a `nonce` once it is. `{"id", "nonce", "signature"}` returns a `token` that lasts `seconds`. The signature is ECDSA with SHA-256 over `nubols remote access`, the `host` and the `nonce`, one per line, as base64 of r and s. Takes no bearer token |
| `POST /phone-access/answer` | `{"number", "accept"}` accepts or refuses the waiting phone, with an optional `level`, `sessions` and `terminal` |
| `PUT /phone-access/phones/:id` | `level` (`view`, `ask`, `full`), `sessions` (names, or `null` for all), `terminal` (`true` lets it open shells, whatever the rest says; `false` by default) and `name` |
| `DELETE /phone-access/phones/:id` | Removes a phone and ends its open streams |

With a phone's token, `GET /phone-access/self` returns its `level`, the `computer`'s name, `icon` and `color`, whether it sees
`every_session`, may use the `terminal` and may change `settings`, and `DELETE /phone-access/self` removes it. Beyond that a phone only gets the
routes listed in `src/http/phone_rules.cc`: a new route is closed to phones until it is added
there. A phone's token works only while phone access is on and from the Tailscale account that
connected it. The runtime's own token is refused through Tailscale.
Only the page at `https://nubols.com` may call it, or at `NUBOLS_CLOUD_URL` when that is set.
`NUBOLS_TAILSCALE` sets another `tailscale` program.

---

## Provider sign-in

All provider endpoints require the runtime bearer token. Cloud supplies its
authenticated workspace gateway instead of exposing that token to the browser.
Provider credentials belong to the runtime. See [Models](models.md) for the
user-facing steps.

| Route | Purpose |
| --- | --- |
| `GET /auth/chatgpt` | Reports `authenticated`; never returns stored tokens. |
| `POST /auth/chatgpt` | Starts a five-minute flow; returns `flow_id`, `authorization_url`, and `callback_supported: true`. |
| `GET /auth/chatgpt/:flow_id` | Reports `pending`, `complete`, `error`, or `expired`, with a user-facing message. |
| `DELETE /auth/chatgpt/:flow_id` | Cancels the pending attempt and releases its loopback listener. |
| `POST /auth/chatgpt/:flow_id/callback` | Accepts JSON `{"callback_url":"..."}` from the user's browser; returns 202 when accepted or 400 when invalid. |
| `DELETE /auth/chatgpt` | Removes this runtime's stored sign-in. |
| `POST /auth/claude` | With `features.sign_in_terminal`: runs `claude auth login` on a terminal. Optional `rows`, `columns` and `term`. Returns 201 with `chat` and `terminal` for the [terminal routes](#terminals-and-shell-commands); its exit event has the new sign-in `status`. |
| `GET /auth/claude?refresh=1` | Checks the official CLI's current authentication state without returning credentials. |

Remote ChatGPT completion accepts only the pending flow's exact loopback URL
and OAuth state, rejects duplicate sensitive parameters and completed flows,
and never fetches the supplied URL. The original runtime retains the PKCE
verifier and performs token exchange and identity verification. Treat the
callback URL as sensitive: send it only in the authenticated POST body, not in
logs, analytics, browser storage, or a Cloud URL query.

Claude installation/login runs through the host's terminal integration; it is
not an unauthenticated runtime installer endpoint.

## Health

### `GET /`

Returns `{"status": "ok"}`. Use as a liveness probe.

### `GET /health/live`

Unauthenticated process-liveness probe. A successful response means the HTTP
process is alive; it does not guarantee initialization is complete.

```json
{"live":true,"status":"ok"}
```

### `GET /health/ready`

Unauthenticated readiness probe for local launchers and managed workspace
hosts. It returns `503` while Nubols is initializing or shutting down and `200`
when the runtime can accept work.

```json
{"ready":true,"status":"ready"}
```

### `GET /version`

Authenticated runtime and protocol version discovery.

```json
{"api_version":"1","name":"nubols","version":"0.4.0"}
```

### `GET /runtime/capabilities`

Authenticated feature discovery. Clients should use these flags when a feature
may differ between runtime versions. A feature set to `false` is explicitly not
available in the running runtime. `host` says where commands run: `os` is
`linux`, `macos` or `windows`, and `wsl` names the distribution inside WSL.
On Windows, `distributions` lists those sessions can also run in, the chosen or
the default one first, and `mode` says which do: `folder` (those in its folders),
`windows` (none) or `wsl` (all); see [Windows and WSL](windows.md).

A session that runs in one of them has `"wsl":"Ubuntu"` in lists and in its own
answer, and its folders as Windows names them. Requests that name no session,
such as `/workspace/files`, `/models`, `/agents` or `/commands`, take
`?wsl=Ubuntu` to be answered there.

```json
{
  "name":"nubols",
  "version":"0.4.0",
  "api_version":"1",
  "host":{"os":"linux","wsl":"Ubuntu"},
  "features":{
    "chat_capability_selection":true,
    "chat_selection":true,
    "chat_streaming":"sse",
    "composer_queue":true,
    "filename_titles":true,
    "history_transcript":true,
    "revision_checked_sends":true,
    "live_turn_events":true,
    "structured_commands":true,
    "session_cwd":true,
    "pasted_images":true,
    "sign_in_terminal":true,
    "terminal_frontend":true,
    "terminal_streams":true,
    "transient_chats":true,
    "user_subagents":true,
    "workspace_changes":true,
    "workspace_raw":true,
    "workspace_rename":true,
    "workspace_revert":true
  }
}
```

---

## Sessions

A **session** is the runtime pairing of a chat with an optional agent configuration. Sessions are created automatically on first use and persist to disk — messages, overrides, and metadata survive process restarts and are reloaded on demand.

Every session also has a persistent current directory inside the configured
workspace. Relative Bash and file-tool paths resolve from this directory.

### `PUT /chat/:name/cwd`

Change a session's current directory without starting an agent turn. `path` may
be workspace-relative or an absolute external project path, and must resolve to
an existing directory. In Sandbox mode, the selected directory becomes the
write boundary for that session.

```json
{"path":"projects/payments"}
```

The response is the updated session state, including `workspace_root`, `cwd`,
and `cwd_updated_at_ms`. When an existing chat moves to a different directory,
Nubols appends a passive `cwd_changed` event to its history. This informs the
model on the next user turn without starting a turn by itself.

### `GET /sessions`

List all live sessions.

**Response**

```json
{
  "sessions": [
    {
      "chat": "2026-05-02-1430",
      "agent": "build",
      "description": "Focused build agent",
      "model": "claude-sonnet-4-6"
    },
    {
      "chat": "2026-05-02-1512"
    }
  ]
}
```

Fields `agent`, `description`, and `model` are only present when the session has an agent definition.

---

## Chats

### `GET /chats`

List chats, their parent/child layout, effective agent, hook state, and any
active run. `display_name` is the LLM-generated title when available; a client
may show a temporary name until the first message has been titled. `agent_icon`
and `agent_color` are the ones its agent chose, if any. The order
is already arranged for rendering as a session tree.

**Response**

```json
{"chats": [{
  "name": "main",
  "display_name": "main",
  "kind": "chat",
  "parent_chat": null,
  "depth": 0,
  "run": null
}]}
```

### `GET /chats?view=selection`

With `features.chat_selection`, request a list for a particular client.
The response contains a `chats` array and the selected `project` root (empty for all projects). The optional `current` chat key marks
that client's active row without changing the runtime's active chat. Only
the current transient chat is included. Each saved row includes
`directory_known` and `directory_available`.

- `scope=project` includes saved chats under the runtime's project and their
  children. Unsaved chats belong to the current project. The default is `all`.
- `cwd` (an absolute, existing folder) names the client's own folder; its
  project replaces the runtime's. Terminals sharing one local runtime each send
  theirs.
- `saved=true` excludes unsaved chats.
- `details=false` (with `features.chat_navigation`) leaves out each row's model,
  settings sources and directories. It is much cheaper, for a list that
  refreshes itself.
- `order=recent` puts recently modified conversations first, keeping children
  grouped with their parent. Otherwise the active conversation comes first.

### `POST /chat/:name/resume`

Explicitly open a saved chat in its original directory. For a legacy chat
without a reliable directory, adopt the body's optional `cwd` (an absolute,
existing folder: the client's own) or else the runtime workspace, and report
`legacy: true`. The response contains `chat`, `cwd` and `legacy`. Listing a
chat never adopts a directory. An unknown chat returns 404. A missing saved
directory returns 409 with `error` set to `directory_missing` and the saved
`cwd`. No turn starts.

### `POST /chats/transient`

With `features.transient_chats`, create a draft with an empty JSON object.
The 201 response includes `chat`, `transient: true` and
`history_revision: "transient"`. Use the returned key with session settings
routes. No transcript is written and no other client's selection changes.

- `DELETE /chat/:key/transient` releases an unused draft (204). An unknown
  draft returns 404, a retained draft 409 and a saved key 400.
- `PUT /chat/:key/title` with `{"title":"My chat","publish_transient":true}`
  saves an empty draft under a unique key derived from the title. The response
  includes `chat` and `display_name`. Renaming a saved chat still keeps its key.
- `POST /chat/:key` with `{"message":"First prompt","publish_transient":true}`
  publishes the first literal user message and the draft settings together.
  Configure the draft before sending. No other request fields are accepted in
  this mode. The stream starts with `chat_published` carrying the new `chat`
  key, then follows the regular turn protocol. Use the new key for subsequent
  requests, including reconnects. A concurrent send against the same draft
  can receive a history conflict or 404. Never resubmit the message automatically.

### `POST /chat/:key/title/apply`

When `features.filename_titles` is available, a client publishing its first
message with `publish_transient: true` may opt in to a generated **filename**
by adding `?title=filename` to the turn URL. The runtime generates a title
alongside the first answer. Without this option, generated titles continue
to change only the display name.

Use the key from `chat_published` and the `request_id` from `user_accepted`.
Between turns, send `{"request_id":"…"}` to the apply route. A 202 response
means generation or another turn is still active. A 200 response contains
the resulting `chat` key. Switch to that key before sending more requests.
An explicit user title, a generation failure or a name conflict keeps the
original key. A missing chat returns 404. A missing, consumed or mismatched
title result returns 409. Pending results are in memory. Restarting the
runtime leaves the original saved conversation intact.

A successful rename emits `chat_renamed` with `previous` and `chat` on
`GET /runs/events`.

### `GET /runs/events`

Long-lived `text/event-stream` connection for live activity indicators. The
first event is a complete snapshot, followed by run lifecycle/status updates.

```text
data: {"type":"run_snapshot","runs":[]}
data: {"type":"run_status","action":"started","run":{"chat":"main","status":"thinking"}}
data: {"type":"run_status","action":"updated","run":{"chat":"main","status":"needs_input","input_prompt":"Allow tool?"}}
data: {"type":"run_status","action":"finished","run":{"chat":"main","status":"done"}}
data: {"type":"chat_title","chat":"main","display_name":"fix-login-flow"}
data: {"type":"chats_changed"}
```

The stream emits heartbeats while idle and can be safely reconnected; each
connection receives a fresh snapshot before incremental events.

### `GET /mcps`

Returns the configured MCP connection catalog without exposing raw credentials
or connection settings. Each entry reports its `generation` and runtime `state`:
`configured`, `loaded`, `stale`, `reconnecting`, or `failed`.

### `POST /mcps`

Creates or replaces a connection in the nearest workspace `mcp.json`. The
request accepts a name, description, `transport` (`http` or `stdio`), and the
corresponding URL or command array.

Replacing a loaded connection marks its old generation stale immediately. New
calls reconnect lazily using the replacement configuration, while an RPC already
in progress finishes on its original connection. Failed replacements are reported
as `failed` and never silently fall back to stale tools.

### `PUT /agents/:name`

Saves an agent Markdown document in the nearest workspace `.nubols/agents/`
directory. The request body is `{"agent_md":"---\n..."}`. `Default` saves
`agents/default.md`, the Default agent whose `model`, `reasoning_effort` and
`security_mode` every chat inherits. `GET`/`PATCH /configuration/defaults` read
and write those three fields on that file, with unchanged request and response
shapes. They also hold `subagents` (default `false`): with it on, chats without a
configured agent are offered `create_subagent`, `list_subagents` and
`control_subagent` together; a configured agent gets them only by listing them.

### `GET /chat/:name`

Retrieve full message history for a chat. Tool calls and their results are collapsed into the preceding assistant message for readability.

**Response**

```json
{
  "chat": "main",
  "messages": [
    {
      "role": "user",
      "content": "refactor the auth module",
      "created_at_ms": 1784649600000
    },
    {
      "role": "assistant",
      "content": "I'll start by reading the current implementation.",
      "created_at_ms": 1784649601200,
      "completed_at_ms": 1784649604300,
      "tool_calls": [
        {
          "name": "read_file",
          "args": {"path": "src/auth.cc"},
          "result": {"content": "..."}
        }
      ]
    },
    {"role": "assistant", "content": "Here's my plan…"}
  ]
}
```

`created_at_ms` and `completed_at_ms` are Unix epoch timestamps used by clients
for presentation and turn-duration reporting. They are session metadata only:
Nubols removes them when projecting stored messages into model context, so the
LLM never receives them. Older messages written before these fields existed may
omit either timestamp.

**Pages.** `?limit=N` (1–1000) returns only the latest `N` messages. A page that
would start mid-turn widens back to that turn's user message. Add
`&before=<history index>` for the page before it. A paged response also has
`has_more` (older messages exist) and `first_index` (the history index of the
page's first message, the next page's `before`). `&after=<history index>`
leaves out everything before that index, to read forwards or one part of a chat:

```text
GET /chat/main?limit=80                    → newest 80, has_more, first_index
GET /chat/main?limit=80&before=412         → the 80 before history index 412
GET /chat/main?limit=80&after=412&before=470  → from history index 412 up to 470
```

Without `limit` the whole history is returned, as before. An invalid `limit`,
`before` or `after`, or either index without `limit`, returns 400.

**Failed runs.** A run that stops on an error (a provider error such as a
used-up quota, or a run budget) saves why, after its last message:

```json
{"role": "event", "event": "run_error", "error_code": "provider_error",
 "content": "You exceeded your current quota…", "created_at_ms": 1784649605000}
```

It is for display only: like the compaction marker, it is never sent to the
model.

When the user has to sign in to the provider or set it up first, the entry also
has `provider_setup` with the provider's id, such as `claude-agent`. So does the
streamed error. The text says what is wrong, not where to fix it: show your own
way there. The terminal app adds `Run /auth claude`; the desktop and web apps
show a button that opens the provider settings.

### `DELETE /chat/:name`

Cancel any active turn, wait for it to finish, then delete the chat file and
remove its session. The operation is idempotent and returns `204` even if the
chat was already removed. With `features.chat_navigation`, `?strict=true`
returns `404` for an unknown chat instead.

### `POST /chat/:name/cancel`

Request graceful cancellation of the chat's active turn, whatever started it:
the user's send, a queued message, a hook or a notice (as Ctrl+C does in the
TUI). The current provider response is allowed to finish so usage is
recorded; no further tools or model requests are started. Partial assistant
output is saved and the endpoint returns `202` with
`{"ok":true,"status":"cancelling"}`. The queue is kept: the next queued item
runs after the stopped turn. The request is `404` if no turn is active.

### `GET /chat/:name/session?view=settings`

The session state without `llm_request_log`, the record of every model request,
which grows with the chat and is read from the local usage statistics (clearing
those empties it). Clients that only show the session's agent, model,
effort and security should ask for this view.

### `GET /chat/:name?view=outline`

Every prompt of the chat with the start of its answer, for a list of prompts
that covers messages not loaded yet. `index` is the prompt's
`history_start_index`; `prompt` and `reply` are cut to 300 and 600 bytes.
Steered messages are left out.

```json
{"chat": "main", "history_revision": "…",
 "outline": [{"index": 0, "prompt": "Fix the login test", "reply": "The test expected…"}]}
```

### `GET /chat/:name?view=transcript`

With `features.history_transcript`, request a complete display transcript
with one row per stored history index. Calls and results retain their
separate `tool_use` and `tool_result` rows. Shell rows include `cmd`,
`output` and `exit_code`. Hidden rows use `{"role":"event","silent":true}`
so indices remain stable without exposing hidden text. Provider continuation
state and internal prompt fields are omitted. Pagination parameters are not
supported for this view. The default view still groups calls under replies.

### Revision-checked sends

With `features.revision_checked_sends`, send exactly `message` and a nonempty
`history_revision` from the last history response to `POST /chat/:name` for a
saved chat. Configure the session separately. The runtime compares the
revision before admitting the send and again after acquiring the chat lock,
before executing commands or calling a provider. Stale history returns 409
with `history_conflict`. If the history changes while waiting for the lock,
the stream emits an error with the same code and a failed status. Refresh
the transcript and preserve the draft for the user to review.

### `POST /chat/:name/commands/inspect`

When `features.structured_commands` is true, clients can request a snapshot
with a JSON body such as `{"message":"/context"}`. The response is a single
`command_result` object. Inspection reads the latest saved messages, works
during a running turn and adds nothing to history or the queue.

Supported commands are `/help`, `/commands`, `/rules`, `/agent`, `/agents`,
`/cwd`, `/context`, `/config` and `/usage`. Only `/usage` accepts arguments.
An unknown chat returns 404. Unsupported commands, changes to settings,
malformed requests and overrides by a user command return 400.

The same structured `output` array is included in streamed `command_result`
events and newly recorded command entries. Existing `content`, `format` and
`data` are unchanged. Output items appear in presentation order. Each has
a `kind` (text, heading, list, field, context, usage or session), a string
`label` and a string array `values`. Text uses the label verbatim. Context
and usage views read their snapshots from `data`. Older history may omit
`output`.

```json
{"type":"command_result","command":"usage","format":"text","content":"Usage: /usage [1d..3650d] [costs]\n","data":{},"output":[{"kind":"text","label":"Usage: /usage [1d..3650d] [costs]\n","values":[]}]}
```

### `GET /chat/:name/stream`

Reconnect to an active turn's replayable SSE stream. Returns `204` when the chat
has no active turn; this is an expected idle state, not an error.

### `GET /chat/:name/events`

Subscribe to hook and background-turn SSE events. A new connection replays the
current active turn, then follows live events. Load completed history with
`GET /chat/:name`; old completed turns are not duplicated into a new subscription.
`X-Nubols-Replay-Policy: active-turn` identifies this behavior.

The optional `?replay=tail` instead includes the retained completed tail, capped
at 256 KiB or 256 events per bus. If earlier events were discarded, the stream
first sends `{"type":"replay_reset","reason":"completed_history_trimmed",
"history_required":true}`. Such a consumer must reload durable history rather
than present a partial tail as a full answer. Active turns are fully retained;
existing subscribers pin unread events until delivery or disconnect, so trimming
does not interrupt their output.

### Pending composer input

With `features.composer_queue`, a client can persist unsent text for a saved
chat while a turn is running. These operations never schedule a turn.
Pending input survives a restart and follows a chat rename. Forks start with
empty input. Deleting a chat removes its pending input and recovery file.

`GET /chat/:name/pending` returns an opaque `revision` and an ordered `items`
array. Each item has `kind` (`message` or `hook`) and `text`. For a hook the
text is a display label. No event payload is returned.

`POST /chat/:name/pending` accepts the current `revision` and an `action`.
It returns the updated snapshot on success.

- `append` adds a nonempty `message`. Shell and slash commands, NUL bytes
  and event objects are rejected.
- `restore` removes the newest user message and returns it in `message`,
  skipping hooks so the composer can restore a draft.
- `take` removes the first item and returns it in `message` only if it is
  a user message. A hook at the front stays in place and blocks this action.

A stale revision returns 409 with `pending_conflict`. If no message is
eligible, the response is 409 with `no_pending_message`. Reload after an
ambiguous disconnect before deciding whether to submit another action.
Use the chat queue below for work that should run automatically.

### Chat queue

While a chat is busy, the user's new messages and the hooks that arrive for it
wait in one queue, in arrival order, and each runs as its own turn when the
previous one ends. Hooks never interrupt a turn. (Notices from a finished
background terminal or subagent instead join the running turn before its next
model request.)

- `GET /chat/:name/queue` returns `{"items":[...]}` in run order. Each item is
  `{"id", "kind": "message"|"hook", "label", "content", "source", "steer"}`. `source` is
  what started a hook (`cron`, `webhook:/path`, `terminal:<name>`, …); empty for messages.
- `POST /chat/:name/queue` with `{"message": "..."}` queues a message and
  returns `202` with its `id`.
- `DELETE /chat/:name/queue/:id` takes back one of the user's messages. Hooks
  cannot be removed (`404`); pause hooks to stop them.
- `POST /chat/:name/queue/:id/steer` hands that message to the running turn
  at once. Nothing is stopped. An answer still streaming is cut, and its text
  so far is kept. A `bash` command still running moves to a background
  terminal; its result says so, names the terminal, and its exit notice
  arrives later. Other tool calls finish first. The turn then takes the
  message before its next model request (or instead of ending) and streams
  `{"type":"steered","message":{...}}` on the turn's stream. The stored user
  message has `"steered": true` and keeps the user's text in `content`; the
  steering note is in `harness` and reaches the model as a
  `<system-reminder>` block. If the turn ends before taking it, the message
  runs next, ahead of waiting hooks, as a plain message.

Changes stream on `GET /chat/:name/events` as `{"type":"queue","items":[...]}`
(only while something waits). A queued message's turn starts with
`{"type":"queued_turn_start","message":{...}}`, then streams like any turn and
ends with `hook_end`. A hook's `hook_start` is sent when it starts, not when it
is queued.

### Admission and overload

The Runtime API retains its normal HTTP worker count and reserves four workers
from long-lived SSE streams (one stream slot on pools with four or fewer workers).
Excess streams or requests beyond bounded connection admission return `503`,
`Retry-After: 1`, and
`{"error":"runtime_overloaded","retry_after_seconds":1}` before a turn starts.
This explicit response is safe to retry. A reset, arbitrary transport failure,
or partial response is not equivalent to rejected admission; retrying those may
duplicate work. Accepted normal connections are capped at 256, and the dedicated
rejection lane at 32; kernel/network/client timeouts still apply outside those
queues. Limits concern HTTP connections, not webhook fanout.

### `GET /diagnostics/resources`

Authenticated runtime resource counters: `sessions`, `event_buses`,
`event_replay_bytes`, `event_replay_events`, `active_tasks`, `chat_mutexes`,
`hook_order_entries`, and the completed replay byte/event limits. These report
live ownership, not RSS or C++ allocation-stack attribution. The snapshot spans
several separately locked registries, so inspect idle snapshots for leak/retention
assertions rather than assuming an atomic cross-registry view during active work.
The `allocator` object reports the startup arena policy and optional glibc
arena used/free and mmap byte counters. These describe allocator ownership and
caches, rather than resident pages; see `profiling/README.md` for overrides.

### `POST /chat/:name/input`

Respond to an input request with `{"id":"...","choice":0}`. The `id` may
be the HTTP input id or the active run id for subagent/runtime input. Input
requests remain open until answered or cancelled.

### `PUT /chat/:name/hooks`

Pause or resume hooks for a chat.

```json
{"paused": true}
```

### Terminals and shell commands

`GET /chat/:name/terminals` lists a chat's terminals and
`POST /chat/:name/terminals/:terminal/stop` stops one without telling the agent,
unless the body has `"notify": true`. With
`features.terminal_streams`, a client can also open and use them:

- `POST /chat/:name/terminals` with optional `name`, `command`, `rows` and
  `columns` opens a terminal in the chat's folder and security mode. Returns 201
  with its `terminal` name. A name in use by a running terminal returns 409.
  `"user_shell": true` without a command opens the user's own shell, with their
  pager; it ends when the last client reading its stream disconnects.
- `POST /chat/:name/shell` with `command` and optional `rows`, `columns` and
  `term` runs one command, like `!command` in the TUI. When it ends, the command
  and the start of its output join the chat's history; no turn starts. Returns
  201 with a `terminal` id for the routes below and a `run_id` that
  `POST /runs/:id/cancel` accepts. Returns 409 while the chat is busy.
- `GET .../terminals/:terminal/stream` is an SSE stream of raw output. It starts
  with `terminal_start`, whose `size` is the byte count printed so far, then sends `terminal_output` events with base64 `data`
  and the byte `offset` of their first byte, then `terminal_exit` with
  `exit_code` and `[DONE]`. To resume, pass `?offset=` one past the last byte
  received. The runtime keeps about the last 256 KiB; a later first offset means
  some output is gone. A shell command's exit event also has `output`,
  `cancelled` and the new `history_revision`.
- `POST .../terminals/:terminal/input` sends base64 `data` as keyboard input.
- `POST .../terminals/:terminal/size` takes `rows` and `columns`.

Output and input are base64 because terminal bytes are not always valid text.

### `POST /chat/:name/subagents`

With `features.user_subagents`, starts a subagent from a saved chat, as the
TUI's `/subagent` does:

```json
{"task":"Review the parser","agent":"review"}
```

`agent` is optional and defaults to the parent's profile. Returns 201 with the
new `chat`, its `parent` and the `agent` in use. The child runs at once; follow
it through `GET /chat/:name/events`. With `features.terminal_frontend`,
`"start": false` only creates it. Subagents cannot start their own.

### `POST /chat/:name/report`

Writes a subagent's report, adds it to the parent chat and marks the subagent
done. The body may hold a `note` for the report. The request waits for the model
and returns `{"chat","parent","report"}`. It returns 400 for a chat that is not
a subagent, 409 while the subagent is running and 502 when no report was made.

### `PUT /chat/:name/capabilities`

With `features.chat_capability_selection`, choose which skills and MCP servers
one saved or unsaved chat uses. Send either list or both:

```json
{"skills":["review"],"mcps":null}
```

A list replaces the chat's selection, `[]` turns that kind off, and `null`
returns to what the chat's agent allows. A missing key is left unchanged.
Names come from `GET /capabilities?chat=` and `GET /mcps?chat=`; an unknown name
returns 400 and changes nothing. Selected MCP servers connect before the
response, and the next model request uses them. Local stdio servers stay off in
Sandbox mode. The response is the chat's session state, where
`selected_skills` and `selected_mcps` appear only while a selection is set.

### `PUT /chat/:name/title`

Set the title that lists show, as Rename does in the UI and `/rename` in the
TUI. The chat keeps its name (the key in URLs and storage), so its terminals,
notices and links stay attached. The title is one line with spaces collapsed,
at most 120 bytes. A title set this way is never replaced by the generated one.

```json
{"title": "Release checklist"}
```

Returns `{"ok": true, "display_name": "Release checklist"}`; `400` for an empty
title, `404` for an unknown chat. Clients receive `chat_title` on
`GET /runs/events`.

### `PUT /chat/:name/pin`

Pin or unpin a chat. `GET /chats` reports `pinned_at_ms` (`0` when not
pinned); clients list pinned chats first in their project, most recently pinned
first.

```json
{"pinned": true}
```

### `PUT /chat/:name/read`

Mark a chat as read. `GET /chats` reports `unread`: a reply ended in the chat
while no terminal showed it. A stopped reply and a subagent's do not count.
Clients call this when they show the chat, and receive `chat_unread` with
`chat` and `unread` on `GET /runs/events` when it changes.

### `GET /sidebar/order` and `PUT /sidebar/order`

The user's sidebar order, shared by every client of this runtime: session names
and project keys, first to last. `GET` returns `{"chats": [], "projects": []}`
until one is saved. `PUT` replaces both lists and returns what it saved; `400`
unless both are arrays of non-empty strings.

```json
{"chats": ["release-checklist", "fix-login"], "projects": ["__workspace__", "/workspace/app"]}
```

Clients place names the lists don't include where they would be by default
(new sessions on top), and ignore names that no longer exist.

---

### Workspace file bytes and renaming

With `features.workspace_raw`, `GET /workspace/raw?path=<path in the workspace>`
returns a file's bytes: images with their type, anything else as
`application/octet-stream`, always as an attachment.

With `features.workspace_rename`, `POST /workspace/rename` with
`{ "path": "art/old.png", "name": "new.png" }` renames a file or folder in place
and returns its new `path`. It returns 409 when the name is taken.

Neither follows links nor leaves the workspace; a link is reported as missing.

## Messaging

### `POST /chat/:name`

Send a message and receive a streaming response.

**Request body**

```json
{
  "message":  "user input text",
  "agent":    "build",
  "agent_md": "---\nmodel: gpt-4o\n---\nYou are a planner."
}
```

| Field | Required | Description |
|-------|----------|-------------|
| `message` | yes | User message text |
| `agent` | no | Name of a `.nubols/agents/<name>.md` file. Applied on session creation only. |
| `agent_md` | no | Inline raw agent.md markdown. Applied on session creation only. |

`agent` and `agent_md` are ignored on subsequent requests to the same chat — use `PUT /chat/:name/agent` to change the agent after creation.

**Response** — `text/event-stream`

Each event is a JSON object on a `data:` line:

```
data: {"type":"thinking","content":"Let me consider the options…"}
data: {"type":"text","content":"I'll refactor by extracting…"}
data: {"type":"tool_call","name":"bash","args":{"cmd":"ls src/"}}
data: {"type":"tool_result","name":"bash","result":{"output":"auth.cc\n","exit_code":0}}
data: {"type":"text","content":"Here are the files."}
data: {"type":"status","status":"stopped"}
data: [DONE]
```

| Event type | Fields | Description |
|------------|--------|-------------|
| `text` | `content` | Streamed assistant text |
| `thinking` | `content` | Transient live reasoning. It is not stored in chat history or sent back to the provider. |
| `tool_call` | `name`, `args`, `created_at_ms` | Tool about to execute, and when it started |
| `tool_result` | `name`, `result` | Tool execution result |
| `status` | `status: "stopped"` | Turn stopped after the provider response drained |
| `[DONE]` | — | Turn complete (literal string, not JSON) |

### Live turn details

When `features.live_turn_events` is true, add `?detail=live` to
`POST /chat/:name`, `GET /chat/:name/stream` or `GET /chat/:name/events`.
Each reader chooses independently, even when replaying a turn started by a
different client. Omit the parameter for the existing stream. The same
active-turn and completed-tail replay limits apply.

For direct turns and for queued, notice and hook turns on the event bus,
live readers also receive these events in execution order.

| Event | Fields and meaning |
| --- | --- |
| `live_run_start` | `run_id` and `history_size` (message count before inference) |
| `request_start` | A provider request begins |
| `retry` | `attempt`, `total`, `error` |
| `tool_start` | `name` of a tool whose arguments are being prepared |
| `request_end` | `has_pending_tools` and the step's complete assistant `content`. Do not append this text to streamed deltas. A turn may have several requests. |
| `tool_output` | Tool `name`, call `id` and an incremental `content` string. For chunks containing invalid or incomplete UTF-8, `content_bytes` is an array of unsigned bytes in place of `content`. Join the chunks per call before decoding. |
| `error` | Displayable provider error in `content` in place of the ordinary Markdown error delta. Existing transport errors still use `message`. |
| `live_run_end` | Matching `run_id`, `status` (`done`, `cancelled` or `failed`), `error_code` and `error` |

A command that returns immediately or a request rejected before inference
has no live run. Direct turn streams still end with `[DONE]`. The event bus
remains open across turns. Background subagents retain their existing events.

---

## Shared local runtime

The local runtime terminals and Nubols Desktop share (`nubols --local-runtime`,
see [connections](connections.md#the-shared-local-runtime)) also serves:

- `POST /runtime/retire`: ends the runtime at once, for an updated app to start its
  own. `409` while a frontend or a turn uses it.
- `GET /runtime/attach`: a frontend's hold on the runtime. The runtime writes
  nothing on it and keeps it open; the frontend need not read it. The runtime
  ends a while after the last one closes, once nothing runs.
- `GET /connections` lists the saved SSH and HTTPS connections
  (`name`, `address`, `workspace`) and whether a Cloud session is saved.
  `POST /connections` saves one (409 when the name is taken by another);
  `DELETE /connections/:name` forgets it.
- `GET /connections/cloud` returns the saved Cloud session with its device
  token, or `{"cloud":null}`; `PUT` saves one (`origin`, `workspace_id`,
  `token`, `url`) and `DELETE` forgets it.

---

## Terminal frontend

With `features.terminal_frontend`, these routes serve a frontend that shows one
chat at a time and keeps its own screen. The Nubols TUI is one. Several can
follow one runtime at once (terminals sharing the local runtime), each naming
itself with a `client` of its choosing. Web clients normally need only the
routes above.

### `GET /frontend/events`

One SSE stream for everything besides the open chat's own events, for the
frontend named by `?client=`. A newer connection with the same `client`
replaces it; one without a `client` is the single frontend of old and follows
the runtime's open chat. It starts with `{"type":"runs","runs":[...]}` and then
sends:

| `type` | Meaning |
| --- | --- |
| `run_status` | As in `GET /runs/events` |
| `chat_event` | A hook or notice for the open `chat`; its `message` is the frontend's to run as a turn |
| `background_start`, `background_event`, `background_end` | Work in the background, by `id` |
| `chat_removed` | A chat was deleted |
| `diagnostic` | A message for the user |

While a frontend is connected, hooks for its open chat come here instead of
running in the background.

### The open chat

- `PUT /frontend/focus` `{"chat":"name","client":"id"}` names the chat that
  client shows, which is also the runtime's open chat; `""` closes it.
- `POST /frontend/chats/:name/open` opens a chat with its saved agent, or with
  the optional `agent` and `security_mode`. Returns the chat's header and
  `agent_found`.
- `GET /frontend/chats/:name` returns that header: title, model, effort,
  security mode, MCP servers, hooks and screen settings. `agent` is `saved`
  (default), `session` (the one in use) or `none`.
- `GET /frontend/chats/:name/history` returns every row, the
  `history_revision` and the compaction `summary`. It also reads unsaved chats.
- `GET /frontend/chats/:name/capabilities` lists the skills and MCP servers and
  the chat's choice.

### `POST /frontend/chats/:name/turns`

Starts a turn and streams it, with `"message"`, with the `"event"` of a
`chat_event`, or with neither to answer the history as it is. A saved chat
needs the `history_revision` the user saw: 409 `history_conflict` when it
changed. The first event is:

```json
{"type":"turn_started","chat":"Fix_the_build","run_id":"run_1","published":true,"title_pending":true}
```

`published` means an unsaved chat got this name. When `title_pending`, apply the
generated title later with `POST /chat/:name/title/apply` and the run's id. The
rest are the chat's live events, until `live_run_end`.

`POST /frontend/chats/:name/steer` `{"message":"..."}` hands a message to the
running turn. `DELETE` on the same path takes back those no turn took.

### Commands and input

- `POST /frontend/chats/:name/commands` `{"id":"...","message":"/cwd"}` runs a
  command and returns its `output` and `data` without adding rows to the chat.
  `run_agent` means `message` should start a turn. `"snapshot": true` reads the
  saved chat without waiting for a running turn. `DELETE /frontend/commands/:id`
  cancels it. `GET` on the first path lists the user's own commands.
- `GET` and `PUT /frontend/chats/:name/pending` keep what waits for the chat in
  `entries`: text, local commands and events. Nothing here starts a turn.
- `GET` and `POST /frontend/recall` keep the prompts typed before.
- `GET /frontend/banner` returns the user's own banner, if any.

### Models

- `GET /frontend/models?chat=name` asks every provider that is set up and
  returns `models`, default first, and `warnings`. For a nonempty list,
  `default_effort` and `current_effort` distinguish the global setting from
  the active chat. The row with `current` matches the effective chat model.
  `inherits_model` and `inherits_effort` indicate which chat settings follow
  changes to the default.
- `PUT /frontend/models/default` and `PUT /frontend/chats/:name/model` take
  `provider`, `url`, `model` and an optional `effort`. An empty model returns a
  chat to the default.
- `POST /frontend/models/prefetch` warms that list in the background.

## Agent management

### `PUT /chat/:name/agent`

Set or replace the agent configuration for a session. Creates the session if it doesn't exist. Takes effect on the next turn.

**Request body** — one of:

```json
{"agent": "reviewer"}
```

```json
{"agent_md": "---\nmodel: gpt-4o\npermission:\n  bash: deny\n---\nYou are a reviewer."}
```

**Response** — `{"ok": true}` or `400` with an error message.

---

## Webhooks

Webhook paths defined in `.nubols/hooks.json` are registered as `POST` routes on the same server.

```
POST /webhook/github    ← example path from hooks.json
POST /webhook/linear
```

The agent processes the payload, renders the hook's prompt template, and runs an agent turn in the owning session(s). Returns `200 OK` immediately; the turn runs asynchronously.
Webhook requests use the same bearer authentication as the rest of the API.

See [hooks.md](hooks.md) for configuration details.

---

## Subscription usage

`GET /usage?days=30` and the structured `/usage` command include
`subscriptions` with recorded totals by provider. Each entry includes
`requests`, `measuredRequests`, `missingUsageRequests`, `inputTokens`,
`outputTokens`, `cachedTokens` and `totalTokens`. The token counts sum only
requests with reported usage. Subscription usage is excluded from estimated
API spend. The dashboard's totals, sessions, models and days have it as
`planCostMicrousd`: what the plan's requests would cost at API list prices,
beside `estimatedCostMicrousd` for requests billed by the token.
These totals cover requests made through this Nubols runtime.
`planWindows` are the plans' own limits, which cover all use of the account:
each has `provider`, `id`, `resetsAt` (Unix seconds) and, when known,
`usedPercent` and `windowMinutes`. A `group` names the models a window covers
when a plan has several sets of limits. Providers report them while they answer;
`GET /usage/limits?refresh=1` also asks ChatGPT, OpenCode Go and Antigravity
now, at most once a minute each, and returns every known window in `windows`.
ChatGPT only answers the Codex CLI's sign-in, so it is asked when `~/.codex/auth.json`
holds one for the same account. `askable` lists the providers it can ask: those signed in, or with their CLI installed.
It can take several seconds; without `refresh` it answers at once.

## Cost sources

Each usage record's `price_estimate.cost_source` names where a priced amount
came from: `reported` (what the provider said it charged), `catalog` (a
models.dev list price), `configured` (`model_prices`) or `local` (a free local
model). `GET /usage` daily rows count them as `reported_cost_requests`,
`catalog_cost_requests`, `configured_cost_requests` and `local_requests`; the
dashboard's `completeness` object has `reportedCostRequests`,
`estimatedCostRequests` and `localRequests`. See
[usage pricing](config.md#usage-pricing-snapshots).

## Examples

### Start a conversation

```bash
curl -N -X POST http://localhost:7777/chat/main \
  -H "Authorization: Bearer $NUBOLS_HTTP_TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"message": "What files are in the src/ directory?"}' \
  | grep '^data:' | sed 's/^data: //'
```

### Start a session with an agent

```bash
curl -N -X POST http://localhost:7777/chat/review-session \
  -H "Authorization: Bearer $NUBOLS_HTTP_TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"message": "Review src/auth.cc", "agent": "reviewer"}'
```

### Change agent on an existing session

```bash
curl -X PUT http://localhost:7777/chat/review-session/agent \
  -H "Authorization: Bearer $NUBOLS_HTTP_TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"agent": "build"}'
```

### Get chat history

```bash
curl -H "Authorization: Bearer $NUBOLS_HTTP_TOKEN" \
  http://localhost:7777/chat/main | jq '.messages[] | {role, content}'
```

### Delete a chat

```bash
curl -X DELETE http://localhost:7777/chat/old-session \
  -H "Authorization: Bearer $NUBOLS_HTTP_TOKEN"
```
# Chat search

`GET /chats/search?q=redis&limit=20&offset=0` uses the same Runtime API
authentication and workspace boundary as `/chats`. Empty queries return recent
saved chats. Results include `name`, `display_name`, `project`, `cwd`,
`workspace_root`, `agent`, `snippet`, and `updated_at_ms`. The envelope contains
`chats`, matching `total`, unfiltered `total_chats`, `limit`, and `offset`.

Whitespace-separated terms are literal, case-insensitive (ASCII), and all must
match across title, project path, or user/assistant text. Title matches rank
above project matches, then transcript matches; each group sorts newest first.
Tools, system messages, and provider reasoning are excluded. Terminal/hidden
subagents and transient chats follow the existing registry visibility rules.
Limits are 1–100; offsets are nonnegative; queries are at most 512 UTF-8 bytes.
Invalid parameters return 400. The rebuildable memory index reads changed
transcripts only, checks metadata on each query, and evicts deleted files.
# Workspace attachments

`POST /files/upload?name=<encoded basename>&cwd=<project folder>` accepts raw file bytes with the
same Runtime API authentication as chat requests. Returns `{ "path": "<absolute
workspace path>", "size": <bytes> }`. Files are stored in
`<project folder>/attachments` with unique names and owner-only permissions.
The project folder defaults to the workspace root and must remain within it;
each directory component is opened without following symlinks.
Uploads never execute files. Filenames containing separators or control
characters, and symlinked upload directories, are rejected. Maximum 10 MiB
per request and 25 MiB retained attachment storage per attachment folder; remove old
files to reclaim space. `DELETE /files/attachment?path=<absolute path>` removes
an uploaded regular file in a workspace attachment folder, never arbitrary paths.
With `features.pasted_images`, `POST /files/pasted-image` takes raw PNG bytes (10
MiB at most) and returns 201 with the same `path` and `size`. It keeps the image in
the runtime's private state folder instead of the project.
`DELETE /files/pasted-image?path=<absolute path>` removes one that was not sent.
The chat client uploads on selection, deletes on removal, and appends
`Attached files:` followed by absolute paths to the user prompt.

Permission requests use zero-based choices: 0 = Yes, 1 = Yes and auto-accept
for this turn, 2 = No. Turn approval expires when the run ends and never
persists a safe-command rule. A refusal returns declined: true with
“What should Nubols do instead?” and ends the turn.

command_result preserves runtime command data. /usage returns format
usage with a daily snapshot; /config returns format config with effective
settings. These snapshots are also saved in command history for reload.

### Revision-checked configuration documents

`GET /configuration/documents/{kind}/{name}?chat={session}` returns the
writable document's `content`, `revision`, `exists`, and `source`. Supported
kinds are `agents`, `skills`, `rules`, and `commands`. The optional session
selects its working directory; otherwise the runtime workspace is used.
This reads the writable target, not an inherited definition. An absent target
returns empty content and revision `missing`, allowing an explicit new override.

For `rules`, `?folder=/absolute/project` selects that project's own
`.nubols/rules` instead, on this route and on `PUT`/`DELETE
/capabilities/rules/{name}`. The folder must exist; saving creates its
`.nubols/rules`. `GET /capabilities?folder=...` (repeatable) adds those
projects' rules to the catalog, with `scope` `project` and their `folder`.

`PUT` to the same URL accepts `{"content":"...", "expected_revision":"..."}`.
Capture the revision when opening the editor and retain it with the draft.
A save validates the definition, acquires a cross-process lock, rereads the
document, compares its revision, and replaces it atomically. It returns the
new revision. A stale revision returns **409**, an absent revision **428**,
and invalid content **400**; these failures leave the document unchanged.
Reload or reconcile conflicting changes before retrying. Never fetch a fresh
revision solely to bypass a conflict on an older draft.

Packaged skills update their `SKILL.md` while preserving sibling files.
Commands are saved as `.nubols/commands/<name>.md` prompt files and rules as `.nubols/rules/<name>.md`. Successful writes refresh the
runtime capability catalogue; agent edits also refresh loaded profiles.
Existing `PUT /agents/:name` and `PUT /capabilities/{skills|rules|commands}/:name`
delegate to the same service and also require `expected_revision` in their
existing request body. `DELETE /capabilities/agents/:name` deletes an agent's
file and changes the chats that used it to Default; the built-in Default and
Configurer are refused with 400. Agent and
text-capability deletes require the captured revision in the `If-Match` header. They return 409 when stale and 428 when absent.
The document read response includes parsed `agent` or `skill` fields where
applicable, derived from those same content bytes, so structured editors can
keep a coherent draft and revision. An absent target can be populated from an
inherited catalogue entry while retaining `missing` as its creation precondition.

Structured `GET /configuration/entries/{hooks|mcps}/:name` returns `value`,
`revision`, `exists`, `source`, and `shared_revision`. The revision covers the
specific entry and its effective writable-layer metadata. Saves through existing
`PUT /capabilities/hooks/:name` and `POST /mcps` require `expected_revision`;
deletes require `If-Match`. These routes delegate to the same runtime service.
The service locks the containing JSON document, rereads it, checks the entry's
revision, and preserves unrelated entries and omitted credentials/extension
fields. Invalid existing JSON is rejected rather than replaced with an empty
configuration. Successful changes refresh discovery and the MCP catalogue.
Hook sources retain the existing `reload_required` behavior.

The document-level Telegram token is shared between hooks. When explicitly
setting a nonempty `telegram_token`, also send the `expected_shared_revision`
captured at editor opening. This prevents a new hook from bypassing conflicts on
the shared token. Empty/omitted token fields retain the existing token.

Deploy the matching frontend package with this API change; older clients do not
supply preconditions and their text-document saves will be rejected with 428.

Agent `EditFile` changes to configuration definitions use the same runtime
persistence service. It validates the resulting document and compares the exact
before-content under the same lock used by HTTP editing. A concurrent change
produces a tool conflict without replacing the newer content. Ordinary file
edits also lock their full read/match/replace operation, preserving disjoint
changes from other file-tool writers.

## Forking and editing

`GET /chat/:name` returns `history_revision` and durable
`history_start_index`/`history_end_index` on each projected message. Tool records
folded into an assistant message are included in its end index.

`POST /chat/:name/fork` accepts `{ "through_message": <history_end_index>,
"history_revision": "<revision>" }` and returns HTTP 201 with `{ "chat":
"<new session name>", "source": "<original>" }`. It copies session settings,
recovery state and nested session files while trimming the conversation to the
chosen reply. With `features.chat_navigation`, `"through_message": "latest"`
waits for the running turn and forks through the latest reply; it returns 400
when there is none yet. Concurrent changes return 409. The source project and chat remain
unchanged; the fork receives an independent provider-routing identity.

To edit the latest user turn, send the normal streaming `POST /chat/:name` with
`message` containing the replacement and `replace_last_user` containing the exact
original user message (including its attachment footer).
The request also requires `replace_last_user_index`,
`replace_last_user_created_at_ms`, and `replace_last_user_request_id` from that
saved user message (`null` for missing legacy timestamp/request identity). These
preconditions distinguish concurrent, identical user messages. A
`user_accepted` SSE event confirms the saved index, timestamp and request identity;
clients must await it before transferring draft attachment ownership.

The runtime cancels and
waits for any active work, then checks the latest persisted turn under the chat
lock. It removes the latest user message and subsequent assistant work only if
there has been no tool call. A changed original or any tool activity rejects the
edit without modifying history or executing the replacement. Billing/request
records remain intact. This editing operation is HTTP-only.

`POST /chat/:name/images` accepts `{ "content": "<exact saved user message>" }`
and returns `{ "images": [{ "label": "[Image 1]", "url": "data:image/..." }] }`.
Only images referenced by a saved user message are exposed; a caller cannot use
this endpoint to read arbitrary file paths. Normal Runtime API authentication
applies to all of these routes.


### ChatGPT plan sign-in

The local runtime's `GET /auth/chatgpt` returns `authenticated`. Send
`POST /auth/chatgpt` to start a loopback browser sign-in and receive a
`flow_id` and `authorization_url`. Open the URL from a browser on the
runtime's machine. Poll `GET /auth/chatgpt/:flow_id` for `pending`,
`complete`, `error`, or `expired`. Use `DELETE /auth/chatgpt/:flow_id` to
cancel. The runtime stores the resulting OAuth credentials locally.


### Local Claude Code

`GET /auth/claude` reports `authenticated` and a setup status. The local
runtime checks the installed Claude Code CLI. Claude Code owns the login and
credentials. When connected, `GET /models` lists the models the CLI resolves its picker
aliases to, labelled with their versions, such as `Claude Haiku 5.5`. The
runtime reuses a successful sign-in check for 30 seconds and the discovered
model list for 5 minutes. OpenCode and ChatGPT account catalogs are also reused
for 5 minutes per credential.
If the CLI reports plan windows during a turn, `GET /usage` includes them in
`claudeUsageWindows` with reset timestamps in Unix seconds. A window omits
`usedPercent` when the CLI supplies only its reset time.


### OpenRouter and Ollama

`GET`, `POST` and `DELETE /auth/openrouter` work like the Firecrawl routes below:
`authenticated` means a saved or environment key is available, `stored` that one
was saved through the runtime, and the key is never returned. `GET /auth/ollama`
returns `available`, `base_url` and the number of `models` the server lists, plus
`error` when it answered but could not list models. A server that is not running
is `available: false` without an error. `GET /models` includes both providers'
models and marks Ollama configured while it serves models.

### Added providers

Providers the user added: a local or custom server, Azure OpenAI, Vertex AI,
Amazon Bedrock, or an OpenAI or Anthropic key.

| Route | Purpose |
| --- | --- |
| `GET /providers` | Returns `providers` and `types`. Each type lists its form `fields` (`id`, `label`, `kind`, `placeholder`, `required`, and `options` or `when`), so clients need no list of their own. |
| `POST /providers` | Adds one: `type`, optional `name`, its fields, and `api_key`. Returns 201 with the provider and its `id`. |
| `PUT /providers/:id` | Changes the fields sent. Without `api_key` the saved key stays; `""` removes it. |
| `DELETE /providers/:id` | Removes the provider and its key; returns 204. |
| `POST /providers/test` | Takes the same body without saving it; `id` uses a saved provider's fields and key. Lists the models and sends one short request. Returns `ok` with `model`, `models` and `milliseconds`, or `ok: false` with `error`. |

Keys are never returned; `has_key` says whether one is saved. Changing the address
of a provider with a saved key needs `api_key` again. An invalid field returns 400
with a message to show. `GET /models` lists the models as `<id>/<model>` and the
provider with its `type`.

### Firecrawl web tools

The OpenCode Go, OpenRouter and Firecrawl `GET` routes also return `source`, which
says where the key in use comes from. It is absent when there is none.

`GET /auth/firecrawl` returns `authenticated` (a stored or environment key is
available) and `stored` (a key was saved through the runtime). `POST
/auth/firecrawl` with `{ "api_key": "fc-..." }` stores the key beneath the
runtime's protected credential directory; `DELETE /auth/firecrawl` removes it
and returns 204. Responses never include the key. The TUI equivalent is
`/auth firecrawl`.
