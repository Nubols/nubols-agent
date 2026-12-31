# Windows and WSL

`nubols.exe` runs on Windows itself: commands use PowerShell, and no WSL is
needed. A frontend can also give it the Linux build, and then sessions whose
folder is inside a WSL distribution run there, in the same list.

## How it works

- The frontend starts `nubols.exe` with `NUBOLS_WSL_RUNTIME` set to the Windows
  path of the Linux `nubols`. Without it, or without WSL, nothing here applies.
- **The folder decides.** `C:\work` runs on Windows; `\\wsl.localhost\Ubuntu\home\me`
  (or `\\wsl$\Ubuntu\...`) runs in Ubuntu. A session stays on its side: moving it
  across answers `409`.
- The first request that needs a distribution starts its runtime through
  `wsl.exe`. The Windows runtime passes that session's requests on, and lets the
  other one go after 10 minutes without use.
- Lists, search and running turns cover both. Sessions in WSL are listed from a
  saved copy, so showing the list never starts WSL.
- Phones and other machines connect to the Windows runtime only. A phone's
  limits, such as asking on the computer first, hold in WSL sessions too.

Each side keeps its own sessions on its own disk, with its own settings, agents
and sign-ins. Usage shows the Windows side only.

## Environment

| Variable | Meaning |
| --- | --- |
| `NUBOLS_WSL_RUNTIME` | Windows path of the Linux `nubols` to run in WSL; `off` runs everything on Windows and hides the sessions in WSL |
| `NUBOLS_WSL_DISTRO` | A distribution whose sessions are listed from the start |
| `NUBOLS_WSL_LEFT` | Any text; when it changes, that distribution's list is read again |
| `NUBOLS_WSL_USER` | Its Linux user, if not the default one |
| `NUBOLS_WSL_CLAUDE` | Its Claude CLI, if not the one on `PATH` |

They are remembered in `wsl.json` in the Nubols folder.
