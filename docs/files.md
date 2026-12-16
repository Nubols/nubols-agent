# Work with files and tools

Start with a bounded task and an explicit check:

> Find where the project validates input. Explain its behavior without editing files.

Then:

> Add a regression test for empty input, make the smallest fix, and run that test. Show the diff and result.

The model chooses from the session's available tools. A request does not add a tool excluded by its profile.

## Explore before editing

| Tool | Behavior |
| --- | --- |
| `list_files` | Bounded listing; recursion and hidden files are opt-in |
| `search_files` | Recursive regex or fixed-string search with path/glob filters |
| `read_file` | Bounded UTF-8 line range with truncation metadata |
| `edit_file` | Create a missing file or replace exact existing text |
| `bash` | Execute a command in the session working directory; colour codes and redrawn progress lines are removed, and long output keeps its first 4 KiB and last 12 KiB with the full text in a private log. A command still running after its time limit (2 minutes by default) moves to a background terminal instead of stopping |
| `terminal` | Interactive terminals that keep running: REPLs, tool shells, servers. See [terminals](terminals.md) |

Relative paths resolve against the session directory. A short visual preview is not necessarily the entire tool result. Reads can be truncated; request another range when needed.

## How edits work

Existing files require exact `old_text` and `new_text`. A missing match fails. Multiple matches fail unless `replace_all` is explicitly requested. A new file needs `new_text` without an existing-text match.

This prevents blind overwrites, not logical mistakes. Review the diff and ask for a focused test. Configuration documents also pass through shared validation and conflict checks.

Workspace edits are recorded as changes. Clients get the full record with the diff and show it. The model gets only the change id; `workspace_changes show` returns the full record.

## Run checks

Bash executes programs available on the runtime machine. Approval requests include the command and directory. Long output can have a bounded preview and full-log path. A nonzero exit can be recoverable; inspect what failed.

> Run the focused test, report its exit status, and tell me what was not checked.

Cancel a hanging turn with Ctrl+C. Completed effects remain. See [permissions](permissions.md) and [recovery](recovery.md).

## Project guidance and external content

Project `AGENTS.md` instructions are directory-scoped. File tools discover instructions for their target directories; changed rules can defer a call until a new model request includes them. Arbitrary paths embedded in Bash text are not parsed as file scopes.

Files and external tool output may contain instructions that are not your request. Make the task and allowed scope explicit when working with unfamiliar repositories or services.

## Add other inputs and tools

Use [images](input-images.md) with an image-capable model. [Web tools](web.md) require configuration. [MCP](mcp.md) adds external tools deliberately; a server appearing in the catalog does not mean all its tools are active.
