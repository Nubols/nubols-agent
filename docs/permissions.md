# Permissions and security modes

An agent profile selects available tools, tool permissions decide approvals, and the security mode controls runtime restrictions. A prompt such as "do not edit" guides the model; excluding editing tools enforces a stronger boundary.

## Choose a mode

| Mode | Approvals | Filesystem behavior |
| --- | --- | --- |
| `default` | Tool permissions and Bash command policy apply | No added workspace write confinement |
| `sandbox` | Tool permissions and Bash command policy still apply | File edits and Bash writes are confined as described below |
| `full` | Available tools run without permission prompts | No added workspace write confinement |

A session follows its agent's mode until you choose another, `default` included. Use `/security default`, `/security sandbox` or `/security full` for the next request. At launch, use `nubols --security sandbox`. HTTP sessions set security through the API; `--security` is not a server-wide override for `--serve`.

Full mode does not restore omitted or denied tools. Explicit `unsafe_commands` blocks still apply. No mode grants operating-system privileges your user lacks.

In the terminal, the `>` before your input shows the active mode: light green in `sandbox`, light red in `full`, and the normal text color in `default`.

## What sandbox restricts

On Linux, Bash uses Landlock for write restrictions. Writes are allowed within the workspace root, `/tmp`, `/var/tmp`, `/dev/null`, and the supported user package root at `~/.local/share/mamba` when valid. The edit tool checks the same boundary and refuses existing hard-linked files.

Reads outside the workspace remain possible. This is not network isolation or a container sandbox. Remote tools can have remote side effects. Local stdio MCP servers are unavailable in sandbox sessions; HTTP MCP connections remain subject to session selection.

If Landlock cannot be activated on the host kernel, Bash fails with a sandbox setup error. It does not silently run without confinement.

Sandbox mode needs Linux (kernel 5.13 or newer). On macOS and Windows it is not available: `/security sandbox` and `--security sandbox` are refused, and the pickers mark it as unavailable. An agent or a session that is already set to it cannot run commands there. New chats in the app start in default mode instead. On Windows, sessions in a WSL folder can use it. Elsewhere use default mode, which still asks before commands that are not on the safe list.

## Select tools explicitly

Save this as `.nubols/agents/reviewer.md`:

```markdown
---
description: Read-only project reviewer
tools:
  read_file: allow
  search_files: allow
  list_files: allow
---
Inspect the project and report actionable findings. Do not change files.
```

Select it with `/agent reviewer`. It inherits the model and has no shell or edit tool. For native tools in named profiles, omission removes the tool, `deny` excludes it, `ask` requests approval, and `allow` permits execution. Default has broader discovery rules; see [agent profiles](agents.md).

## Understand Bash approval

Explicit unsafe-command blocks are checked first in every mode. Outside full mode, a profile's `bash: ask` requests approval and `bash: allow` permits execution. Without an explicit Bash permission, safe-command rules can allow a command; other commands require approval.

Review the complete command and working directory. Approval authorizes execution; it does not validate the command's consequences.

## Non-interactive jobs

Batch cannot answer prompts interactively. Required approval ends the job unless `--yes` is supplied. It approves permission requests for that invocation, without bypassing explicit denials, command blocks, sandbox restrictions or non-permission questions.

Read [batch results](batch.md) before depending on exit status in scripts.
