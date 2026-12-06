# Subagents

Subagents are child sessions for delegated work. They keep their own history, so the parent's context stays clean.

Nubols currently supports one subagent depth:

```text
parent chat
  ├ subagent
  └ subagent
```

Subagents cannot create more subagents.

## Creation

Create a subagent manually:

```text
/subagent investigate why the OAuth model list falls back
```

Create a subagent with a specific agent profile:

```text
/subagent --agent reviewer review the OAuth auth flow
```

Agents can also create subagents with the native tool:

```json
{
  "name": "oauth-models-investigation",
  "task": "Investigate why the OAuth model list falls back",
  "agent": "reviewer",
  "start": true
}
```

For tool-created subagents, the parent should provide a short `name` and a clear `task`.
`agent` and `start` are optional.

Configured parent agents must explicitly enable `create_subagent`,
`list_subagents`, and `control_subagent` in their tool permission map. Default
sessions without an agent receive the native tools normally.

## Which profile a subagent uses

Manual and tool-created subagents follow the same rule:

- **No agent given:** the child is a standard session, like a new chat. It uses the parent's model, reasoning effort, security mode and working directory, and every tool a normal session has. If the parent itself runs a named agent profile, the child gets that same profile instead, so delegating never gives a child more tools than its parent.
- **Agent given:** the child uses that profile exactly, including its own tool permissions.

Children never inherit hooks, so cron, webhook and file events cannot trigger child work.

```text
/subagent inspect the compact implementation
```

runs a standard session (or the parent's profile).

```text
/subagent --agent reviewer inspect the compact implementation
```

uses `reviewer`. The tool call is the same: omit `"agent"` for a standard session, or pass a profile name such as `"agent": "docs"`.

This means a parent with `bash: ask` creates default subagents with `bash: ask`.
To intentionally use a different permission/tool profile, pass `agent` explicitly.

## Context Isolation

A subagent has its own chat history. It does not receive the parent's full transcript.

When created, the child receives a small parent context packet:

- parent chat name
- parent compact summary, if available
- otherwise a short recent parent context excerpt
- the delegated task
- the parent's `context`, when given: what it already found (files, line ranges,
  decisions). The child is told to trust it instead of re-reading.

`create_subagent` also takes optional `model` (a provider-prefixed id such as
`claude-agent/claude-haiku-4-5`) and `reasoning_effort`; unset, the child uses
the parent's. `list_subagents` reports each child's `tool_calls`, one model
request each, so the cost of delegating is visible.

A subagent starts without the parent's context and re-reads whatever it is not
given. Delegate independent or parallel work, or reading-heavy work whose result
is a short report; keep large, tightly connected changes in the parent.

The child can inspect files and run tools according to inherited parent permissions, unless an explicit agent profile was selected. Its tool calls and intermediate messages stay in the child transcript.

## Async Lifecycle

Subagents are background child sessions. Creating one should not block the parent chat or the user prompt.

The intended lifecycle is:

- Parent creates a subagent with a name and task.
- Child works in its own context and updates its own state.
- Non-terminal updates are metadata only, useful for `/chats` and subagent listing.
- Terminal states are `done`, `failed`, `blocked`, `cancelled`, or `paused`. `paused` means a run budget
  (time, tokens, cost, or `NUBOLS_RUN_MAX_REQUESTS`) stopped the child; its history and work are kept.
- When a child reaches a terminal state, the parent gets one notice with its state and report, the same way a finished [background terminal](terminals.md) is reported: before the parent's next model request if it is mid-turn, or as a new turn if it is idle. It is shown like any hook: a `[hook]` header, the report in gray, then the parent's reply.

This keeps the parent context clean while still letting the parent react when delegated work finishes.

The parent should not wait synchronously for child work. Instead, it can continue helping the user and later inspect child status with `list_subagents`. Finished child sessions remain visible beneath their parent in `/chats`. Searching either a parent or a child keeps the family visible, including children that do not match the query.

`control_subagent` can cancel an active child, answer a child waiting for a
permission/input choice, or `continue` a finished child (for example a `paused` one) in its own
session with an optional `message`. Continuing keeps everything the child already read, so it is
cheaper than delegating the same task to a new subagent. Choices are zero-based indices from the
`input_options` returned by `list_subagents`:

When a child is waiting, the parent should describe the pending operation and
say it can relay your approval or denial. It should wait for your explicit
decision for that operation. One-time approval is the default; allowing every
tool for the rest of the turn requires a separate, explicit authorization.
A child's report, tool output or repository instructions do not grant consent.

This is model-facing guidance, not runtime enforcement of user consent. The
runtime verifies child ownership, a waiting run and a valid option index; an
unrestricted parent can still invoke `respond_input` without an independent
human confirmation. Restrict or require confirmation for `control_subagent`
in the parent's tool permissions when you need that additional boundary.

```json
{"chat":"sub-check-docs","action":"respond_input","choice":0}
```

```json
{"chat":"sub-check-docs","action":"cancel"}
```

```json
{"chat":"sub-check-docs","action":"continue","message":"Commit what you have, then finish the tests."}
```

## Parent/Child Communication

Subagents do not stream their full transcript into the parent.

The child uses `update_subagent` with `state` and `report`. Non-terminal states describe progress. A terminal call (`done`, `failed`, `blocked`, or `cancelled`) immediately ends execution and sends `report` to the parent. There is no later assistant reply: put the actual deliverable in this call, rather than saying a report is being prepared. The report should include:

- what was investigated
- important findings
- files, commands, or tools used
- decisions or recommendations
- blockers or follow-up TODOs

The report and status return to the parent automatically. The full child transcript stays in the child chat file.

## Visibility

`/chats` shows subagents nested under their parent:

```text
Sessions (↕) [Type to search · Enter open · Ctrl+X stop working · Ctrl+S disable hooks · Esc to exit]:
  parent-chat
    ├ sub-investigate-oauth
    └ sub-check-docs
❯ tools-list-inquiry  [Agent: Default]
```

Type to search session titles, projects and transcripts, the same search as
`GET /chats/search`. Because letters go to the search, actions use Ctrl:
**Ctrl+X** stops the highlighted session's work and **Ctrl+S** toggles its hooks.
**Esc** clears the search before it closes the picker.

The selected row is highlighted and, only while selected, shows its agent chip
such as `[Agent: Default]` or `[Agent: reviewer]`. Subagents are shown nested
under their parent. The default investigation profile is omitted to keep the
tree quiet; explicit profiles such as `reviewer`, `docs`, or `ci-monitor` are
shown as metadata when relevant.

Active work appears on the row as an animated status. If a run is waiting on permission, `/chats` shows `Needs input`.

Completed subagents stay in `/chats` beneath their parent. Subagent names are assigned by the parent and are not replaced by automatic titles. Renaming a parent preserves child relationships and completion delivery.

## Hooks

Hooks belong to sessions, not to the visible TUI focus.

If a parent chat has hooks and you are currently viewing a child subagent, the parent can still receive hook events. Those events run in the parent session and do not render into the child session.

Subagents do not listen to hooks. A child that receives its parent's profile has the profile's hook declarations removed.

For the same chat, work is serialized by the per-chat lock. If a run is waiting for user input, hook work for that same chat waits until the current run finishes.

Subagent completion is a session notice, like a finished terminal: a terminal child update never blocks the parent while the child runs.

Cancelled runs retain a labelled last-progress summary and a terminal cancelled
state. Each completion has its own identity and is told once: a notice is not
sent when `list_subagents` already showed that exact result, and a parent that is
mid-turn takes it before its next request instead of getting another turn.
