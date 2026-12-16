# Terminal UI components

The TUI keeps an append-only transcript with an editable `>` composer. Rendering
belongs to the terminal thread; provider execution and checkpoints run in the
runtime, a process of its own.

| Component | Callers | Shared implementation |
| --- | --- | --- |
| Single choice | `/models`, reasoning effort, security mode, shell confirmations, background-run approvals | `selector.cc`: viewport renderer and key decoder |
| Multiple choice | `/skills`, `/mcps` | Same viewport renderer, checkbox state adapter |
| Live list | `/chats`, session tree, run status and hook controls | Same viewport renderer, live data and session actions |
| Composer | Idle input and input during runs | Linenoise: history, completion, paste, editor and draft handling |
| Response/reasoning | Live responses and resumed transcript | `StreamMarkdown`, with live presentation pacing |
| Tool results | Live completion and resumed tool history | Transcript preview and diff formatting |
| Active approval | A run waiting for permission | Shared choice picker after two seconds without typing; draft restored afterward |

`/help` lists built-in commands in task order; `/commands` lists user commands.
`/fork` creates and switches to a new chat in the same project, through the latest
assistant reply. The new name/display title ends in `fork` (with a number on
collision). Session settings, recovery files and nested session assets are copied;
the source chat remains unchanged. Earlier reply selection is available through
HTTP message actions; the TUI deliberately uses only the latest assistant reply.
`/agent` without arguments shows the current agent; `/agents` lists available agents.
`/cwd` points to `!pwd` for the working directory and shows the transcript and
session settings paths. `/auth chatgpt` uses OAuth; `/auth opencode` prompts for a
masked API key without adding it to input history.

## Streaming

Before these refinements, answer text rendered by provider chunk. Older complete
reasoning headings were animated in up to 16 frames, 8 ms apart; answer text did
not have that pacing. The thinking spinner indicated waiting for the provider.
It did not buffer responses. Markdown headings and fenced code also buffered complete lines; those
renderers now expose partial text, retaining only possible closing fences.

The live presentation queue now reveals UTF-8 characters at an adaptive rate.
The rate rises with the undisplayed character count and falls near the tail.
Responses and reasoning share the pacing mechanism. Text, request completion,
and tool presentation stay in order. Controls remain available during catch-up;
cancellation drains received text immediately. The producer never waits for
animation, and persistence retains the complete received response.

The thinking indicator yields when presentation begins, including reasoning.
Composer/transcript redraws use synchronized terminal frames. Streaming tests
check both an unfinished network response and a large chunk that has already
arrived, plus draft preservation and terminal wrapping.

## Picker consolidation

Previously, ordinary and checkbox pickers rendered every option; only `/chats`
had a bounded viewport. The three modes now use one renderer with terminal-height
budgets, width truncation, selected-row visibility, and `↑/↓ N more` indicators.
Model selection, reasoning, security, skills, MCPs and shell confirmations inherit
this behavior without individual menu rewrites. Multiline prompts remain bounded,
and embedded control characters in labels cannot create extra widget rows.

Other inconsistencies corrected during the review:

- Picker escape/arrow parsing had three implementations; it now shares one decoder.
- Picker raw-mode transitions flushed pending input; they now preserve it.
- A pasted block could lose its paste state if a run ended immediately after the
  opening marker; paste state now transfers even when the draft is still empty.
- Live lists repainted every refresh even when unchanged; they now redraw only
  after selection, data or terminal dimensions change.
- Checkbox cancellation applied edits; Enter now applies changes, while Escape
  and Ctrl+C preserve the original selections.
- Picker width calculations counted codepoints instead of display columns;
  clipping now uses the line editor's Unicode width calculation.
- An unused live-list callback left over from asynchronous title generation was
  removed.

## Differences retained deliberately

A composer is a text editor, while a picker navigates rows; their keyboard behavior
and terminal guards have different jobs. Non-TTY numbered prompts remain a fallback.
Live session lists retain their metadata and run/hook shortcuts; ordinary choices
retain their selection summaries and checkbox lists retain Space-to-toggle.

Active approvals suspend the composer and use the shared picker. Queued follow-ups
use bounded Unicode previews above the composer. Ctrl+S hands the first queued message to the running
turn and echoes it at once, after revealing any paced text already received; the `steered` event that
follows does not echo it again. Both queued and steered messages echo in the transcript using the user color.
Previous physical row counts are retained for erasure when dimensions change. Runtime
permission prompts contain plain text; the TUI adds presentation, rather than
putting ANSI formatting back into the engine. Edit approvals use the same colored diff as completed edits; after approval,
completion acknowledges the change without repeating the preview.

Live tools print one compact header, followed by their result. Bash output streams
as plain gray text with chunk boundaries preserved; completion adds the exit
status and full-log path without repeating the output. Saved transcripts render
complete tool blocks. File lists use relative paths, directory markers, and an
explicit overflow count; searches show path, line, and matched text. Other
structured results use bounded readable summaries.

Approval context is printed once as `Allow <tool>?`, with the directory and full
command below a compact Bash header. The shared numbered picker colors the whole
selected row blue and adds no repeated title or selection summary. The two-second
idle gate prevents an Enter intended for the composer from accepting a tool.

Possible closing Markdown fences remain buffered until they can be identified;
ordinary headings and code content reveal progressively.

Model discovery in `/models` also runs synchronously before the picker opens.
Cold catalog lookups can therefore pause input; caching or cancellable discovery
would be a useful follow-up separate from list rendering.

## Resize regression

Active turns use an alternate screen with explicit row positions and autowrap
turned off. A styled logical document owns the content; resizing redraws its
viewport without rewriting native scrollback. Finished output is appended once
to normal terminal history.

A bounded recorder follows normal terminal output and editor redraws, including
errors and command results. Entering the live view preserves those displayed
rows rather than rebuilding them solely from saved chat messages. The transcript
starts at the native viewport origin, using a bounded cursor-position query to
account for terminal resizing. Bytes typed during the query are retained. The
transcript keeps its position when there is room; it moves only as needed to make room for
the footer and new output. Capture pauses during live frames to avoid recording
temporary redraws or committing an answer twice. HTTP mode does not allocate
this recorder. Switching buffers and committing the completed answer use
synchronized drawing so supported terminals do not show an intermediate empty
screen.

The mouse wheel and Page Up/Page Down scroll the conversation during a turn.
Scrolling up expands the saved transcript once, including full user messages,
and holds the top visible row while new output arrives. Reaching the bottom
resumes following the stream. The active composer stays editable at the bottom. Idle input is unpinned and
follows the latest result, including multiline drafts. Static
history layout is cached by width; frames only copy visible history rows.

Mouse reporting is disabled between turns, in external editors, and while an
approval picker owns focus. Pickers consume any in-flight mouse reports so their
coordinates cannot become numbered choices. Shift usually allows native text
selection in terminals that capture clicks for mouse reporting. No scrollbar or
position indicator is added to the TUI; the native scrollbar returns with normal
terminal history between turns.

The optional `tests/tui_resize_test.py` runs a real PTY against xterm's headless
terminal, including shrink/widen cycles, a long paragraph, Unicode and a multiline
draft. Supply Node.js or Bun and an installed `@xterm/headless` entry point:

```sh
python3 tests/tui_resize_test.py ./nubols --runtime node \
  --xterm /path/to/node_modules/@xterm/headless/lib-headless/xterm-headless.js
```

These JS dependencies are only for this additional regression test; the runtime
and standard `make test` remain independent of them.

## Queued input and stopping

Ctrl+S hands the first queued text message to the running turn; it never
cancels the run. The turn takes it before its next model request (or instead of
ending), echoes it in the user color, and keeps streaming below it. If the turn
ends without taking it, it returns to the front of the queue and runs next as
a plain message. Ctrl+Y undoes the most recent queue
action: it restores the last queued message to an empty composer and persists
the remaining queue in its original order. It never sends a request or cancels
the active run. With a nonempty draft, a gray hint appears beside that draft for
three seconds or until the next key; the draft and queue stay unchanged. With
an empty queue it does nothing. Multiline text is restored intact.

Cancellation commits the partial answer, immediately followed by the gray
`[Stopped - partial response saved]` marker. The composer is restored afterward,
with one blank row separating the marker from the next user prompt. Queued
turns use the same boundary; no temporary prompt enters scrollback.

Session metadata uses aligned gray labels and white values in `/context`,
`/agents`, `/cwd`, and subagent summaries. Fields wrap between values on narrow
terminals. Effort and security pickers share the model picker's white titles,
blue selection, gray descriptions, and orange current-state tags.

Queued input follows the idle input rules: `/` dispatches a local command, `!`
runs a shell shortcut, and other text goes to the agent. Ctrl+S never steers
with `/` or `!` input; it runs after the turn.
`/cwd` displays the resolved session directory and its saved file paths.
Transient provider failures show a retry attempt indicator in place of Thinking.

## Continue a project session

`nubols --continue` and `/chats` share one searchable picker (`pick_chat` in
`src/tui/commands.cc`). `--continue` lists saved chats ordered by most recently
saved activity; `/chats` also lists unsaved and live sessions. The project is the
nearest `.git` entry (including worktree files) or `.nubols` directory above the
workspace; without a marker it uses the launch workspace. `--continue` starts on
chats whose cwd is beneath that project and `/chats` on all chats; Ctrl+Q toggles
**All chats / This project**, including when the project list is empty. Typing
filters with the same search as `GET /chats/search`, so letters never trigger
actions: Ctrl+X stops work and Ctrl+S toggles hooks. Enter opens a chat; Escape
clears the search, then starts a new chat (`--continue`) or closes (`/chats`). `--resume` has been replaced by `--continue`.

New sessions store absolute `cwd`, `project_root`, and `workspace_root` in their
`.session` document. Legacy relative paths with a recorded workspace root are
resolved against that root. Older sessions without enough directory information
remain untouched and appear in All chats as `directory unknown`; opening one
explicitly reports the current workspace fallback and records its identity.
Chats with a known but missing directory are labeled `directory missing` and
cannot be continued until the directory is restored. No files are deleted.
