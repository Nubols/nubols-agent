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
        prompt_text = params.get("prompt", [{}])[0].get("text", "")
        mcps = os.environ.get("FAKE_AGY_LAST_MCPS", "")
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
            "update": {"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": f"AGY_REPLY({current_model};mcps={mcps}): {prompt_text}"}},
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
        assert "AGY_REPLY(gemini-4-neon-high;mcps=demo-mcp):" in body and "hello-acp" in body, body
        assert "thinking-step" in body, body
        assert '"type":"tool_call"' in body and '"type":"tool_result"' in body, body
        print("PASS: Antigravity ACP auth, model discovery, and streaming turn")
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
