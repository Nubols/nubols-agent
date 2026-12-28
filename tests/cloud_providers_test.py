"""Verify provider routing and usage with loopback and fake process fixtures."""
import http.server
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import urllib.parse
import urllib.error
from nubols_home import write_config


def event(item):
    return "data: " + json.dumps(item) + "\n\n"


class Fixture(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append((self.path, self.headers.get("Authorization"), body))
        if self.path.endswith("/messages"):
            assert body["model"] == "claude-opus-5-5"
            assert "temperature" not in body and body["output_config"]["effort"] == "high"
            thinking = {"type": "thinking", "thinking": "", "signature": "fixture-signature"}
            stream = event({"type": "message_start", "message": {
                "usage": {"input_tokens": 12, "cache_read_input_tokens": 3, "output_tokens": 0}}})
            if body["messages"][-1]["content"][0]["type"] == "tool_result":
                assert body["messages"][-2]["content"][0] == thinking, body["messages"][-2]["content"]
                assert "fixture file" in body["messages"][-1]["content"][0]["content"]
                block = {"type": "text", "text": "opus-follow-up"}
                stream += event({"type": "content_block_start", "index": 0, "content_block": block})
                reason = "end_turn"
            else:
                assert body["messages"][-1]["role"] == "user"
                assert any(tool["name"] == "read_file" for tool in body["tools"])
                stream += event({"type": "content_block_start", "index": 0,
                                 "content_block": {"type": "thinking", "thinking": "", "signature": ""}})
                stream += event({"type": "content_block_delta", "index": 0,
                                 "delta": {"type": "signature_delta", "signature": thinking["signature"]}})
                stream += event({"type": "content_block_stop", "index": 0})
                stream += event({"type": "content_block_start", "index": 1, "content_block": {
                    "type": "tool_use", "id": "toolu_opus", "name": "read_file", "input": {"path": "fixture.txt"}}})
                stream += event({"type": "content_block_stop", "index": 1})
                reason = "tool_use"
            stream += event({"type": "message_delta", "delta": {"stop_reason": reason}, "usage": {"output_tokens": 2}})
            stream += event({"type": "message_stop"})
        elif self.path.endswith("/responses"):
            stream = event({"type": "response.output_text.delta", "delta": "cloud-ok"})
            stream += event({"type": "response.completed", "response": {
                "usage": {"input_tokens": 12, "output_tokens": 3, "total_tokens": 15}}})
        else:
            stream = event({"choices": [{"delta": {"content": "cloud-ok"}, "finish_reason": "stop"}]})
            stream += event({"choices": [], "usage": {"prompt_tokens": 12, "completion_tokens": 3, "total_tokens": 15}})
            stream += "data: [DONE]\n\n"
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(stream.encode())


def main():
    binary = Path(sys.argv[1]).resolve()
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server, tempfile.TemporaryDirectory() as tmp:
        server.requests = []
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            root = Path(tmp)
            home = root / "home"
            home.mkdir()
            env = {"PATH": os.defpath, "HOME": str(home)}

            def batch(provider, model, name, url=None, credentials=None):
                state, workspace = root / f"{name}-state", root / name
                state.mkdir()
                workspace.mkdir()
                config = {"provider": provider, "model": model, "auto_summarize": False, "api_key": "unrelated-key"}
                if url:
                    config["url"] = url
                (workspace / "probe.txt").write_text("PROBE_CONTENT")
                if provider == "anthropic":
                    config.update(temperature=0.6, reasoning_effort="high")
                    (workspace / "fixture.txt").write_text("fixture file")
                write_config(state / 'config.json', json.dumps(config))
                proc = subprocess.run([binary, "--nubols-dir", state, "--workspace", workspace, "--batch",
                                       "Say hello", "--output", "json"], cwd=workspace,
                                      env={**env, **(credentials or {})}, text=True, capture_output=True, timeout=20)
                return json.loads(proc.stdout)

            base = f"http://127.0.0.1:{server.server_port}"
            cases = [
                ("azure", "project-deployment", "/openai/v1/responses", "AZURE_OPENAI_API_KEY"),
                ("google-vertex", "google/gemini", "/v1/endpoints/openapi/chat/completions", "GOOGLE_VERTEX_ACCESS_TOKEN"),
                ("amazon-bedrock", "openai.gpt-oss", "/v1/chat/completions", "AWS_BEARER_TOKEN_BEDROCK"),
            ]
            for provider, model, path, env_name in cases:
                result = batch(provider, model, provider, base + path, {env_name: provider + "-token"})
                assert result["status"] == "completed" and result["text"].strip() == "cloud-ok", result
                assert result["usage"]["tokens"] == 15 and result["usage"]["subscription_requests"] == 0, result
                actual_path, auth, payload = server.requests[-1]
                assert (actual_path, auth, payload["model"]) == (path, "Bearer " + provider + "-token", model)
                if provider == "azure":
                    assert "reasoning" not in payload
            rejected = batch("amazon-bedrock", "any", "no-credential", base + "/v1/chat/completions")
            assert rejected["status"] == "failed" and len(server.requests) == len(cases), rejected

            tools = root / "bin"
            tools.mkdir()
            for executable, provider, model, path, env_name, mode in [
                ("az", "azure", "deployment", "/openai/v1/responses", "AZURE_OPENAI_AUTH_MODE", "cli"),
                ("gcloud", "google-vertex", "google/gemini", "/v1/endpoints/openapi/chat/completions",
                 "GOOGLE_VERTEX_AUTH_MODE", "adc"),
            ]:
                cli = tools / executable
                cli.write_text("#!/bin/sh\nprintf 'renewed-token\\n'\n")
                cli.chmod(0o700)
                result = batch(provider, model, executable, base + path,
                               {env_name: mode, "PATH": str(tools) + os.pathsep + os.defpath})
                assert result["status"] == "completed", result
                assert server.requests[-1][1] == "Bearer renewed-token"

            opus = batch("anthropic", "claude-opus-5-5", "opus-direct", base + "/v1/messages")
            assert opus["status"] == "completed" and "opus-follow-up" in opus["text"], opus
            assert opus["usage"]["requests"] == 2 and opus["usage"]["tokens"] == 34, opus
            assert "fixture-signature" not in Path(opus["session_path"]).read_text(), opus
            print("PASS: direct Opus 5.5 signed tool continuation and split streaming usage")

            network_requests = len(server.requests)
            cli = root / "claude-fixture"
            fixture = Path(__file__).resolve().parent / "fixtures" / "claude_cli_fixture.py"
            cli.write_text(f'#!/bin/sh\nexec python3 "{fixture}" "$@"\n')
            cli.chmod(0o700)
            result = batch("claude-agent", "sonnet", "claude", credentials={"NUBOLS_CLAUDE_CODE": str(cli)})
            assert result["status"] == "completed" and result["text"].strip() == "claude-ok", result
            assert result["usage"]["tokens"] == 15 and result["usage"]["subscription_requests"] == 1, result
            assert result["usage"]["estimated_api_cost"] == 0, "a plan's notional cost is not counted"

            # Nubols runs the tool Claude asks for and returns its result.
            tooled = batch("claude-agent", "sonnet", "claude-tools", credentials={
                "NUBOLS_CLAUDE_CODE": str(cli), "CLAUDE_TOOL_FIXTURE": "1",
            })
            assert tooled["status"] == "completed" and tooled["text"].strip().endswith("tool-ok"), tooled
            assert tooled["usage"]["input"] == 302 and tooled["usage"]["cached"] == 200, tooled["usage"]
            # Two calls from one response are one request, not two.
            assert tooled["usage"]["requests"] == 2, tooled["usage"]

            # Claude calls Nubols' tools natively: text before the call streams,
            # Nubols runs the call and answers it in the same Claude process.
            assert tooled["text"].strip().startswith("Reading it.") and "<tool_call>" not in tooled["text"], tooled["text"]
            assert not tooled["tool_errors"], tooled["tool_errors"]

            # Another model takes over after a refusal, told by the retried
            # request ("client") or only by Claude Code's notice ("server").
            for lane in ("client", "server"):
                name = "claude-refused-" + lane
                refused = batch("claude-agent", "sonnet", name, credentials={
                    "NUBOLS_CLAUDE_CODE": str(cli), "CLAUDE_REFUSAL_FIXTURE": lane,
                })
                assert refused["status"] == "completed" and refused["text"].strip().endswith("fallback-ok"), refused
                notice = "claude-first declined this request. claude-second continues this chat."
                assert refused["text"].count(notice) == 1, refused["text"]
                assert not (root / name / "refused-call-ran").exists(), "a withdrawn tool call ran"
                recorded = "".join(path.read_text(errors="replace") for path in (root / f"{name}-state").rglob("*") if path.is_file())
                assert '"claude-second"' in recorded, "usage was not recorded under the model that answered"

            key = batch("claude-agent", "sonnet", "claude-key", credentials={
                "NUBOLS_CLAUDE_CODE": str(cli), "CLAUDE_AUTH_FIXTURE": "api-key",
            })
            assert key["status"] == "completed" and key["usage"]["subscription_requests"] == 0, key
            # With an API key, the cost Claude Code reports is the recorded cost.
            assert abs(key["usage"]["estimated_api_cost"] - 0.0123) < 1e-9 and key["usage"]["priced_requests"] == 1, key["usage"]

            expired = batch("claude-agent", "sonnet", "claude-expired", credentials={
                "NUBOLS_CLAUDE_CODE": str(cli), "CLAUDE_EXPIRED_FIXTURE": "1",
            })
            assert expired["status"] == "failed" and "claude auth login" in json.dumps(expired["errors"]), expired

            # A fake CLI exercises the same HTTP contract the Desktop provider card uses.
            for method, config, expected, managed in [
                ("claude.ai", str(cli), "connected", False),
                ("signed_out", str(cli), "signed_out", False),
                ("claude.ai", str(root / "absent-claude"), "missing", False),
                ("claude.ai", str(cli), "connected", True),
            ]:
                state = root / ("http-" + expected + ("-managed" if managed else ""))
                with socket.socket() as sock:
                    sock.bind(("127.0.0.1", 0))
                    port = sock.getsockname()[1]
                state.mkdir()
                write_config(state / 'config.json', json.dumps({
                    "provider": "claude-agent", "model": "" if managed else "sonnet", "auto_summarize": False,
                }))
                process = subprocess.Popen([binary, "--serve", "--workspace", root, "--nubols-dir", state],
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env={
                        **env, "NUBOLS_HTTP_TOKEN": "claude-test", "NUBOLS_HTTP_PORT": str(port),
                        "NUBOLS_CLAUDE_CODE": config, "CLAUDE_AUTH_FIXTURE": method,
                        "CLAUDE_SESSION_LOG": str(state / "claude-sessions.log"),
                        **({"NUBOLS_RUNTIME_METADATA": '{"kind":"managed_workspace"}'} if managed else {}),
                    })
                try:
                    def request(path, data=None, method=None):
                        return urllib.request.urlopen(urllib.request.Request(
                            f"http://127.0.0.1:{port}{path}", data=data, method=method,
                            headers={"Authorization": "Bearer claude-test", "Content-Type": "application/json"}), timeout=10)
                    for _ in range(100):
                        try:
                            with request("/health/ready"):
                                break
                        except OSError:
                            time.sleep(0.05)
                    with request("/auth/claude") as response:
                        assert json.load(response) == {"authenticated": expected == "connected", "status": expected}
                    if managed:
                        with request('/auth/chatgpt', b'{}') as response:
                            flow = json.load(response)
                        assert flow['callback_supported'] is True
                        query = urllib.parse.parse_qs(urllib.parse.urlsplit(flow['authorization_url']).query)
                        callback_route = '/auth/chatgpt/' + flow['flow_id'] + '/callback'
                        callback_url = query['redirect_uri'][0] + '?state=' + query['state'][0] + '&error=access_denied'
                        body = json.dumps({'callback_url': callback_url}).encode()
                        try:
                            urllib.request.urlopen(urllib.request.Request(
                                f'http://127.0.0.1:{port}{callback_route}', data=body,
                                headers={'Content-Type': 'application/json'}), timeout=5)
                            raise AssertionError('Unauthenticated callback accepted')
                        except urllib.error.HTTPError as error:
                            assert error.code == 401
                        with request(callback_route, body) as response:
                            assert response.status == 202
                        for _ in range(100):
                            with request('/auth/chatgpt/' + flow['flow_id']) as response:
                                status = json.load(response)
                            if status['status'] != 'pending': break
                            time.sleep(.01)
                        assert status['status'] == 'error' and 'declined' in status['message']
                    with request("/models") as response:
                        labels = {model["slug"]: model["display_name"] for model in json.load(response)["models"]
                                  if model["provider"] == "claude-agent"}
                    models = set(labels)
                    if expected == "connected":
                        assert labels == {
                            "claude-agent/claude-sonnet-5-5": "Claude Sonnet",
                            "claude-agent/claude-opus-5-5": "Claude Opus",
                            "claude-agent/claude-haiku-5-5": "Claude Haiku 5.5",
                            "claude-agent/claude-fable-5-2[1m]": "Claude Fable 5.2 (1M)",
                        }, labels
                        with request("/usage") as response:
                            assert json.load(response)["claudeUsageWindows"] == []
                        def streamed_text(response):
                            events = [json.loads(line[6:]) for line in response.read().decode().splitlines()
                                      if line.startswith("data: {")]
                            return "".join(item.get("content", "") for item in events if item.get("type") == "text")
                        with request("/chat/quota", b'{"message":"Say hello","model":"claude-agent/sonnet"}') as response:
                            assert streamed_text(response) == "claude-ok"
                        # The chat's Claude process stays for its next turn.
                        with request("/chat/quota", b'{"message":"Second turn","model":"claude-agent/sonnet"}') as response:
                            assert streamed_text(response) == "second-ok"
                        # (The chat title is a separate one-off request.)
                        turns = [line for line in (state / "claude-sessions.log").read_text().splitlines()
                                 if line.endswith(("turn Say hello", "turn Second turn"))]
                        assert len(turns) == 2 and len({line.split()[0] for line in turns}) == 1, turns
                        with request("/usage") as response:
                            windows = {entry["id"]: entry["usedPercent"] for entry in json.load(response)["claudeUsageWindows"]}
                        assert windows == {"five_hour": 25, "seven_day": 50}, windows
                        project = root / "project with spaces"
                        project.mkdir(exist_ok=True)
                        with request("/chat/quota/cwd", json.dumps({"path": str(project)}).encode(), method="PUT") as response:
                            assert json.load(response)["cwd"] == str(project)
                        with request("/chat/quota", b'{"message":"Check selected project","model":"claude-agent/sonnet"}') as response:
                            assert streamed_text(response) == "claude-ok"
                        cwd_lines = (state / "claude-sessions.log").read_text().splitlines()
                        assert any(line.endswith("cwd " + str(project)) and line.split()[0] != turns[0].split()[0]
                                   for line in cwd_lines), cwd_lines
                        if managed:
                            # No model chosen: usage names the one Claude used
                            with request("/chat/no-model", b'{"message":"Say hello"}') as response:
                                assert streamed_text(response) == "claude-ok"
                            recorded = [json.loads(file.read_text()) for file in (state / "usage").glob("*.json")]
                            names = set(re.findall(r'"model": ?"([^"]*)"', json.dumps(recorded)))
                            assert "claude-fixture-default" in names and "" not in names, names
                        # Image blocks must survive first send, incremental input,
                        # and history rehydration after a prompt/CWD change.
                        import base64
                        image = root / "image with spaces.png"
                        image.write_bytes(base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII="))
                        def vision(text):
                            with request("/chat/vision", json.dumps({"message": text, "model": "claude-agent/sonnet"}).encode()) as response:
                                assert streamed_text(response) == "claude-ok"
                        vision("First image [Image 1]\n\nAttached files:\n[Image 1]\t" + str(image))
                        first_images = [line for line in (state / "claude-sessions.log").read_text().splitlines() if line.endswith("turn First image [Image 1]")]
                        first_pid = first_images[-1].split()[0]
                        vision("Still see attached image?")
                        vision("Second image [Image 2]\n\nAttached files:\n[Image 2]\t" + str(image))
                        image_lines = [line for line in (state / "claude-sessions.log").read_text().splitlines() if line.endswith("images 1")]
                        assert sum(line.split()[0] == first_pid for line in image_lines) == 2, image_lines
                        with request("/chat/vision/cwd", json.dumps({"path": str(project)}).encode(), method="PUT") as response:
                            assert json.load(response)["cwd"] == str(project)
                        vision("Still see attached images after changing folders?")
                        image_lines = (state / "claude-sessions.log").read_text().splitlines()
                        assert any(line.endswith("images 2") and line.split()[0] != first_pid for line in image_lines), image_lines


                    else:
                        assert not models, models
                finally:
                    process.terminate()
                    process.wait(timeout=10)

            no_chatgpt = batch("openai-chatgpt", "unknown", "no-chatgpt")
            assert no_chatgpt["status"] == "failed" and len(server.requests) == network_requests, no_chatgpt
            print("PASS: Azure, Vertex, Bedrock and Claude routing, sign-in, models and usage windows")
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    main()
