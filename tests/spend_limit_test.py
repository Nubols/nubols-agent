#!/usr/bin/env python3
"""Dollar limits: --max-cost for batch jobs, run_max_cost_usd per run and
daily_max_cost_usd per day, all using the cost the provider reports."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from nubols_home import write_config


class Provider(http.server.BaseHTTPRequestHandler):
    """OpenRouter-style fake: every reply calls list_files and costs $0.30."""

    def log_message(self, *_):
        pass

    def do_GET(self):
        self.reply(200, json.dumps({"data": []}), "application/json")

    def do_POST(self):
        json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.posts += 1
        call = {"index": 0, "id": f"call_{self.server.posts}", "type": "function",
                "function": {"name": "list_files", "arguments": json.dumps({"path": "."})}}
        chunks = [{"choices": [{"delta": {"tool_calls": [call]}, "finish_reason": "tool_calls"}]},
                  {"choices": [], "usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15, "cost": 0.30}}]
        self.reply(200, "".join("data: " + json.dumps(c) + "\n\n" for c in chunks) + "data: [DONE]\n\n", "text/event-stream")

    def reply(self, status, body, kind):
        data = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Provider)
server.posts = 0
threading.Thread(target=server.serve_forever, daemon=True).start()
binary = str(Path(sys.argv[1]).resolve())

with tempfile.TemporaryDirectory(prefix="nubols-spend-") as directory:
    root = Path(directory)
    env = {k: v for k, v in os.environ.items() if not k.startswith("NUBOLS_")}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH="0", NUBOLS_OPENROUTER_API_KEY="key",
               NUBOLS_OPENROUTER_BASE_URL=f"http://127.0.0.1:{server.server_port}/api/v1")

    def batch(name, config, *flags):
        state, workspace = root / f"{name}-state", root / name
        state.mkdir(exist_ok=True)
        workspace.mkdir(exist_ok=True)
        write_config(state / 'config.json', json.dumps({"provider": "openrouter", "model": "vendor/model",
                                                       "auto_summarize": False, **config}))
        before = server.posts
        proc = subprocess.run([binary, "--nubols-dir", state, "--workspace", workspace, "--batch", "List files forever",
                               "--output", "json", *flags], cwd=workspace, env=env, text=True, capture_output=True, timeout=60)
        return json.loads(proc.stdout), proc.returncode, server.posts - before, proc.stderr

    # Batch job cap: two $0.30 requests reach $0.50, so no third request is sent.
    result, code, posts, stderr = batch("job", {}, "--max-cost", "0.5")
    assert code == 1 and result["reason"] == "cost_budget", (code, result)
    assert posts == 2 and abs(result["usage"]["estimated_api_cost"] - 0.6) < 1e-9, (posts, result["usage"])
    assert "spend limit reached" in stderr, stderr

    # Per-run limit from configuration.
    result, code, posts, _ = batch("run", {"run_max_cost_usd": 0.5})
    assert posts == 2, posts
    assert any(e["code"] == "cost_budget" or "run_max_cost_usd" in e["message"] for e in result["errors"]), result

    # Daily limit: the first run spends $0.60, the next one in the same state stops before any request.
    result, code, posts, _ = batch("daily", {"daily_max_cost_usd": 0.5})
    assert posts == 2, posts
    result, code, posts, _ = batch("daily", {"daily_max_cost_usd": 0.5})
    assert posts == 0, posts
    assert any("Daily spend limit" in e["message"] for e in result["errors"]), result

    # Invalid flag values.
    for value in ("0", "-1", "abc"):
        proc = subprocess.run([binary, "--batch", "x", "--max-cost", value], env=env, capture_output=True, text=True)
        assert proc.returncode == 2 and "--max-cost" in proc.stderr, proc.stderr

server.shutdown()
print("PASS: dollar spend limits")
