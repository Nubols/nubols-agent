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
import threading
import time
from pathlib import Path

binary = str(Path(sys.argv[1]).resolve())

FAKE_AGY = r"""#!/usr/bin/env python3
import json
import os
import queue
import sys
import threading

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
with open(os.environ["FAKE_AGY_LAUNCHES"], "a") as started:
    started.write("x")
current_model = "gemini-3-pro"
current_cwd = ""
flags = [a for a in sys.argv[1:] if a in ("--sandbox", "--dangerously-skip-permissions")]
pid = os.getpid()
perm_req_id = 1000

lines = queue.Queue()
def _reader():
    for raw in sys.stdin:
        lines.put(raw)
    lines.put(None)

threading.Thread(target=_reader, daemon=True).start()

while True:
    raw = lines.get()
    if raw is None:
        break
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
            resp_line = lines.get()
            if resp_line is None:
                break
            resp = json.loads(resp_line)
            outcome = resp.get("result", {}).get("outcome", {})
            perm_outcome = outcome.get("optionId", outcome.get("outcome", "unknown"))
        if prompt_text.rstrip().endswith("slow-turn"):
            send({"jsonrpc": "2.0", "method": "session/update", "params": {
                "sessionId": "acp-sess-1",
                "update": {"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "Before tool text."}},
            }})
            send({"jsonrpc": "2.0", "method": "session/update", "params": {
                "sessionId": "acp-sess-1",
                "update": {"sessionUpdate": "tool_call", "toolCallId": "tc-fast", "kind": "execute", "title": "echo ok", "rawInput": {"CommandLine": "echo ok"}},
            }})
            send({"jsonrpc": "2.0", "method": "session/update", "params": {
                "sessionId": "acp-sess-1",
                "update": {"sessionUpdate": "tool_call_update", "toolCallId": "tc-fast", "status": "completed", "rawOutput": "ok\n"},
            }})
            send({"jsonrpc": "2.0", "method": "session/update", "params": {
                "sessionId": "acp-sess-1",
                "update": {"sessionUpdate": "tool_call", "toolCallId": "tc-slow", "kind": "execute", "title": "sleep 30", "rawInput": {"CommandLine": "sleep 30"}},
            }})
            # Wait for session/cancel or release file (for queue test)
            release_file = os.environ.get("FAKE_AGY_RELEASE_FILE", "")
            while True:
                if release_file and os.path.exists(release_file):
                    os.unlink(release_file)
                    send({"jsonrpc": "2.0", "method": "session/update", "params": {
                        "sessionId": "acp-sess-1",
                        "update": {"sessionUpdate": "tool_call_update", "toolCallId": "tc-slow", "status": "completed", "rawOutput": "done\n"},
                    }})
                    send({"jsonrpc": "2.0", "method": "session/update", "params": {
                        "sessionId": "acp-sess-1",
                        "update": {"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "SLOW_DONE"}},
                    }})
                    send({"jsonrpc": "2.0", "id": req_id, "result": {"stopReason": "end_turn"}})
                    break
                try:
                    cancel_line = lines.get(timeout=0.05)
                except queue.Empty:
                    continue
                if cancel_line is None:
                    break
                cancel_line = cancel_line.strip()
                if not cancel_line:
                    continue
                cmsg = json.loads(cancel_line)
                if cmsg.get("method") == "session/cancel":
                    send({"jsonrpc": "2.0", "id": req_id, "result": {"stopReason": "cancelled"}})
                    break
            continue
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
        turn_usage = {"inputTokens": 2291, "outputTokens": 18, "cachedReadTokens": 10186, "cachedWriteTokens": 0, "thoughtTokens": 16, "totalTokens": 12495}
        send({"jsonrpc": "2.0", "method": "session/update", "params": {
            "sessionId": "acp-sess-1",
            "update": {"sessionUpdate": "usage_update", "used": 9000, "size": 1048576, "_meta": {"antigravity": {"turnUsage": turn_usage}}},
        }})
        send({"jsonrpc": "2.0", "id": req_id, "result": {"stopReason": "end_turn", "usage": turn_usage}})
"""


def live_helpers(root):
    parents = {}
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            stat_line = Path(f"/proc/{entry}/stat").read_text()
            command = Path(f"/proc/{entry}/cmdline").read_bytes()
        except OSError:
            continue
        fields = stat_line.rsplit(")", 1)[1].split()
        parents[int(entry)] = (int(fields[1]), fields[0], command)
    def under(pid):
        while pid in parents:
            pid = parents[pid][0]
            if pid == root:
                return True
        return False
    return sum(1 for pid, (_, state, command) in parents.items()
               if state != "Z" and b"--stdio" in command and b"python" in command and under(pid))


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
    launch_log = Path(tmp) / "launches"
    launches = lambda: len(launch_log.read_text()) if launch_log.exists() else 0
    release_file = Path(tmp) / "release-slow"
    env.update({
        "NUBOLS_DIR": str(state),
        "NUBOLS_WORKSPACE": str(work),
        "NUBOLS_HTTP_TOKEN": token,
        "NUBOLS_ANTIGRAVITY_CLI": str(fake_agy),
        "FAKE_AGY_AUTH_FILE": str(auth_file),
        "FAKE_AGY_RELEASE_FILE": str(release_file),
        "FAKE_AGY_LAUNCHES": str(launch_log),
        "NUBOLS_MODELS_PREFETCH": "0",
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

        # 3b. Requests that arrive during a check share it, and a check alone leaves no process
        def settle(count):
            deadline = time.time() + 10
            while live_helpers(server.pid) != count and time.time() < deadline:
                time.sleep(0.05)
            assert live_helpers(server.pid) == count, (count, live_helpers(server.pid))

        settle(0)
        before = launches()
        threads = [threading.Thread(target=request, args=(port, token, "GET", path))
                   for path in ("/auth/antigravity?refresh=1", "/auth/antigravity", "/models", "/models")]
        threads[0].start()
        while launches() == before:
            time.sleep(0.005)
        for thread in threads[1:]:
            thread.start()
        for thread in threads:
            thread.join(timeout=15)
        assert launches() == before + 1, (before, launches())
        settle(0)

        # 3c. Choosing an Antigravity model for a chat prepares its process; opening the chat again adds none
        status, body = request(port, token, "PUT", "/chat/agy-ready/model", {"model": "antigravity/gemini-4-neon"})
        assert status == 200, (status, body)
        settle(1)
        request(port, token, "GET", "/chat/agy-ready/session?view=settings&opened=1")
        time.sleep(0.3)
        settle(1)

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
        assert '"created_at_ms":' in next(line for line in body.splitlines() if '"type":"tool_call"' in line), body
        # The turn's tokens are recorded, cached input included; the context is
        # what Antigravity says it holds, not the turn's sum.
        saved = json.loads((state / "chats" / "agy-chat.session").read_text())
        assert saved["cumulative_usage"]["prompt_tokens"] == 12477, saved["cumulative_usage"]
        assert saved["cumulative_usage"]["cached_tokens"] == 10186, saved["cumulative_usage"]
        assert saved["cumulative_usage"]["total_tokens"] == 12495, saved["cumulative_usage"]
        assert saved["context_usage"]["usage"]["prompt_tokens"] == 9000, saved["context_usage"]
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

        def all_tool_calls(messages):
            out = []
            for m in messages:
                for tc in m.get("tool_calls", []):
                    out.append(tc)
            return out

        # 10. Completed ACP tool calls persist in GET /chat/:name on disk
        st, raw = request(port, token, "GET", "/chat/agy-chat")
        assert st == 200, (st, raw)
        saved_msgs = json.loads(raw).get("messages", [])
        tcs = all_tool_calls(saved_msgs)
        assert any(tc.get("name") == "bash" and tc.get("result", {}).get("exit_code") == 0 for tc in tcs), saved_msgs

        # 11. STOP mid-turn preserves prior text, completed tools, and marks in-flight tool stopped
        stop_result = {}
        def run_slow_turn():
            stop_result["res"] = request(port, token, "POST", "/chat/agy-chat", {"message": "slow-turn"})
        t2 = threading.Thread(target=run_slow_turn)
        t2.start()
        deadline = time.time() + 10
        cancelled_ok = False
        while time.time() < deadline:
            st, raw = request(port, token, "GET", "/chat/agy-chat")
            if st == 200 and "tc-slow" in raw:
                cst, cbody = request(port, token, "POST", "/chat/agy-chat/cancel")
                assert cst in (200, 202), (cst, cbody)
                cancelled_ok = True
                break
            time.sleep(0.05)
        t2.join(timeout=10)
        assert cancelled_ok, "expected slow-turn tool call to be checkpointed and cancelled"
        st, raw = request(port, token, "GET", "/chat/agy-chat")
        assert st == 200, (st, raw)
        after_stop = json.loads(raw).get("messages", [])
        stop_tcs = all_tool_calls(after_stop)
        assert any(m.get("role") == "assistant" and "Before tool text." in m.get("content", "") for m in after_stop), after_stop
        assert any(tc.get("id") == "tc-fast" and tc.get("result", {}).get("exit_code") == 0 for tc in stop_tcs), after_stop
        assert any(tc.get("id") == "tc-slow" and tc.get("result", {}).get("error") == "Stopped by user" for tc in stop_tcs), after_stop

        # 12. QUEUE while busy runs queued message right after the active turn completes
        q_result = {}
        def run_queue_turn():
            q_result["res"] = request(port, token, "POST", "/chat/agy-chat", {"message": "slow-turn"})
        t3 = threading.Thread(target=run_queue_turn)
        t3.start()
        deadline = time.time() + 10
        queued_ok = False
        while time.time() < deadline:
            st, raw = request(port, token, "GET", "/runs")
            if st == 200 and "agy-chat" in raw:
                qst, qbody = request(port, token, "POST", "/chat/agy-chat/queue", {"message": "queued-after-slow"})
                assert qst in (200, 201, 202), (qst, qbody)
                release_file.write_text("go")
                queued_ok = True
                break
            time.sleep(0.05)
        t3.join(timeout=10)
        assert queued_ok, "expected active run for queue test"
        deadline = time.time() + 10
        queued_replied = False
        while time.time() < deadline:
            st, raw = request(port, token, "GET", "/chat/agy-chat")
            if st == 200 and "AGY_REPLY" in raw and "queued-after-slow" in raw:
                msgs = json.loads(raw).get("messages", [])
                if any(m.get("role") == "assistant" and "queued-after-slow" in m.get("content", "") for m in msgs):
                    queued_replied = True
                    break
            time.sleep(0.05)
        assert queued_replied, "expected queued message to execute after slow ACP turn"
        # Wait for the queued run to clear /runs before starting the steer test
        deadline = time.time() + 5
        while time.time() < deadline:
            st, raw = request(port, token, "GET", "/runs")
            if st == 200 and "agy-chat" not in raw:
                break
            time.sleep(0.05)

        # 13. STEER while busy cuts the running ACP turn and answers the steered message
        steer_result = {}
        def run_steer_turn():
            steer_result["res"] = request(port, token, "POST", "/chat/agy-chat", {"message": "slow-turn"})
        t4 = threading.Thread(target=run_steer_turn)
        t4.start()
        deadline = time.time() + 10
        steered_ok = False
        while time.time() < deadline:
            st, raw = request(port, token, "GET", "/runs")
            if st == 200 and "agy-chat" in raw:
                qst, qbody = request(port, token, "POST", "/chat/agy-chat/queue", {"message": "steered-mid-turn"})
                assert qst in (200, 201, 202), (qst, qbody)
                qid = json.loads(qbody).get("id")
                assert qid, qbody
                sst, sbody = request(port, token, "POST", f"/chat/agy-chat/queue/{qid}/steer")
                assert sst in (200, 202), (sst, sbody)
                steered_ok = True
                break
            time.sleep(0.05)
        t4.join(timeout=10)
        assert steered_ok, "expected active run for steer test"
        st, body = steer_result["res"]
        assert st == 200 and "steered-mid-turn" in body, (st, body)

        print("PASS: Antigravity ACP auth, model discovery, cwd, security modes, hooks, persistence, stop, queue, steer, and permission bridging")
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()

    # An unused process closes by itself
    env.update({"NUBOLS_ANTIGRAVITY_IDLE_SECONDS": "1"})
    server = subprocess.Popen([binary, "--serve"], cwd=str(work), env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                if request(port, token, "GET", "/health/ready")[0] == 200:
                    break
            except OSError:
                pass
            time.sleep(0.05)
        status, body = request(port, token, "POST", "/chat/agy-idle", {"message": "hello"})
        assert status == 200 and "AGY_REPLY" in body, (status, body)
        assert live_helpers(server.pid) >= 1, "expected the chat's process to stay for its next message"
        deadline = time.time() + 10
        while live_helpers(server.pid) and time.time() < deadline:
            time.sleep(0.1)
        assert live_helpers(server.pid) == 0, live_helpers(server.pid)
        status, body = request(port, token, "POST", "/chat/agy-idle", {"message": "again"})
        assert status == 200 and "AGY_REPLY" in body and "again" in body, (status, body)
        # Reading a chat's settings starts nothing; opening the chat does
        deadline = time.time() + 10
        while live_helpers(server.pid) and time.time() < deadline:
            time.sleep(0.1)
        before = launches()
        assert request(port, token, "GET", "/chat/agy-idle/session?view=settings")[0] == 200
        time.sleep(0.5)
        assert launches() == before, (before, launches())
        assert request(port, token, "GET", "/chat/agy-idle/session?view=settings&opened=1")[0] == 200
        deadline = time.time() + 5
        while launches() == before and time.time() < deadline:
            time.sleep(0.05)
        assert launches() == before + 1, (before, launches())
        print("PASS: unused Antigravity processes close, and the chat goes on after")
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
