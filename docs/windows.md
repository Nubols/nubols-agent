# Windows and WSL

`nubols.exe` runs on Windows itself: commands use PowerShell, and no WSL is
needed. A frontend can also give it the Linux build, and then sessions can run
inside a WSL distribution.

## How it works

- The frontend starts `nubols.exe` with `NUBOLS_WSL_RUNTIME` set to the Windows
  path of the Linux `nubols`. Without it, or without WSL, nothing here applies.
- **There is one Nubols folder**, the one in Windows (`C:\Users\you\.nubols`).
  Sessions, agents, skills, settings and provider sign-ins are the same wherever
  a session runs.
- **The folder and the mode decide where a session runs.** In `folder` mode
  `C:\work` runs on Windows and `\\wsl.localhost\Ubuntu\home\me` in Ubuntu. The
  other modes put every session on one side. Changing a session's folder, or the
  mode, moves it with everything said in it, once it is not working.
- The first request that needs a distribution starts a second runtime there
  through `wsl.exe`. The Windows runtime passes that session's requests on, and
  lets the other one go after 10 minutes without use. Lists and search never
  start WSL.
- Hooks in the Nubols folder are watched by the Windows runtime alone, and run
  in the session they belong to.
- An MCP server starts on the side its session runs on or, if its program is
  installed only on the other side, there.
- Phones and other machines connect to the Windows runtime only. A phone's
  limits, such as asking on the computer first, hold in WSL sessions too.

Claude Code works from either side. A session in WSL uses the one installed
there or, without one, the one on Windows, so installing and signing in on
Windows is enough. With everything in WSL, only the one in WSL is used.
Antigravity runs commands itself, so folders in WSL need its CLI installed and
signed in inside WSL. `nubols doctor` on Windows shows where each one is.

The record used to undo file changes stays on the side where they were made.
Sessions in WSL save to the Windows disk, which adds about a tenth
of a second to each message.

`nubols` started by hand in a WSL terminal still uses the `~/.nubols` there.

## Environment

| Variable | Meaning |
| --- | --- |
| `NUBOLS_WSL_RUNTIME` | Windows path of the Linux `nubols` to run in WSL |
| `NUBOLS_WSL_MODE` | `folder` (the default), `windows` or `wsl`: which sessions run in WSL |
| `NUBOLS_WSL_DISTRO` | The distribution for `wsl` mode, and for MCP servers that need Linux |
| `NUBOLS_WSL_USER` | Its Linux user, if not the default one |
| `NUBOLS_WSL_CLAUDE` | Its Claude CLI, if not the one on `PATH` |
| `NUBOLS_WSL_ANTIGRAVITY` | Its Antigravity CLI (`agy`), if not the one on `PATH` |
| `NUBOLS_CLAUDE_CODE`, `NUBOLS_ANTIGRAVITY_CLI` | The same for the ones on Windows |

They are remembered in `wsl.json` in the Nubols folder. The runtime in WSL keeps
its address and logs in `~/.local/state/nubols`.
