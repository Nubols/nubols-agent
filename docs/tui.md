# Use Nubols in the terminal

Launch `nubols` in your project. The `>` prompt accepts natural-language requests and slash commands.

## Install

On Linux, macOS or WSL:

```sh
curl -fsSL https://nubols.com/install.sh | bash
```

On Windows, in PowerShell:

```powershell
irm https://nubols.com/install.ps1 | iex
```

Open a new terminal, go to your project and run `nubols`. [Connect a model](models.md) before your first task. [Install Nubols](installation.md#install-in-the-terminal) has the other ways to install, updating and uninstalling.

## Your first task

> Inspect this project and explain how to run its tests. Do not edit files.

Review tool calls and command approvals. Then ask for one focused change and its test. Check the resulting diff and output before accepting the result.

## Input and navigation

| Action | Input |
| --- | --- |
| Send a message | Enter |
| Add a line | Alt+Enter; Shift+Enter when forwarded by the terminal |
| Stop the active turn | Ctrl+C |
| Scroll during a turn | Mouse wheel or Page Up / Page Down |
| Paste an image | Alt+V, or Ctrl+V / Ctrl+Shift+V when the terminal forwards them |
| Run your own shell command | `!command` |

Scrolling up holds your review position while output arrives. Returning to the bottom resumes following output; editing the draft returns to the input. Modified shortcuts depend on terminal key forwarding.

## Commands to learn first

| Command | Purpose |
| --- | --- |
| `/help` | List built-in commands and shortcuts |
| `/models`, `/effort` | Choose model and reasoning effort |
| `/new`, `/chats` | Start or resume a conversation |
| `/rename <title>` | Set the chat's title, as Rename does in Desktop and the web; spaces are kept, and the chat keeps its key |
| `/agent`, `/agents` | Show current profile or list profiles |
| `/agent name`, `/agent default` | Switch profile or restore Default |
| `/config` | Global defaults for every chat: auto-compact, hooks, token budget, screen, security, hide thinking |
| `/security` | This chat's security mode |
| `/context`, `/compact` | Inspect context or summarize older history |
| `/usage`, `/usage 30d`, `/usage costs` | Measured usage, subscription totals and estimated API costs |
| `/skills`, `/mcps`, `/rules` | Capabilities and the active rules |
| `/commands` | List your prompt commands |
| `/terminal [name]` | List the chat's terminals, or take one over (Esc twice returns); `/terminal <name> new [command]` opens one, `/terminal <name> kill` stops one. See [terminals](terminals.md) |
| `/cwd` | Session directory and saved paths |

Custom slash commands can override names. Configuration tools dispatch their supported settings through the shared runtime service rather than custom command overrides.

## Send guidance during work

A message submitted while a turn runs is queued. Ctrl+S sends the first queued message into the running turn, as **Steer** does on the web: an answer still streaming is cut, a running command moves to a background terminal, and nothing is stopped.

Ctrl+Y restores the last queued message into an empty draft and removes that queue entry. With a nonempty draft, it preserves both draft and queue and displays a hint.

Ctrl+C stops the active turn and saves partial output received so far. Completed effects remain. See [sessions and recovery](sessions.md#cancel-and-recover).

## Approvals

Tool input requests display choices. An approval may wait briefly while you type so an Enter intended for the draft does not immediately accept it. Review the command, working directory and scope before choosing.

A session or subagent waiting for permission appears as Needs input in the session picker. See [permissions](permissions.md).

## Conversation display

During turns, Nubols uses a scrollable alternate-screen view. Between turns it normally returns to native terminal history.

Enable **Full conversation screen** in `/config`, or run `/config conversation-screen on`, to keep that view between turns. Like every `/config` setting, it applies to all chats. Disable with `/config conversation-screen off`.

Finishing a turn normally preserves a scrolled-back review position. **Scroll chat on turn end** restores automatic scrolling at completion. Interactive shell commands and external draft editors temporarily use the normal terminal.

See [image input](input-images.md) for clipboard setup and [sessions](sessions.md) for resuming work. Contributor rendering notes are in `docs/development/tui-rendering.md`.

### Commands during a running turn

The live composer is available in ordinary chats and subagents. Text queues a
follow-up; Ctrl+S steers with the first queued text message, as **Steer**
does on the web. The message shows in the transcript at once and joins the
running turn: an answer still streaming is cut, a running command moves to a
background terminal, and other tools finish first. Nothing is stopped. Ctrl+Y takes back the last queued message for
editing. Ctrl+C cancels the run in the chat
you are viewing; switching chats does not cancel work.

`/chats`, `/help`, `/usage`, `/context`, `/terminal` and `/terminals` run
immediately during streaming. Pickers and command output temporarily own the
screen; the runtime continues and the viewer catches up when you return.
Inspection reads the latest saved checkpoint. Other slash commands, including
custom commands, are deferred until the current turn ends and are never sent
as model input or steering text; Ctrl+S skips them and `!` shell input. Deferred commands for a chat you leave wait
until you return to it.

A running subagent uses the same live composer, queue, steering, cancellation
and approval picker as any other chat. Esc leaves an approval pending so you
can use `/chats`; reopening the child opens the pending approval again.
Completed children remain open until you choose another chat. The parent can
inspect a waiting child's question and options with `list_subagents`.
