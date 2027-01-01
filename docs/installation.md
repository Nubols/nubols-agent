# Install Nubols

You can use Nubols in two ways: as an app in its own window, or as one program, `nubols`, that you run in a terminal inside a project. They work separately, so install either or both.

## Install the app

Nubols Desktop has everything it needs inside; you do not need the terminal program first.

| System | Download |
| --- | --- |
| Windows 10 and 11 (x64) | [Installer](https://nubols.com/download/desktop/windows) |
| Linux x86_64 | [AppImage](https://nubols.com/download/desktop/linux), which updates itself, or [.deb](https://nubols.com/download/desktop/linux-deb) for Ubuntu and Debian |
| macOS | New and not yet release-tested; see [Nubols Desktop](https://nubols.com/docs/desktop) |

1. Download the file for your system and open it. An AppImage must be allowed to run first: `chmod +x` the file. Install the `.deb` with `sudo apt install ./` followed by its file name.
2. Open Nubols. On Windows it sets up its own Linux environment the first time, which takes about a minute.
3. Follow the welcome setup to connect a model.

[Nubols Desktop](https://nubols.com/docs/desktop) explains the first launch, updates and requirements. To use it from your phone, see [Remote controls](phone.md).

The rest of this page is about the terminal program.

## Install in the terminal

| System | How to install | Status |
| --- | --- | --- |
| Linux x86_64 | [Install script](#install-with-the-script) | Supported; Ubuntu 22.04 and 24.04 are the qualification targets |
| Windows x86_64 | `irm https://nubols.com/install.ps1 \| iex` in PowerShell installs native `nubols.exe` (set `$env:NUBOLS_WSL = '1'` to install inside WSL 2 instead) | Native Windows (x86_64) & WSL 2 |
| macOS (Apple Silicon or Intel) | [Install script](#install-with-the-script) (experimental prebuilt) or [build from source](#build-on-macos) | Experimental; not release-tested; sandbox mode is not available |
| Linux arm64, other distributions | [Install script with `--from-source`](#compile-it-yourself) | Not yet tested |

## Install with the script

On Linux, macOS, or in a WSL 2 Ubuntu terminal on Windows:

```sh
curl -fsSL https://nubols.com/install.sh | bash
```

This downloads a ready-built Nubols for your system; nothing is compiled. The script installs it for your user only, never with `sudo`: the program goes in `~/.local/lib/nubols` and the `nubols` command in `~/.local/bin`. It checks each download against its published SHA-256 checksum and keeps the previous version so you can go back.

```sh
curl -fsSL https://nubols.com/install.sh | bash -s -- --version 0.4.2   # a specific version
curl -fsSL https://nubols.com/install.sh | bash -s -- --uninstall       # remove Nubols
```

For the default installation, the script adds `~/.local/bin` to your Bash, Zsh or POSIX shell startup files when it is missing from `PATH`. Open a new terminal, or run `export PATH="$HOME/.local/bin:$PATH"` in the current one, then [check the installation](#check-the-installation). Other shells and custom `--prefix` locations receive manual PATH instructions. Uninstall preserves shell configuration. To read the script before running it, download it with `curl -fsSL https://nubols.com/install.sh -o install.sh`, read it, then run `bash install.sh`.

### Install on Windows (native)

In PowerShell (Windows 10/11 x86_64, no admin rights or WSL required):

```powershell
irm https://nubols.com/install.ps1 | iex
```

This downloads `nubols-windows-x86_64.zip`, verifies its SHA-256 checksum, installs `nubols.exe` into `%LOCALAPPDATA%\Nubols\bin`, and adds that folder to your user `PATH`. Shell tools use PowerShell (`pwsh.exe` if installed, otherwise `powershell.exe`; override with `NUBOLS_SHELL`). To install the Linux runtime inside WSL 2 instead, run:

```powershell
$env:NUBOLS_WSL = '1'; irm https://nubols.com/install.ps1 | iex
```

### Compile it yourself

Add `--from-source` to clone Nubols and compile it on your machine instead, for example on a system without a ready-built version, or to follow the latest development branch:

```sh
curl -fsSL https://nubols.com/install.sh | bash -s -- --from-source                 # the main branch
curl -fsSL https://nubols.com/install.sh | bash -s -- --from-source --ref v0.4.2    # a release tag
```

It needs the [build tools](#build-from-source) below and takes a few minutes. The result is installed the same way, as version `0.4.2-src.<commit>`, and [`nubols update`](#update-and-uninstall) rebuilds it when the branch moves. `--repo URL` builds from another Git repository, such as your fork.

## Build from source

To build a checkout yourself, without the script: on Ubuntu, Debian or WSL Ubuntu, install the build tools, then build from a checkout of the Nubols Agent repository:

```sh
sudo apt-get update
sudo apt-get install -y build-essential make libcurl4-openssl-dev libssl-dev zlib1g-dev git ca-certificates
make -j2 nubols
mkdir -p ~/.local/bin
install -m 755 nubols ~/.local/bin/nubols
```

The build needs a C++17 compiler, GNU Make, libcurl and OpenSSL 3. GCC is the default; Clang also works (`make -j2 nubols CXX=clang++ CC=clang`). Run `make clean` before switching compilers. Node.js, Bun and Python are not needed to build or run Nubols.

### Build on macOS

Install Apple's command line tools (`xcode-select --install`) and [Homebrew](https://brew.sh), then:

```sh
brew install openssl@3
make -j4 nubols
mkdir -p ~/.local/bin
install -m 755 nubols ~/.local/bin/nubols
```

macOS uses the system libcurl and Homebrew's OpenSSL (the ready-built version includes OpenSSL, so it needs no Homebrew). Everything works as on Linux except:

- **Sandbox mode is not available.** macOS has no supported equivalent of the Linux kernel feature (Landlock) that Nubols uses to confine writes, so `--security sandbox` and `/security sandbox` are refused instead of running unconfined. Default mode still asks before running commands. See [permissions](permissions.md).
- **File-watch hooks check for changes once a second** instead of being notified instantly. See [hooks](hooks.md).

## Check the installation

```sh
nubols --version
nubols doctor
```

`--version` prints the version and build revision. `doctor` checks everything Nubols needs, one line per check:

- your workspace and Nubols directories,
- the default model and its context window,
- each provider's sign-in and where its key comes from (never the key itself),
- whether Ollama, OpenRouter and OpenCode Go answer,
- web search, the sandbox, Git and Bash, and how fresh the model catalog is.

Each line is `ok`, `warn`, `fail` or `--` (not set up, which is fine). The command exits with 1 when something blocks normal use, such as the selected provider having no key. The report is safe to paste into a bug report; edit out local paths if you prefer. Add `--output json` for a machine-readable version.

## What Nubols needs at run time

- **Bash** runs shell commands, and **Git** records the history of file edits so they can be reviewed and reverted. Git does not need your name or email.
- **libcurl, OpenSSL 3** and the system's CA certificates for HTTPS.
- On Linux, **Landlock** (kernel 5.13 or newer) for sandbox mode. Without it Nubols still runs; sandboxed commands are refused instead.

## Start in a project

```sh
cd /path/to/your/project
nubols
```

Before your first task, [connect a model](models.md). The [quick start](quickstart.md) walks through a first task. To run Nubols without the terminal UI, see [batch mode](batch.md) and the [Runtime API](api.md).

## Update and uninstall

```sh
nubols update            # install the latest version
nubols update --check    # only say whether there is a newer one
nubols update --rollback # back to the previous version
```

`nubols update` keeps the way you installed: a ready-built installation downloads the latest release, and a `--from-source` installation pulls and recompiles its branch or tag. It verifies the download like the first install and switches versions in one step, so a failed update leaves the old version working. Switch with `nubols update --from-source` or `nubols update --prebuilt`. A running Nubols keeps its old version until you restart it. If you built a checkout yourself, pull, rebuild and install again instead.

To uninstall, run the script with `--uninstall`, or delete `~/.local/bin/nubols`. Your settings, saved sign-ins and conversations stay in `~/.nubols`; delete that folder too if you want them gone. Projects keep their own `.nubols` folders.
