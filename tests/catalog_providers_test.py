#!/usr/bin/env python3
"""OpenRouter and Ollama: discovery, keys, routing, context windows and cost."""
import http.server
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from nubols_home import write_config


class Fixture(http.server.BaseHTTPRequestHandler):
    """Serves /models and streaming /chat/completions for one fake provider."""

    def log_message(self, *_):
        pass

    def respond(self, status, body, content_type="application/json"):
        data = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        self.server.requests.append(("GET", self.path, self.headers.get("Authorization"), None))
        if self.path.endswith("/models"):
            self.respond(200, json.dumps({"data": self.server.models}))
        else:
            self.respond(404, "{}")

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append(("POST", self.path, self.headers.get("Authorization"), body))
        if self.path == "/api/show":
            # Ollama's own API: the Modelfile's num_ctx and the trained maximum.
            self.respond(200, json.dumps({"parameters": "stop \"<|eot|>\"\nnum_ctx                        32768",
                                          "model_info": {"llama.context_length": 131072}}))
            return
        usage = {"prompt_tokens": 12, "completion_tokens": 3, "total_tokens": 15, **self.server.usage_extra}
        stream = "".join("data: " + json.dumps(item) + "\n\n" for item in [
            {"choices": [{"delta": {"content": self.server.reply}, "finish_reason": "stop"}]},
            {"choices": [], "usage": usage},
        ]) + "data: [DONE]\n\n"
        self.respond(200, stream, "text/event-stream")


def serve(models, reply, usage_extra=None):
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Fixture)
    server.requests, server.models, server.reply, server.usage_extra = [], models, reply, usage_extra or {}
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, f"http://127.0.0.1:{server.server_port}"


binary = str(Path(sys.argv[1]).resolve())
openrouter, openrouter_base = serve(
    [{"id": "anthropic/claude-test", "name": "Anthropic: Claude Test", "context_length": 200000}],
    "openrouter-ok", {"cost": 0.0042})
ollama, ollama_base = serve([{"id": "llama-test:3b", "object": "model"}], "ollama-ok")

with tempfile.TemporaryDirectory(prefix="nubols-catalog-") as directory:
    root = Path(directory)
    env = {k: v for k, v in os.environ.items() if not k.startswith("NUBOLS_")}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH="0", NUBOLS_OPENROUTER_BASE_URL=openrouter_base + "/api/v1",
               NUBOLS_OLLAMA_BASE_URL=ollama_base + "/v1", NUBOLS_OPENCODE_GO_BASE_URL="http://127.0.0.1:1",
               NUBOLS_API_KEY="generic-key-must-not-leak")

    def batch(provider, model, name, extra_env=None):
        state, workspace = root / f"{name}-state", root / name
        state.mkdir()
        workspace.mkdir()
        write_config(state / 'config.json', json.dumps({"provider": provider, "model": model, "auto_summarize": False}))
        proc = subprocess.run([binary, "--nubols-dir", state, "--workspace", workspace, "--batch", "Say hello",
                               "--output", "json"], cwd=workspace, env={**env, **(extra_env or {})},
                              text=True, capture_output=True, timeout=30)
        assert proc.stdout, (proc.returncode, proc.stderr[-2000:])
        return json.loads(proc.stdout)

    # OpenRouter: bearer key from the environment, reported cost recorded.
    result = batch("openrouter", "anthropic/claude-test", "openrouter", {"NUBOLS_OPENROUTER_API_KEY": "or-key"})
    assert result["status"] == "completed" and result["text"].strip() == "openrouter-ok", result
    chat = [r for r in openrouter.requests if r[0] == "POST"][-1]
    assert chat[1] == "/api/v1/chat/completions" and chat[2] == "Bearer or-key", chat[:3]
    assert chat[3]["model"] == "anthropic/claude-test", chat[3]
    assert abs(result["usage"]["estimated_api_cost"] - 0.0042) < 1e-9, result["usage"]

    # Ollama: no key at all (the generic key never leaks), free as a local model.
    result = batch("ollama", "llama-test:3b", "ollama")
    assert result["status"] == "completed" and result["text"].strip() == "ollama-ok", result
    chat = [r for r in ollama.requests if r[0] == "POST"][-1]
    assert chat[1] == "/v1/chat/completions" and chat[2] is None, chat[:3]
    assert result["usage"]["priced_requests"] == 1 and result["usage"]["estimated_api_cost"] == 0, result["usage"]

    # Ollama's served window comes from num_ctx, not the model's trained maximum.
    state = root / "doctor-state"
    state.mkdir()
    write_config(state / 'config.json', json.dumps({"provider": "ollama", "model": "llama-test:3b"}))
    proc = subprocess.run([binary, "--doctor", "--output", "json", "--nubols-dir", state, "--workspace", root],
                          env=env, text=True, capture_output=True, timeout=30)
    window = {c["name"]: c for c in json.loads(proc.stdout)["checks"]}["Context window"]
    assert window["detail"] == "32768 tokens (ollama num_ctx)", window
    assert [r for r in ollama.requests if r[1] == "/api/show"][-1][3] == {"model": "llama-test:3b"}

    # Without an OpenRouter key, the generic NUBOLS_API_KEY is never sent there.
    batch("openrouter", "anthropic/claude-test", "openrouter-no-key")
    assert [r for r in openrouter.requests if r[0] == "POST"][-1][2] is None, "no generic key sent to OpenRouter"

    # The HTTP catalog lists both providers, records OpenRouter's window, and
    # reports Ollama's reachability; a saved key replaces the environment key.
    state = root / "http-state"
    state.mkdir()
    write_config(state / 'config.json', json.dumps({"provider": "ollama", "model": "llama-test:3b", "auto_summarize": False}))
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    process = subprocess.Popen([binary, "--serve", "--workspace", root, "--nubols-dir", state],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                               env={**env, "NUBOLS_HTTP_TOKEN": "t", "NUBOLS_HTTP_PORT": str(port)})
    try:
        def request(path, data=None, method=None):
            return urllib.request.urlopen(urllib.request.Request(
                f"http://127.0.0.1:{port}{path}", data=data, method=method,
                headers={"Authorization": "Bearer t", "Content-Type": "application/json"}), timeout=10)
        for _ in range(100):
            try:
                with request("/health/ready"):
                    break
            except OSError:
                time.sleep(0.05)
        with request("/auth/ollama") as response:
            status = json.load(response)
            assert status["available"] and status["models"] == 1 and status["base_url"] == ollama_base + "/v1", status
        with request("/auth/openrouter") as response:
            assert json.load(response) == {"authenticated": False, "stored": False}
        with request("/auth/openrouter", json.dumps({"api_key": "or-saved"}).encode()) as response:
            assert json.load(response)["stored"]
        assert json.loads((state / "oauth" / "openrouter.json").read_text())["api_key"] == "or-saved"
        assert (state / "oauth" / "openrouter.json").stat().st_mode & 0o777 == 0o600
        with request("/models") as response:
            catalog = json.load(response)
        slugs = {m["slug"]: m for m in catalog["models"]}
        assert "openrouter/anthropic/claude-test" in slugs and "ollama/llama-test:3b" in slugs, list(slugs)
        assert slugs["openrouter/anthropic/claude-test"]["display_name"] == "Anthropic: Claude Test"
        configured = {p["id"]: p["configured"] for p in catalog["providers"]}
        assert configured["openrouter"] and configured["ollama"], configured
        assert [r for r in openrouter.requests if r[0] == "GET"][-1][2] == "Bearer or-saved", "saved key wins"
        with request("/auth/openrouter", method="DELETE"):
            pass
        assert not (state / "oauth" / "openrouter.json").exists()
    finally:
        process.terminate()
        process.wait(timeout=10)

    # Ollama that is not running lists nothing and reports no error.
    stopped = {**env, "NUBOLS_OLLAMA_BASE_URL": "http://127.0.0.1:1/v1"}
    state = root / "stopped-state"
    state.mkdir()
    write_config(state / 'config.json', "{}")
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    process = subprocess.Popen([binary, "--serve", "--workspace", root, "--nubols-dir", state],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                               env={**stopped, "NUBOLS_HTTP_TOKEN": "t", "NUBOLS_HTTP_PORT": str(port)})
    try:
        for _ in range(100):
            try:
                with request("/health/ready"):
                    break
            except OSError:
                time.sleep(0.05)
        with request("/auth/ollama") as response:
            status = json.load(response)
            assert not status["available"] and "error" not in status, status
        with request("/models") as response:
            catalog = json.load(response)
            assert not [m for m in catalog["models"] if m["provider"] == "ollama"], catalog
            assert not [w for w in catalog["warnings"] if w.startswith("Ollama")], catalog["warnings"]
    finally:
        process.terminate()
        process.wait(timeout=10)

openrouter.shutdown()
ollama.shutdown()
print("PASS: OpenRouter and Ollama discovery, keys, routing and cost")
