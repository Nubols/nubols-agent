#!/usr/bin/env python3
"""A fake `claude` for Nubols' tests.

It answers `auth status`, the model list, and stream-json sessions in which
the "model" calls Nubols' tools through Nubols' MCP server (control
requests on stdout, answers on stdin), as Claude Code does.

Environment: CLAUDE_AUTH_FIXTURE (sign-in method), CLAUDE_TOOL_FIXTURE (call
read_file before answering), CLAUDE_EXPIRED_FIXTURE (rejected credentials),
CLAUDE_REFUSAL_FIXTURE (the first model declines and another takes over),
CLAUDE_SESSION_LOG (a file where each process notes the turns it served).
"""
import json
import os
import stat
import sys
import time

# Claude Code 2.1.333 exits successfully without output when stdout is a
# regular file, so Nubols must read it through a pipe.
if stat.S_ISREG(os.fstat(1).st_mode):
    sys.exit(0)

method = os.environ.get("CLAUDE_AUTH_FIXTURE", "claude.ai")
args = sys.argv[1:]

if args == ["auth", "status", "--json"]:
    print(json.dumps({"loggedIn": method != "signed_out", "authMethod": method}))
    sys.exit(1 if method == "signed_out" else 0)

if "--system-prompt-file" not in args:
    # The model list: an initialize request with no session behind it.
    init = json.loads(sys.stdin.read())
    assert init["type"] == "control_request" and init["request"]["subtype"] == "initialize"
    print(json.dumps({"type": "control_response", "response": {"request_id": init["request_id"], "subtype": "success",
          "response": {"models": [
              {"value": "default", "resolvedModel": "claude-opus-5-5"},
              {"value": "opus", "resolvedModel": "claude-opus-5-5", "displayName": "Opus"},
              {"value": "sonnet", "resolvedModel": "claude-sonnet-5-5", "displayName": "Sonnet"},
              {"value": "haiku", "resolvedModel": "claude-haiku-5-5", "displayName": "Haiku",
               "description": "Haiku 5.5 · Fastest for quick answers"},
              {"value": "claude-fable-5-2[1m]", "resolvedModel": "claude-fable-5-2", "displayName": "Fable",
               "description": "Fable 5.2 · Most capable"},
          ]}}}))
    sys.exit(0)

# A session. Nubols' tools come through its MCP server; Claude Code's own
# tools, settings and the old text call format are all off.
assert args[args.index("--tools") + 1] == "" and "--no-session-persistence" in args
assert args[args.index("--input-format") + 1] == "stream-json" and "--include-partial-messages" in args
assert "--safe-mode" not in args and "--max-turns" not in args and "--print" not in args, args
assert args[args.index("--allowedTools") + 1] == "mcp__nubols__*" and "--strict-mcp-config" in args
system = open(args[args.index("--system-prompt-file") + 1]).read()
assert "## Available Tools" not in system and "<tool_call>" not in system, system[-500:]
servers = json.loads(args[args.index("--mcp-config") + 1])["mcpServers"]

log_path = os.environ.get("CLAUDE_SESSION_LOG")


def note(text):
    if log_path:
        with open(log_path, "a") as log:
            log.write(f"{os.getpid()} {text}\n")


note("cwd " + os.getcwd())
if "## Working directory" in system:
    assert os.getcwd() in system, "session prompt and Claude process directory disagree"

trace_path = os.environ.get("CLAUDE_FIXTURE_TRACE")


def trace(direction, item):
    if trace_path:
        with open(trace_path, "a") as trace_file:
            trace_file.write(f"{direction} {json.dumps(item)[:300]}\n")


def out(item):
    trace(">", item)
    print(json.dumps(item), flush=True)


queued = []


def read_stdin():
    line = sys.stdin.readline()
    if not line:
        sys.exit(0)
    trace("<", json.loads(line))
    return json.loads(line)


def read():
    """The next message, including ones that arrived while waiting for an answer."""
    return queued.pop(0) if queued else read_stdin()


requests = [0]


def ask(request):
    """A control request to Nubols; returns its response."""
    requests[0] += 1
    request_id = f"fixture_{requests[0]}"
    out({"type": "control_request", "request_id": request_id, "request": request})
    while True:
        message = read_stdin()
        if message.get("type") == "control_response" and message["response"]["request_id"] == request_id:
            assert message["response"]["subtype"] == "success", message
            return message["response"]["response"]
        queued.append(message)


def mcp(name, params=None, rpc_id=None):
    message = {"jsonrpc": "2.0", "method": name}
    if params is not None:
        message["params"] = params
    if rpc_id is not None:
        message["id"] = rpc_id
    return ask({"subtype": "mcp_message", "server_name": "nubols", "message": message})["mcp_response"]


def stream(kind, **data):
    out({"type": "stream_event", "event": {"type": kind, **data}})


def reply(text, usage, tool=None):
    """One model message, streamed as Claude Code streams it."""
    stream("message_start", message={"model": "claude-fixture-default", "usage": {**usage, "output_tokens": 1}})
    for piece in [text[i:i + 4] for i in range(0, len(text), 4)]:
        stream("content_block_delta", index=0, delta={"type": "text_delta", "text": piece})
    if tool:
        stream("content_block_start", index=1, content_block={"type": "tool_use", **tool, "input": {}})
    stream("message_delta", delta={"stop_reason": "tool_use" if tool else "end_turn"},
           usage={"output_tokens": usage.get("output_tokens", 0)})
    stream("message_stop")
    content = ([{"type": "text", "text": text}] if text else []) + ([{"type": "tool_use", **tool}] if tool else [])
    out({"type": "assistant", "message": {"role": "assistant", "content": content}})


def result(text, usage, **extra):
    out({"type": "result", "subtype": "success", "is_error": False, "result": text, "usage": usage, **extra})


init = read()
assert init["type"] == "control_request" and init["request"]["subtype"] == "initialize", init
if "nubols" in servers:
    assert servers["nubols"] == {"type": "sdk", "name": "nubols"} and init["request"]["sdkMcpServers"] == ["nubols"]
    started = mcp("initialize", {"protocolVersion": "2025-11-25", "capabilities": {}}, rpc_id=0)
    assert started["result"]["serverInfo"]["name"] == "nubols", started
    mcp("notifications/initialized")
    listed = mcp("tools/list", rpc_id=1)["result"]["tools"]
    names = {tool["name"] for tool in listed}
    assert {"read_file", "bash", "terminal"} <= names, names
    assert all(len(tool["description"]) <= 2048 for tool in listed)
out({"type": "control_response", "response": {"subtype": "success", "request_id": init["request_id"], "response": {}}})

tool_calls = 0
seen_images = 0
while True:
    message = read()
    if message.get("type") != "user":
        continue
    content = message["message"]["content"]
    if isinstance(content, list):
        images = [block for block in content if block.get("type") == "image"]
        for image in images:
            import base64
            assert image["source"]["type"] == "base64"
            assert image["source"]["media_type"] == "image/png"
            assert base64.b64decode(image["source"]["data"]).startswith(b"\x89PNG\r\n\x1a\n")
        seen_images += len(images)
        note("images " + str(len(images)))
        text = "\n\n".join(block["text"] for block in content if block.get("type") == "text")
    else:
        text = content
    note("turn " + text.splitlines()[0][:60])
    if "Still see attached" in text:
        assert seen_images > 0, "Claude was sent a filename but no image blocks"
    if os.environ.get("CLAUDE_EXPIRED_FIXTURE"):
        out({"type": "result", "subtype": "success", "is_error": True,
             "result": "Failed to authenticate. API Error: 401 OAuth access token is invalid."})
        sys.exit(1)
    out({"type": "rate_limit_event", "rate_limit_info": {"status": "allowed", "unifiedWindows": {
        "five_hour": {"utilization": 0.25, "resetsAt": int(time.time()) + 18000},
        "seven_day": {"utilization": 0.5, "resetsAt": int(time.time()) + 604800},
    }}})
    # Claude Code reports cached input separately and the model's window in modelUsage.
    cached = {"input_tokens": 1, "output_tokens": 1, "cache_read_input_tokens": 100, "cache_creation_input_tokens": 50}
    if "NOTICE_TEST" in text and os.environ.get("CLAUDE_NOTICE_FIXTURE"):
        call_id = "toolu_notice"
        stream("message_start", message={"usage": cached})
        reply("Starting work.", cached, {"id": call_id, "name": "mcp__nubols__bash", "input": {"cmd": "sleep 1; echo PROBE_CONTENT"}})
        answer = mcp("tools/call", {"name": "bash", "arguments": {"cmd": "sleep 1; echo PROBE_CONTENT"},
                                  "_meta": {"claudecode/toolUseId": call_id}}, rpc_id=11)["result"]
        assert "Hi from the sender" in json.dumps(answer), answer
        mcp("tools/list", rpc_id=12)
        assert not queued, "A session notice incorrectly became a second Claude user turn"
        reply("notice-ok", cached)
        result("notice-ok", cached)
        continue
    if os.environ.get("CLAUDE_REFUSAL_FIXTURE"):
        assert "CLAUDE_CODE_DISABLE_REFUSAL_FALLBACK" not in os.environ
        # The refused message already asked for a tool: Nubols must not run it.
        refused = {"type": "tool_use", "id": "toolu_refused", "name": "mcp__nubols__bash",
                   "input": {"cmd": "touch refused-call-ran"}}
        stream("message_start", message={"model": "claude-first", "usage": cached})
        out({"type": "assistant", "uuid": "refused-1", "message": {"role": "assistant", "content": [refused]}})
        if os.environ["CLAUDE_REFUSAL_FIXTURE"] == "client":
            stream("message_delta", delta={"stop_reason": "refusal"}, usage={"output_tokens": 1})
            stream("message_stop")
            stream("message_start", message={"model": "claude-second", "usage": cached})
        call = {"type": "tool_use", "id": "toolu_kept", "name": "mcp__nubols__read_file", "input": {"path": "probe.txt"}}
        out({"type": "assistant", "uuid": "kept-1", "supersedes": ["refused-1"],
             "message": {"role": "assistant", "content": [call]}})
        answer = mcp("tools/call", {"name": "read_file", "arguments": call["input"],
                                    "_meta": {"claudecode/toolUseId": call["id"]}}, rpc_id=30)["result"]
        assert "PROBE_CONTENT" in answer["content"][0]["text"], answer
        out({"type": "system", "subtype": "model_refusal_fallback", "trigger": "refusal", "direction": "retry",
             "scope": "session", "original_model": "claude-first", "fallback_model": "claude-second",
             "retracted_message_uuids": ["refused-1"], "content": ""})
        stream("message_start", message={"model": "claude-second", "usage": cached})
        stream("content_block_delta", index=0, delta={"type": "text_delta", "text": "fallback-ok"})
        stream("message_delta", delta={"stop_reason": "end_turn"}, usage={"output_tokens": 1})
        result("fallback-ok", cached)
        continue
    if os.environ.get("CLAUDE_TOOL_FIXTURE"):
        # The call is answered in this same process, never by a restart.
        assert "<tool_result" not in text, text
        tool_calls += 1
        call_id = f"toolu_fixture_{tool_calls}"
        # The step makes two requests (one writes the cache, one reads it):
        # its context is one request's input, not both.
        stream("message_start", message={"usage": {**cached, "output_tokens": 1}})
        reply("Reading it.", cached, {"id": call_id, "name": "mcp__nubols__read_file", "input": {"path": "probe.txt"}})
        answer = mcp("tools/call", {"name": "read_file", "arguments": {"path": "probe.txt"},
                                    "_meta": {"claudecode/toolUseId": call_id}}, rpc_id=10 + tool_calls)["result"]
        assert "PROBE_CONTENT" in answer["content"][0]["text"] and not answer["isError"], answer
        # The step's status line rides on its result, never as a user message.
        assert len(answer["content"]) == 2 and "[status]" in answer["content"][1]["text"], answer
        assert "context 151 tokens" in answer["content"][1]["text"], answer["content"][1]["text"]
        # A second call from the same response: Claude Code emits its block as
        # its own assistant line and asks for it after the first result. No new
        # request, so no new step: no status line on this result.
        second_id = call_id + "_b"
        out({"type": "assistant", "message": {"role": "assistant", "content": [
            {"type": "tool_use", "id": second_id, "name": "mcp__nubols__list_files", "input": {"path": "."}}]}})
        answer = mcp("tools/call", {"name": "list_files", "arguments": {"path": "."},
                                    "_meta": {"claudecode/toolUseId": second_id}}, rpc_id=20 + tool_calls)["result"]
        assert "probe.txt" in answer["content"][0]["text"] and len(answer["content"]) == 1, answer
        reply("tool-ok", cached)
        result("Reading it.tool-ok", cached, modelUsage={"claude-sonnet-5-5": {"contextWindow": 1000000}})
        continue
    answer = "second-ok" if text.startswith("Second turn") else "claude-ok"
    reply(answer, {"input_tokens": 12, "output_tokens": 3})
    result(answer, {"input_tokens": 12, "output_tokens": 3}, total_cost_usd=0.0123)
