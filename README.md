<div align="center">

# Nubols

### Serious agents. Small footprint.

A compact C++ agent runtime with durable sessions, asynchronous delegation, tools and automation.<br>
Work in your terminal, use the desktop app, or build on the HTTP API. No mandatory control plane.

[![Release](https://img.shields.io/github/v/release/Nubols/nubols-agent?label=release&color=6366f1)](https://github.com/Nubols/nubols-agent/releases/latest)
[![MIT license](https://img.shields.io/badge/license-MIT-6366f1)](LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-6366f1)](docs/architecture/README.md)
[![Resource evidence](https://img.shields.io/badge/performance-measured-6366f1)](docs/reliability.md)

**English** · [Español](docs/readme/README.es.md) · [Português (Brasil)](docs/readme/README.pt-BR.md) · [简体中文](docs/readme/README.zh-CN.md)

[Website](https://nubols.com) · [Get started](#get-started) · [Desktop](https://github.com/Nubols/nubols-desktop) · [Documentation](https://nubols.com/docs) · [Performance](#small-by-design-measured-in-practice) · [Cloud](https://nubols.com/cloud)

</div>

<p align="center">
  <a href="https://github.com/Nubols/nubols-desktop">
    <img src="docs/assets/nubols-desktop.png" alt="Nubols Desktop: session sidebar, model picker and composer in the shared workspace interface" width="900">
  </a>
</p>

<p align="center"><strong>One runtime. Terminal, desktop and hosted interfaces.</strong></p>

## Small by design. Measured in practice.

Nubols owns the agent loop, tools, context and session storage in native C++17.
It is not just a graphical wrapper around another coding CLI. The local runtime
needs no Nubols account, Node.js, Python, Redis or database server. Supported
provider bridges and optional tools have their own dependencies and access terms.

| v0.3.0 release binary | Linux x86_64 | Windows x86_64 (native) |
| --- | --- | --- |
| Size | **5.0 MB**, links only libc, libstdc++ and zlib | **6.0 MB** `nubols.exe`, only built-in Windows DLLs |
| Cold start (`--help`, median) | **1.3 ms** | **12 ms** (timed from PowerShell) |
| Idle runtime (`--serve`) | **8.0 MB** RSS, 0.6 MB private heap | **9.3 MB** working set, 1.8 MB private |
| Idle terminal UI | **6.4 MB** RSS; **6.5 MB** PSS with its local runtime | |

Measured on 2026-12-16 on one x86_64 machine (Linux under WSL 2, and Windows 11
on the same host), from the v0.3.0 release build with a fresh home
directory. Numbers vary with hardware; they are a footprint, not a benchmark.

First benchmark results, still partial: on Terminal-Bench 4.1, Nubols 0.4.0 with
Claude Opus 5.6 at Medium effort solved **19 of the 24 tasks run so far** (79%),
with one attempt per task, for $1.66 per task at API list prices. The tasks run
in random order; 62 of the benchmark's 66 are planned, as the other 4 need a GPU
or more processors than the test machine has. With this few tasks the final
score can differ by a lot. These are our own runs, not an official submission.
The complete results, compared with another agent harness, are planned for v0.4.3.

| Recorded Linux workload | Runtime memory / coverage |
| --- | --- |
| Terminal tool-bearing soak | **18.7–20.9 MiB** warmed released RSS |
| HTTP tool-bearing soak | **20.9–27.5 MiB** warmed released RSS |
| Combined soak validation | **960 tool-bearing turns across 48 cycles** |

These are the [recorded 2026-10-10 results](docs/reliability.md#local-result-2026-10-10),
not a universal memory ceiling or a benchmark of every current release. RSS is
for the runtime process, includes shared pages, and excludes helper processes,
model servers and TLS. The tests validate real tools, history and usage against
a deterministic local provider—not model decision quality.

The [profiling suite](profiling/docs/benchmarking.md) also exercises concurrent
sessions, hooks, long context, large responses, slow readers and session churn.
It records actual provider overlap, binary identity and regression checks rather
than treating requested concurrency as achieved concurrency.

## Capable without the machinery

| Capability | What ships |
| --- | --- |
| **Choose your model** | Supported cloud APIs, compatible endpoints, local Ollama models and documented ChatGPT / Claude Code sign-in paths. [Providers →](docs/models.md) |
| **Delegate without blocking** | Asynchronous children with separate context, selectable models, progress reports, cancellation and resumable work. Children share the working directory by default—not isolated worktrees. [Subagents →](docs/subagents.md) |
| **Use real tools** | Bounded file reads, exact edits, search, persistent interactive terminals and background completion notices. [Files →](docs/files.md) · [Terminals →](docs/terminals.md) |
| **Extend when needed** | MCP, skills, scoped rules, agent profiles and scheduled, file, webhook or Telegram triggers. Event hooks need a running process. [Capabilities →](docs/skills-commands-rules.md) · [Automation →](docs/automation.md) |
| **Stay in control** | Tool permissions, supported Linux write confinement, tracked-edit review/revert, and usage/budget controls. These are distinct boundaries, not blanket isolation. [Permissions →](docs/permissions.md) · [Configuration →](docs/config.md) |
| **Keep your work** | Durable session history and streamed-reply checkpoints, with documented crash/restart behavior. Recovery does not roll back external side effects or automatically replay interrupted tools. [Recovery →](docs/recovery.md) |

## One engine, several ways to work

```sh
nubols                                      # Interactive terminal
nubols --batch "Inspect this project and run its tests."  # Scripts and jobs
nubols --serve                              # Authenticated HTTP / SSE API
```

The server binds to loopback by default; ordinary terminal use opens no
network port. See the [API and authentication guide](docs/api.md) before remote deployment.

- **Terminal & batch:** work locally, over SSH, or from scripts with structured results.
- **[Desktop](https://github.com/Nubols/nubols-desktop):** chat, files, terminals, change review and usage in a Tauri application.
- **[Cloud](https://nubols.com/cloud):** managed persistent Linux workspaces using the same runtime and shared interface. Optional, not required for local use; local and hosted data remain separate.

## Get started

**Linux x86_64 · Windows x86_64 (native & WSL 2) · macOS experimental**

Install on Linux or inside Ubuntu on WSL 2:

```sh
curl -fsSL https://nubols.com/install.sh | bash
nubols
```

Run `/auth` to connect a provider, then `/models` to choose a model. Try:

> Inspect this project and explain how to run its tests. Do not edit files.

Model services may charge separately. Local Ollama inference requires its own
server and compute. Run `nubols doctor` to diagnose setup; `nubols update`
updates installer-managed copies. Open a new terminal if `nubols` is not found.

<details>
<summary><strong>Windows installation</strong></summary>

Run in PowerShell. This installs the native Windows `nubols.exe` binary into
`%LOCALAPPDATA%\Nubols\bin` and adds it to your user `PATH` (no WSL or admin
rights required):

```powershell
irm https://nubols.com/install.ps1 | iex
```

To install inside WSL 2 instead, set `$env:NUBOLS_WSL = '1'` first. See
[installation](docs/installation.md) for prerequisites and other platforms.

</details>

<details>
<summary><strong>Build from source</strong></summary>

On Ubuntu/Debian:

```sh
sudo apt-get install -y build-essential make libcurl4-openssl-dev libssl-dev zlib1g-dev git ca-certificates
make -j2 nubols
./nubols
```

The supported Linux release dynamically links distro libraries and needs CA
certificates, Bash for shell tools and Git for tracked edits. It is not a fully
static executable. See the [artifact compatibility contract](docs/linux-compatibility.md).
Windows x86_64 releases ship as a standalone `nubols.exe` with no third-party DLLs;
macOS is experimental.

</details>

### Containers — pending

Ready-to-run container images are planned. Not yet available.

### Connect over SSH

With matching builds of Nubols on both machines, run:

```sh
nubols connect user@server --workspace /home/user/project
nubols connect user@server --workspace /home/user/project --continue
```

OpenSSH handles login and host verification. Use an SSH host alias for a custom
port. The server needs Unix socket forwarding enabled and `nubols` on its
non-interactive PATH or in `~/.local/bin` or `~/.nubols/bin`. Use the install
command above on the server if needed. No public runtime port is required.

The prompt shows the server and current folder. Without `--workspace` the
starting folder is the SSH login directory. Chats, provider settings, files
and `!` commands belong to the server. Exiting closes this private runtime.
Use one connection per state directory at a time.

### HTTPS and saved connections

Point the client at a trusted HTTPS reverse proxy for an authenticated runtime.
It must forward the Runtime API and stream responses without buffering.
Use an origin without a path. The client checks the certificate and hostname,
uses the system trust store or `SSL_CERT_FILE`, and does not follow redirects.

```sh
nubols connect https://agent.example.org --name work
nubols connections
nubols connect work --continue
nubols connections rename work office
nubols connections remove office
```

Enter the runtime bearer token at the masked prompt each time. Do not include
it in the command. A successful SSH or HTTPS connection saves its address and
any SSH workspace under `~/.config/nubols/connections`. The default name is
the hostname. Use `--name` for another user or project on the same host.
Removing a connection leaves the remote chats untouched.

Use `/connect` in the TUI to choose a saved connection or return to this
computer. Connections stay open until you disconnect or exit. The header
shows the folder and, for remote chats, the runtime. Use `/chats`
to open a chat on any connected runtime. Titles and runtime names filter
across connections. Transcript searches stay on the current runtime.

To disconnect just one remote, highlight it in `/connect` and press Ctrl+D.
Disconnecting closes its transport, including any private SSH runtime.
Saved connection details and chat files stay in place.

### Sign in through Nubols Cloud

Run `nubols connect cloud` or choose Nubols Cloud in `/connect`. Open the
printed URL, sign in and enter the code from your terminal. Check the account
and organization before approving. Only approve a sign-in you started.

The code expires in five minutes. Access is temporary and limited to the
approved workspace. Reconnect with `nubols connect cloud --continue`.
Cloud sign-in requires a server with device sign-in enabled.

## Engineering you can inspect

- **[Fault and soak validation](docs/reliability.md):** provider/MCP disconnects, storage faults, cancellation, concurrent writes and interrupted-turn restart.
- **[Performance tooling](profiling/README.md):** reproducible offline workloads, native resource measurements and regression comparisons.
- **[Linux compatibility](docs/linux-compatibility.md):** exact-artifact userland/kernel, ABI, installer, upgrade and rollback qualification.
- **[Architecture](docs/architecture/README.md) & [Runtime API](docs/api.md):** understand the boundaries before integrating.

These are scoped engineering tests, not a promise that every failure mode,
platform or live provider is covered. Releases need their own qualification.

## Explore & contribute

[Documentation](https://nubols.com/docs) · [Agent profiles](docs/agents.md) · [MCP](docs/mcp.md) · [Batch](docs/batch.md) · [Contributing](CONTRIBUTING.md) · [Security](SECURITY.md)

This repository owns the runtime, TUI and API.
[Nubols UI](https://github.com/Nubols/nubols-frontend) owns the reusable interface;
[Nubols Desktop](https://github.com/Nubols/nubols-desktop) owns native integration.
README translations do not imply application-language support; see
[translation maintenance](docs/readme/README.md).

## License

[MIT](LICENSE). Included dependencies retain their own licenses; see
[third-party notices](THIRD_PARTY_NOTICES.md). Model services, optional tools and
managed hosting have separate terms.
