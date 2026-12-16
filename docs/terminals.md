# Terminals and long commands

The agent has two tools for running programs:

- `bash` runs one command and waits for it. Each call is a fresh
  non-interactive shell; nothing can be typed into it.
- `terminal` opens terminals that keep running: a REPL or tool shell
  (`python`, `gdb`, `fm_shell`, `dc_shell`, `vivado -mode tcl`), a shell whose
  directory and environment carry over, a server. You can take any of them over.

## Long commands do not block or get killed

A `bash` command waits up to its time limit: 2 minutes by default. The model
can raise it per command, up to 30 minutes. If the command is still running
then, it is **not stopped**. It moves to a background terminal, named `bash-1`,
`bash-2`… within the chat, and the agent gets the output so far and the
terminal's name. The agent can also start a
command there at once (`background: true`), for servers and watchers.

Commands run this way cannot read your keyboard: their input is empty, and one
that needs a terminal to ask something (a `sudo` password) fails at once. The
agent uses an [interactive terminal](#interactive-programs) for those.

When a background terminal finishes, the agent is told once, with the exit
code and last lines. Subagents report their completion the same way.

| When it finishes | What happens |
| --- | --- |
| The agent is still working in that turn | A notice is added before its next model request; no new turn starts. |
| The agent's turn has ended | A new turn starts, so it can react (read the failures, rerun). |
| The agent already saw it end (`terminal read`, `close`) | Nothing more. A read that stops on an `until` match or quiet output waits up to 300 ms for the command to exit, so a last line printed just before the exit still counts. |

The agent does not wait for a moved command: it tells you what is running and
ends its turn, or keeps working, and the notice brings it back with the
result. The chat stays free in the meantime. The agent also keeps the default
time limit rather than raising it just to wait. A notice is shown like any hook: a
`[hook]` header with its headline, what it told the agent in gray, then the
agent's reply.

Batch jobs (`nubols --batch`) wait for the terminals they started before exiting.

## Interactive programs

`terminal start` runs a program in a real terminal (a PTY), with your login
and `.bashrc` environment, as in your own terminal. Modules, `nvm` and EDA
setup scripts therefore apply. `send` types a line and waits for the reply:
until the program's prompt matches `until`, the output pauses, or the program
exits. `read` shows output the agent has not seen yet.

When the program ends, the terminal stays open as a shell, so you or the agent
can keep using it. Typing into that shell asks for approval like `bash`; only
the program approved at start takes input without asking.

Output reaches the agent as plain text: colour codes are removed, and redrawn
lines (progress bars) keep their last version. Full-screen programs such as
`vim` or `top` are not readable by the agent; it uses their batch options.

Approval works like `bash`. Starting a terminal asks, unless `terminal` (or,
if unset, `bash`) is allowed for the session, or the session is in full mode.
Typing into a plain shell asks too. Input to a program you approved at start
does not ask again.

At most 6 terminals run per chat. They stop when the chat is deleted or Nubols
exits; they are not saved. A finished terminal stays in `/terminal` for five
minutes after it exits; its full output stays in its log.

## Take over a terminal

In the TUI:

| Command | Does |
| --- | --- |
| `/terminal` | Lists the chat's terminals |
| `/terminal <name>` | Gives your screen and keyboard to that terminal; **Esc, Esc** returns (tap Escape twice quickly; Ctrl-Q and Ctrl-] remain aliases) |
| `/terminal <name> new [command]` | Opens a terminal running `command` (a shell by default) in the session directory and takes it over |
| `/terminal <name> kill` | Stops it |

When the agent opens a terminal or moves a command to one, it tells you the
`/terminal <name>` to take it over.

Terminals you open are shared too: the agent can list, read and type into
them. Stopping one or ending one you opened does not send the agent a notice;
it sees the exit the next time it reads or lists terminals.

It works during a turn too, for example while the agent waits on that
terminal. What you type appears in the terminal's output, so the agent sees it.
Commands moved from `bash` are read-only: you can watch them, and Ctrl-C stops
them. Scrolling never leaves the view; once a terminal has exited, any other
key returns.

## Output and logs

Long output keeps its first 4 KiB and last 12 KiB, and the full cleaned text
is kept in `<nubols-dir>/logs/commands/` (owner-only). Logs are deleted with
the chat that refers to them, and swept after 30 days. `NUBOLS_COMMAND_LOGS=0`
turns them off.

The mouse wheel browses bounded recent output without sending shell-history keys.
Scroll back down or type to return to the live terminal. Arrow keys still reach
the shell. A single Escape is forwarded after the short double-Escape window.

`/terminals` is an alias for `/terminal` and accepts the same arguments.
