# MCP — Model Context Protocol

MCP is the standard protocol for exposing tools to an LLM. The agent reads the MCP server catalog at startup, but connects to individual servers lazily — when a session that selected them resolves, or when a tool call needs one. Discovered tools register in the same registry as built-in tools; the LLM sees no difference between a built-in tool and an MCP tool.

## Connect your first server

1. Choose a trusted server and identify its transport and credentials.
2. Add its definition to project `.nubols/mcp.json`, preserving existing entries.
3. Open `/mcps` and select it. Named profiles must select it through `mcp:` unless session selection overrides that list.
4. Ask for a harmless read through the server and inspect the result.

Seeing a catalog entry does not prove the lazy handshake succeeded. Check diagnostics if tools are missing. Sandbox excludes local stdio servers; remote tools can still have remote effects.

Use `include` to keep a large catalog focused. Store credentials in environment references, not committed source. The reference below covers transports, filtering and authentication.

---

## mcp.json

```json
{
  "excluded": ["local-tools"],
  "servers": [
    {
      "name":    "github",
      "url":     "https://api.githubcopilot.com/mcp/",
      "headers": { "Authorization": "Bearer $GITHUB_TOKEN" },
      "include": ["search_repositories", "get_file_contents"]
    },
    {
      "name":    "local-tools",
      "command": ["python3", ".nubols/servers/my_tools.py"]
    }
  ]
}
```

Loaded hierarchically — workspace `mcp.json` overrides global `~/.nubols/mcp.json` by server name.

Top-level `excluded` temporarily disables named servers after hierarchical merging, without deleting their config.

When a loaded server's configuration changes, Nubols assigns a new generation
and marks the old one stale. Existing RPCs drain on the connection they started
with; the next session tool resolution or explicit load reconnects lazily. The
new generation is published only after a successful handshake. A failed reload
does not fall back to stale tools.

---

## Transports

### stdio (local processes)

The agent spawns the server as a child process and communicates via stdin/stdout pipes. The server runs for the lifetime of the agent and is killed on exit.

```json
{
  "name":    "example",
  "command": ["python3", ".nubols/servers/example_mcp.py"],
  "env":     { "MY_VAR": "value" }
}
```

| Field | Description |
|---|---|
| `command` | Executable and arguments |
| `env` | Additional environment variables. Values starting with `$` are expanded from the shell environment. Inline expansion also works: `"Bearer $TOKEN"`. |

Use this for: local scripts, Docker containers (`docker run ...`), any command you can run locally.

### HTTP / Streamable HTTP (remote servers)

The agent sends each JSON-RPC call as an HTTP POST. Responses are either plain JSON or SSE-streamed JSON. No persistent connection is kept — each call is independent.

```json
{
  "name":    "github",
  "url":     "https://api.githubcopilot.com/mcp/",
  "headers": { "Authorization": "Bearer $GITHUB_TOKEN" }
}
```

| Field | Description |
|---|---|
| `url` | Full URL of the MCP endpoint |
| `headers` | HTTP headers added to every request. Values support `$VAR` and `Bearer $VAR` expansion. |

Use this for: hosted MCP services, team-shared tool servers, GitHub Copilot MCP.

---

## Tool filtering

MCP servers often expose dozens of tools. Use `include` or `exclude` to register only the ones you need.

```json
{
  "name":    "github",
  "url":     "...",
  "include": ["search_repositories", "get_file_contents", "list_commits"]
}
```

```json
{
  "name":    "filesystem",
  "command": [...],
  "exclude": ["delete_file", "move_file"]
}
```

- `include` — allowlist. Only listed tools are registered; everything else is dropped.
- `exclude` — blocklist. All tools except the listed ones are registered.
- If both are present, `include` takes precedence.

The startup line reports how many tools were registered and how many filtered: `[mcp] github (5 tools, 38 filtered)`.

## Temporarily disabling servers

Use top-level `excluded` to skip entire MCP servers by name while keeping their config in place:

```json
{
  "excluded": ["github", "local-tools"],
  "servers": [
    { "name": "github", "url": "..." },
    { "name": "local-tools", "command": ["python3", ".nubols/servers/my_tools.py"] }
  ]
}
```

This is applied after hierarchical merging, so it is useful for temporarily disabling global or workspace MCPs without deleting their entries.

---

## Session MCP selection

`mcp.json` controls the default MCP set for new and existing sessions that have
not made an explicit MCP choice. If you change top-level `excluded`, sessions
without a saved MCP filter will follow the new default the next time they are
loaded.

The `/mcps` command stores a per-session enabled list:

- no saved MCP filter — follow current `mcp.json` defaults and agent MCP config
- saved list with names — enable only those MCP servers for this session
- saved empty list — disable all MCP servers for this session

This means `excluded` is a config default, not a historical snapshot. Use
`/mcps` when you want a chat to keep a fixed MCP set across config changes.

Only enabled MCP servers are shown in the session header and exposed to the LLM.

---

## Tool naming

MCP tools are registered as `mcp:<server-name>/<tool-name>` and appear in the hard system prompt alongside built-in tools.

```
### mcp:github/search_repositories
[MCP:github] Find GitHub repositories by name, topics, or metadata.
Arguments:
  - query (string): Search query  [required]
  - perPage (number): Results per page (max 100)
```

The LLM calls them exactly like built-in tools — no special syntax.

---

## Writing a local MCP server

A minimal stdio MCP server in Python (no dependencies):

```python
import json, sys

TOOLS = [
    {
        "name": "my_tool",
        "description": "Does something useful.",
        "inputSchema": {
            "type": "object",
            "properties": { "input": {"type": "string"} },
            "required": ["input"]
        }
    }
]

def handle(req):
    method = req.get("method")
    id_ = req.get("id")
    if method == "initialize":
        return {"jsonrpc":"2.0","id":id_,"result":{"protocolVersion":"2024-11-05","capabilities":{"tools":{}},"serverInfo":{"name":"my-server","version":"0.1"}}}
    if method == "notifications/initialized":
        return None
    if method == "tools/list":
        return {"jsonrpc":"2.0","id":id_,"result":{"tools":TOOLS}}
    if method == "tools/call":
        args = req["params"]["arguments"]
        result = "processed: " + args.get("input", "")
        return {"jsonrpc":"2.0","id":id_,"result":{"content":[{"type":"text","text":result}]}}

for line in sys.stdin:
    line = line.strip()
    if not line: continue
    req = json.loads(line)
    resp = handle(req)
    if resp: print(json.dumps(resp), flush=True)
```

Place it in `.nubols/servers/my_server.py` and reference it in `mcp.json`.

## HTTP authentication

`/mcps auth <name>` starts a PKCE S256 browser login with a temporary loopback
callback. Ctrl+C cancels it. No login server or thread runs when authentication
is idle. Stdio servers continue to receive credentials from their environment.

HTTP OAuth discovers protected-resource metadata and authorization-server/OIDC
metadata. Configure a preregistered client with `oauth.client_id`, optionally
`oauth.client_secret` (environment expansion supported) and
`oauth.token_endpoint_auth_method` (`none`, `client_secret_basic`, or
`client_secret_post`). Alternatively configure `oauth.client_metadata_url` when
supported by the provider; dynamic registration is used as a fallback.
Tokens are bound to the resource/client configuration and stored privately under
`~/.nubols/oauth/mcp/` (directories 0700, files 0600). They never appear in auth
events. Expiring tokens refresh automatically; a 401 permits one refresh/retry.
A revoked refresh token or insufficient scopes requires another login.

Browser adapters call authenticated `POST /mcps/<name>/auth` with
`{"redirect_uri":"https://your-app/callback"}`. The response contains a pending
`mcp_authorization` event and authorization URL. The adapter receives the browser
callback and submits `{"state":"...","code":"..."}` to authenticated
`POST /mcps/auth/callback`; sending `error` cancels that state instead. Add
`"connect": true` to also connect the server once it is authorized.

### Session scope and reload

MCP configurations come from the shared capability snapshot for the session cwd.
Closer definitions override inherited names; malformed entries carry source-file
errors in the capability catalog. Connections and tool schemas are isolated by
cwd. Config edits reconnect on access without restarting; active calls retain
their old connection until completion. The runtime retains at most 16 idle cwd
catalogs; eviction closes idle stdio servers with bounded process cleanup.

`GET /mcps?chat=<name>` and `GET /capabilities?chat=<name>` inspect that session's
cwd. Without `chat`, they retain workspace-default behavior. An optional `chat`
field on the MCP auth-start body selects the same catalog for login.

Stdio RPCs have a 30-second timeout and a 1 MiB response-line limit. Stdio
reads/writes, transport-lock waits, and HTTP requests honor the active runtime
cancellation flag, including a batch job deadline.

Credential refreshes are serialized across Nubols processes sharing the state
directory. The runtime rereads credentials under the lock before refreshing.
A 401 retry identifies its rejected token; if another process already replaced
it, the retry uses the new valid token. Pending sign-in exchanges reject a
credential record changed by another process. Credential storage does not
recover obsolete tokens from backups.
