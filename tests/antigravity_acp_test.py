#!/usr/bin/env python3
"""Verify Antigravity ACP status, model discovery, streaming turns, and login."""
import http.client
import json
import os
import socket
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

binary = str(Path(sys.argv[1]).resolve())

FAKE_AGY = r"""#!/usr/bin/env python3
import json
import os
import sys

if "--login" in sys.argv:
    state_file = os.environ["FAKE_AGY_AUTH_FILE"]
    with open(state_file, "w") as f:
        f.write("signed_in\n")
    print("Signed in to fake Antigravity", flush=True)
    sys.exit(0)

def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()

auth_file = os.environ["FAKE_AGY_AUTH_FILE"]
current_model = "gemini-3-pro"
current_cwd = ""
flags = [a for a in sys.argv[1:] if a in ("--sandbox", "--dangerously-skip-permissions")]
pid = os.getpid()
perm_req_id = 1000

for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    msg = json.loads(raw)
    method = msg.get("method", "")
    req_id = msg.get("id")
    params = msg.get("params", {})
    if method == "initialize":
        send({"jsonrpc": "2.0", "id": req_id, "result": {
            "protocolVersion": 1,
            "agentInfo": {"name": "agy_acp_server", "version": "1.5.1"},
        }})
    elif method == "session/new":
        if not os.path.exists(auth_file):
            send({"jsonrpc": "2.0", "id": req_id, "error": {"code": -32000, "message": "Authentication required"}})
            continue
        mcp_names = [s.get("name", "") for s in params.get("mcpServers", [])]
        current_cwd = params.get("cwd", "")
        os.environ["FAKE_AGY_LAST_MCPS"] = ",".join(mcp_names)
        send({"jsonrpc": "2.0", "id": req_id, "result": {
            "sessionId": "acp-sess-1",
            "models": {
                "currentModelId": current_model,
                "availableModels": [
                    {"modelId": "gemini-4-neon-high", "name": "Gemini 4 Neon (High)", "description": "Google Gemini via Antigravity"},
                    {"modelId": "gemini-4-neon-xhigh", "name": "Gemini 4 Neon (XHigh)", "description": "Google Gemini via Antigravity"},
                    {"modelId": "gemini-4-neon-medium", "name": "Gemini 4 Neon (Medium)", "description": "Google Gemini via Antigravity"},
                    {"modelId": "gemini-4-neon-low", "name": "Gemini 4 Neon (Low)", "description": "Google Gemini via Antigravity"},
                    {"modelId": "orchestrator-neon", "name": "Orchestrator (Neon)", "description": "Antigravity orchestrator"},
                ],
            },
            "configOptions": [
                {"id": "thinking_level", "category": "thought_level", "options": [
                    {"value": "low"}, {"value": "medium"}, {"value": "high"},
                ]},
            ],
        }})
    elif method == "session/set_model":
        current_model = params.get("modelId", current_model)
        send({"jsonrpc": "2.0", "id": req_id, "result": {}})
    elif method == "session/set_config_option":
        send({"jsonrpc": "2.0", "id": req_id, "result": {}})
    elif method == "session/prompt":
        prompt_text = " ".join(p.get("text", "") for p in params.get("prompt", []) if p.get("type") == "text")
        mcps = os.environ.get("FAKE_AGY_LAST_MCPS", "")
        perm_outcome = "none"
        if prompt_text.rstrip().endswith("ask-perm"):
            perm_req_id += 1
            send({"jsonrpc": "2.0", "id": perm_req_id, "method": "session/request_permission", "params": {
                "sessionId": "acp-sess-1",
                "toolCall": {"toolCallId": "tc-p", "title": "ls", "rawInput": {"CommandLine": "ls"}},
                "options": [
                    {"optionId": "opt-allow", "kind": "allow_once", "name": "Allow once"},
                    {"optionId": "opt-reject", "kind": "reject_once", "name": "Reject once"},
                ],
            }})
            resp_line = sys.stdin.readline()
            resp = json.loads(resp_line)
            outcome = resp.get("result", {}).get("outcome", {})
            perm_outcome = outcome.get("optionId", outcome.get("outcome", "unknown"))
        send({"jsonrpc": "2.0", "method": "session/update", "params": {
            "sessionId": "acp-sess-1",
            "update": {"sessionUpdate": "agent_thought_chunk", "content": {"type": "text", "text": "thinking-step"}},
        }})
        send({"jsonrpc": "2.0", "method": "session/update", "params": {
            "sessionId": "acp-sess-1",
            "update": {"sessionUpdate": "tool_call", "toolCallId": "tc-1", "kind": "execute", "title": "ls", "rawInput": {"CommandLine": "ls"}},
        }})
        send({"jsonrpc": "2.0", "method": "session/update", "params": {
            "sessionId": "acp-sess-1",
            "update": {"sessionUpdate": "tool_call_update", "toolCallId": "tc-1", "status": "completed", "rawOutput": "file1.txt\n"},
        }})
        send({"jsonrpc": "2.0", "method": "session/update", "params": {
            "sessionId": "acp-sess-1",
            "update": {"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": f"AGY_REPLY({current_model};mcps={mcps};flags={','.join(flags)};cwd={current_cwd};pid={pid};perm={perm_outcome}): {prompt_text}"}},
        }})
        send({"jsonrpc": "2.0", "id": req_id, "result": {"stopReason": "end_turn"}})
"""


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def request(port, token, method, path, body=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    headers = {"Authorization": f"Bearer {token}"}
    payload = None
    if body is not None:
        headers["Content-Type"] = "application/json"
        payload = json.dumps(body)
    conn.request(method, path, body=payload, headers=headers)
    res = conn.getresponse()
    raw = res.read().decode("utf-8", errors="replace")
    conn.close()
    return res.status, raw


with tempfile.TemporaryDirectory(prefix="nubols-agy-") as tmp:
    root = Path(tmp)
    fake_agy = root / "agy"
    fake_agy.write_text(FAKE_AGY)
    fake_agy.chmod(fake_agy.stat().st_mode | stat.S_IXUSR)
    auth_file = root / "authed"
    state = root / "state"
    work = root / "work"
    state.mkdir()
    work.mkdir()
    port = free_port()
    token = "agy-test-token"
    (state / "config.json").write_text(json.dumps({"port": port, "http_token": token}))
    (state / "hooks.json").write_text(json.dumps({
        "hooks": [{
            "name": "agy-ping",
            "event": "webhook",
            "path": "/webhook/agy-ping",
            "default": True,
            "prompt": "hook-arrived-marker",
        }]
    }))
    (state / "mcp.json").write_text(json.dumps({
        "servers": [{"name": "demo-mcp", "command": ["echo", "mcp"]}],
    }))
    env = dict(os.environ)
    env.update({
        "NUBOLS_DIR": str(state),
        "NUBOLS_WORKSPACE": str(work),
        "NUBOLS_HTTP_TOKEN": token,
        "NUBOLS_ANTIGRAVITY_CLI": str(fake_agy),
        "FAKE_AGY_AUTH_FILE": str(auth_file),
    })
    server = subprocess.Popen(
        [binary, "--serve"],
        cwd=str(work),
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    try:
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                status, _ = request(port, token, "GET", "/health/ready")
                if status == 200:
                    break
            except OSError:
                pass
            time.sleep(0.05)
        else:
            raise AssertionError("server did not become ready")

        # 1. Signed out before login
        status, body = request(port, token, "GET", "/auth/antigravity?refresh=1")
        assert status == 200, (status, body)
        data = json.loads(body)
        assert data["status"] == "signed_out" and not data["authenticated"], data

        # 2. Terminal login via POST /auth/antigravity
        status, body = request(port, token, "POST", "/auth/antigravity", {"rows": 24, "columns": 80, "term": "xterm-256color"})
        assert status == 201, (status, body)
        deadline = time.time() + 10
        while time.time() < deadline:
            status, body = request(port, token, "GET", "/auth/antigravity?refresh=1")
            data = json.loads(body)
            if data.get("status") == "connected":
                break
            time.sleep(0.1)
        assert data["status"] == "connected" and data["authenticated"], data

        # 3. Model discovery collapses effort variants into one model with reasoning_efforts
        status, body = request(port, token, "GET", "/models")
        assert status == 200, (status, body)
        listed = json.loads(body)
        by_slug = {m["slug"]: m for m in listed["models"]}
        assert "antigravity/gemini-4-neon" in by_slug, by_slug
        assert by_slug["antigravity/gemini-4-neon"]["display_name"] == "Gemini 4 Neon", by_slug["antigravity/gemini-4-neon"]
        assert by_slug["antigravity/gemini-4-neon"]["reasoning_efforts"] == ["low", "medium", "high", "xhigh"], by_slug["antigravity/gemini-4-neon"]
        assert "antigravity/orchestrator-neon" in by_slug, by_slug
        assert "antigravity/gemini-4-neon-high" not in by_slug, by_slug

        # 4. Streaming turn resolves (base model, effort) to the exact ACP modelId
        status, body = request(port, token, "PUT", "/frontend/models/default", {
            "provider": "antigravity",
            "url": "",
            "model": "antigravity/gemini-4-neon",
            "effort": "high",
        })
        assert status == 200, (status, body)
        status, body = request(port, token, "POST", "/chat/agy-chat", {"message": "hello-acp"})
        assert status == 200, (status, body)
        assert "AGY_REPLY(gemini-4-neon-high;mcps=demo-mcp,nubols;flags=;" in body and "hello-acp" in body, body
        assert "thinking-step" in body, body
        assert '"type":"tool_call"' in body and '"type":"tool_result"' in body, body
        import re
        m1 = re.search(r"pid=(\d+)", body)
        assert m1, body
        pid1 = m1.group(1)

        # 5. Changing /cwd mid-chat reuses the same warm agy process and creates a fresh ACP session in the new cwd
        subdir = work / "subproj"
        subdir.mkdir()
        status, body = request(port, token, "PUT", "/chat/agy-chat/cwd", {"path": str(subdir)})
        assert status == 200, (status, body)
        status, body = request(port, token, "POST", "/chat/agy-chat", {"message": "after-cwd"})
        assert status == 200, (status, body)
        assert f"cwd={subdir};pid={pid1};" in body and "after-cwd" in body, body
        assert "hello-acp" in body, f"expected history rehydration after cwd change: {body}"

        # 6. Default mode bridges session/request_permission through POST /chat/:name/input
        import threading
        perm_result = {}
        def run_perm_turn():
            perm_result["res"] = request(port, token, "POST", "/chat/agy-chat", {"message": "ask-perm"})
        t = threading.Thread(target=run_perm_turn)
        t.start()
        deadline = time.time() + 10
        answered = False
        while time.time() < deadline:
            st, rbody = request(port, token, "GET", "/runs")
            if st == 200:
                runs = json.loads(rbody)
                items = runs.get("runs", runs) if isinstance(runs, dict) else runs
                for r in items:
                    if r.get("chat") == "agy-chat" and r.get("status") == "needs_input":
                        assert r.get("input_options") == ["Allow once", "Yes, and auto-accept for this turn", "Reject once"], r
                        ast, abody = request(port, token, "POST", "/chat/agy-chat/input", {"id": r["id"], "choice": 0})
                        assert ast == 200, (ast, abody)
                        answered = True
                        break
            if answered:
                break
            time.sleep(0.05)
        t.join(timeout=10)
        assert answered, "expected needs_input permission prompt in default mode"
        st, body = perm_result["res"]
        assert st == 200 and "perm=opt-allow" in body, (st, body)

        # 7. Sandbox mode restarts agy with --sandbox
        status, body = request(port, token, "PUT", "/chat/agy-chat/security-mode", {"mode": "sandbox"})
        assert status == 200, (status, body)
        status, body = request(port, token, "POST", "/chat/agy-chat", {"message": "in-sandbox"})
        assert status == 200, (status, body)
        assert "flags=--sandbox;" in body and "in-sandbox" in body, body

        # 8. Full mode restarts agy with --dangerously-skip-permissions and auto-approves permissions
        status, body = request(port, token, "PUT", "/chat/agy-chat/security-mode", {"mode": "full"})
        assert status == 200, (status, body)
        status, body = request(port, token, "POST", "/chat/agy-chat", {"message": "ask-perm"})
        assert status == 200, (status, body)
        assert "flags=--dangerously-skip-permissions;" in body and "perm=opt-allow" in body, body

        # 9. Webhook hooks (role=event) reach ACP on both fresh and warm sessions
        status, body = request(port, token, "POST", "/webhook/agy-ping", {"ok": True})
        assert status in (200, 202), (status, body)
        deadline = time.time() + 10
        hook_replied = False
        while time.time() < deadline:
            st, raw = request(port, token, "GET", "/chat/default")
            if st == 200:
                msgs = json.loads(raw).get("messages", [])
                seen_hook = False
                for m in msgs:
                    if m.get("role") == "event" and m.get("hook") == "agy-ping":
                        seen_hook = True
                    elif seen_hook and m.get("role") == "assistant" and "hook-arrived-marker" in m.get("content", ""):
                        hook_replied = True
                        break
            if hook_replied:
                break
            time.sleep(0.05)
        assert hook_replied, "expected webhook hook event to reach Antigravity ACP session"

        print("PASS: Antigravity ACP auth, model discovery, cwd, security modes, hooks, and permission bridging")
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
