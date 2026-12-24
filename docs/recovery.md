# Reliability and recovery

Nubols checkpoints conversations and completed tool results. Tasks are not filesystem transactions: an edit or external request can finish before a later failure.

## Stop a turn

Use Ctrl+C in the terminal. Batch handles SIGINT and SIGTERM and reports cancellation with exit code 130. HTTP clients use the runtime cancellation operations.

Received partial output remains in history, marked as stopped. Closing the
terminal mid-reply does the same: Nubols saves the streamed text and exits. Bash cancellation terminates owned command work; it cannot undo completed commands or reverse remote effects.

## Continue after failure

1. Reopen the conversation with `nubols --continue` or `/chats`.
2. Inspect the last completed tools and current files.
3. State what remains and ask Nubols to verify before repeating effects.

Provider disconnects, budgets and permission failures have different causes. Read the diagnostic rather than repeatedly submitting the same request. Crashes do not automatically resume interrupted tools.

## Limits and context

Budgets bound provider requests, elapsed time, repeated tool results and optionally tokens. A limit stops work with a recoverable failure; continuing starts another turn. See [run budgets](config.md#run-budgets).

Compaction retains a recent tail and summarizes older context. Failure keeps the previous summary. If a request still cannot fit, it fails instead of intentionally sending oversized context.

## Concurrent edits

Independent processes lock shared read-modify-write operations and atomically replace files. Turns for the same chat are serialized. Different chats can still change the same project files; this does not provide semantic merge or prevent conflicting tasks.

HTTP editors use revisions: stale saves return 409 Conflict; missing preconditions return 428. Keep the draft, reload the latest source and reconcile rather than blindly retrying.

## Backups and supervision

Back up the persistent Nubols directory and project files. Saved chat history is not a filesystem backup. Cloud compute replacement preserves the persistent home; explicit workspace deletion is destructive.

SIGKILL, machine loss and abrupt ownership-helper loss bypass normal cleanup.
Nubols saves your message when a turn starts, each completed tool result as it
finishes, and the reply while it streams: its first text at once, then at most
every 3 seconds, marked as stopped. After a SIGKILL or power loss you lose at
most the last few seconds of streamed text. New messages are added at the end of
the chat's file, so a save that is cut short never damages earlier ones; the
next time the chat is used, the unfinished end is dropped. In particular, MCP cleanup under every possible abrupt kill requires external job or container supervision.

Contributor fault tests and measured soak limits remain in the repository's `docs/reliability.md`. These bounded fixture results are not universal production memory or uptime guarantees.
