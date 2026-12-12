# Runtime services and presentation adapters

TUI, HTTP, and hook sources call neutral runtime services. Runtime services own
execution lifecycle and return data or publish structured events. Providers,
tools, configuration, and session storage do not import presentation adapters.
Terminal formatting belongs in TUI; SSE encoding belongs in HTTP. Application
entry points compose adapters, services, and shutdown behavior.

## Ownership

| Concern | Owner | Adapter seam |
| --- | --- | --- |
| Context limits, measurement and ledger facts | agent/context + snapshots | TUI context_view / HTTP serialization |
| Command discovery and precedence | config/ext_commands | neutral runtime catalog |
| Script execution and session commands | runtime/execution/command_executor + configuration/commands | caller renders and decides input injection |
| Immutable replay, readers and retention | runtime/EventChannel, owned by SessionManager | HTTP sse_encoder / TUI observers |
| Turn registration, request setup, locks, checkpoints and completion | runtime/RunService | TUI input loop and HTTP transport remain local |
| Hook source configuration | config/hooks | local sources / HTTP webhook adapter |
| Routing and source delivery | hooks | runtime turns and neutral diagnostics |
| Queued ordering, transient aliases and retirement | runtime/execution/hook_order | no rendering or source imports |
| Background child execution and report generation | runtime/execution/subagent_service | returned report / neutral background observer |
| Suppression, deferred transcripts and terminal output | tui/background_view + transcript | injected at host startup |
| Task, skill, MCP and authentication diagnostics | neutral diagnostic publisher | host installs renderer before discovery |

## Dependency checks

`make architecture-test` checks imports, direct adapter calls to `run_turn`, core
terminal output and escape sequences. It also enforces core layering, lowest
first:

1. `util`, `platform`
2. `security`, runtime leaves (`paths`, `runtime_info`, `input_images`) and
   runtime primitives (`run_context`, `run_registry`, `event_channel`, ...)
3. `session`
4. `auth`, `config`, `runtime/usage`
5. `remote`
6. `tools`
7. `agent`
8. `runtime/configuration`, `runtime/execution`
9. `hooks`

A file may include only its own or lower layers. Primitives are listed in
`tests/architecture_boundaries.py` and must stay leaves.
`tests/architecture_debt.json` tracks existing inversions so the list can only
shrink. It must not become a permanent exception list: fix one, then delete its
line; never add one. The Codex OAuth loopback callback
listener is a transport exception, not a Runtime API adapter.

The TUI is moving to the Runtime API. The checker records each existing direct
import of core, server, sandbox and transport headers from `src/tui` and
`include/tui`. Use the client for new runtime interactions and remove the
matching dependency entries as each area moves. The checker rejects both new
imports and stale entries.

Keep provider/callback injection seams and validate behavior with `make test`.
Compare performance using identical workload settings, compiler flags and
settling intervals; see [profiling](../../profiling/README.md).
