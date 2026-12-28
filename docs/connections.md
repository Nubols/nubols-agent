# Runtimes and Connections

Nubols separates the **terminal frontend** (the TUI you type in) from the **runtime** (the process that owns files, tools, chats, and provider connections). One TUI session can stay connected to your local machine, Nubols Cloud, SSH servers, and HTTPS runtimes at the same time.

## Launch Modes

| Command | Behavior |
|---|---|
| `nubols` | Starts the TUI on the shared local runtime (see below) and automatically reconnects any saved Cloud connection. |
| `nubols --client` | Starts the TUI **without** spawning a local runtime. Reconnects a saved Cloud session if available, or opens the **No runtime connected** setup menu. |
| `nubols --runtime <target> [--cwd <path>]` | Starts directly on a specific runtime (`local`, `cloud`, `user@server`, `https://host`, or a saved connection name) in `<path>`. |
| `nubols connect <target> [--cwd <path>] [--name <name>]` | Connects to `cloud`, `user@server`, `https://host`, or a saved connection name and remembers it. |
| `nubols connections [list\|rename old new\|remove name]` | Lists, renames, or removes saved connections. |
| `nubols --serve` | Runs a headless HTTP runtime without the TUI (for servers or containers). |
| `nubols --local-runtime` | For a host app such as Nubols Desktop: joins the shared local runtime (starting it if needed), prints its address and token as one JSON line, and keeps it in use until its standard input closes. |
| `nubols --batch "<request>"` | Runs a single non-interactive task and exits. |
| `nubols doctor` | Runs local installation, provider, sandbox, and catalog checks and exits. |

## The Shared Local Runtime

Every terminal and Nubols Desktop on this computer use one local runtime, so
they show the same chats, running turns, terminals and saved connections. The
first one that needs it starts it as a process of its own; the others join it.
Each frontend holds it while open, and it ends 30 seconds after the last one
closes, once no turn is running. Closing the terminal that started it does not
stop it while the app or another terminal still uses it.

It is found through `runtime.json` in its `.nubols` directory (owner-only):
a loopback port and a token made for that run. One runs per `.nubols`
directory, so `--nubols-dir` gives a separate one. Each terminal's new chats
start in the folder it was opened in. `NUBOLS_PRIVATE_RUNTIME=1` gives a
terminal a runtime of its own instead, as before. Windows terminals keep one of
their own for now.

## Connecting to Runtimes

### Nubols Cloud

```bash
nubols connect cloud
```

Or open `/connect` inside the TUI and choose **Nubols Cloud** (or **+ Add connection → Nubols Cloud**). Approve the device code in your browser once; Nubols saves the device token in `~/.config/nubols/cloud.json` (mode `0600`) and reconnects automatically on future launches until you disconnect it.

### SSH

Requires `nubols` installed on the remote host (in `PATH`, `~/.local/bin`, or `~/.nubols/bin`):

```bash
nubols connect user@server --cwd /path/to/project --name prod
```

Nubols opens an SSH tunnel (`ControlMaster`) and starts `nubols --ssh-runtime` over stdio without exposing a port.

### HTTPS (including Docker containers)

Run `nubols --serve` on the remote host or container behind TLS (for example Caddy, nginx, Tailscale Serve, or Cloudflare Tunnel), then connect:

```bash
nubols connect https://runtime.example.com --name devbox
```

You will be prompted for the runtime token (masked, never written to command history).

### Your phone

Use the Nubols on your computer from your phone, through [Tailscale](https://tailscale.com):

1. Install Tailscale on the computer and the phone, and sign in with the same account.
2. In the desktop app, open **Settings → Phone** and turn on **Use from your phone**. The first time, Tailscale asks you to allow HTTPS for your network.
3. Choose **Show code** and scan it with the phone's camera.
4. Both screens show the same number. Accept the phone on the computer.

The computer must be on. While this is on, Nubols keeps running in the background after you close the app; after a restart of the computer, open Nubols once.

- The phone talks to the computer over your own Tailscale network. `my.nubols.com` only serves the page: your chats and keys never go through it.
- Every phone gets its own token, in exchange for a code that works once, for five minutes. The token is kept in the phone's browser; the computer keeps only its hash, in `~/.nubols/phone-access.json`.
- A connected phone sees every session by default. For each phone you choose the sessions it
  sees and what it may do:

  | Access | What it can do |
  | --- | --- |
  | View only | Reads sessions |
  | Ask first (default) | Also sends messages. Commands, file changes and reads outside the project or of hidden files wait for approval on the computer, whatever the agent or session allows |
  | Full access | Also approves, and runs anything as you do at the computer |

- No phone can read or change providers, keys, settings, connections or other phones, or open a
  terminal.
- A phone that is not used for 10 days is removed. You can remove one at any time, or turn the
  switch off to disconnect all of them at once; open pages stop immediately.
- Nubols itself still listens only on `127.0.0.1`. Tailscale Serve forwards port 7443, which Tailscale Funnel cannot open to the internet.

## Working with Multiple Runtimes in the TUI

- **`/connect`**: Manage connections without leaving your current chat.
  - `Ctrl+D` toggles a runtime between **Connected** and **Offline** in place (including disconnecting `Local` when you only want remote runtimes).
  - If you disconnect the last active runtime, exiting `/connect` opens the **No runtime connected** setup menu.
  - `+ Add connection` opens an interactive menu for Cloud, SSH, or HTTPS.
- **`/chats`**: Press `←` / `→` to switch between connected runtimes (`Runtime Local (1/2)`, `Runtime Cloud (2/2)`), and `Enter` to open any chat on that runtime.
- **`/new`**: With multiple runtimes connected, `/new` lets you pick a runtime and confirm or edit the working directory (`Directory (Enter to confirm): <default>`). You can also run `/new <runtime> [cwd]` directly.
- **`/usage`**: Press `←` / `→` to compare usage across connected runtimes.
- **Prompt header**: Remote chats display `<Runtime> <cwd> · <Model> · <Effort>` (for example `Cloud /home/nebula/workspace · Claude Haiku 5.5 · Low`).

## Client State vs Runtime State

- **`~/.config/nubols/`** — Machine-local **client** state, shared by the
  terminal and Nubols Desktop (the app reaches it through the shared runtime's
  `/connections` routes):
  - `connections/<name>.json` (`0600`): saved SSH and HTTPS targets.
  - `cloud.json` (`0600`): saved Cloud device session and auto-connect preference.
- **`~/.nubols/`** — **Runtime** state (overridable with `--nubols-dir`):
  - Chats, agent profiles, skills, rules, MCP config, provider credentials, and global `/config` defaults.
