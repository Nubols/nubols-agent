#!/usr/bin/env python3
"""nubols doctor: reports credential sources without values, and fails when
the active provider cannot be used."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from nubols_home import write_config


class Models(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        body = json.dumps({"data": [{"id": "vendor/model-a", "context_length": 64000}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Models)
threading.Thread(target=server.serve_forever, daemon=True).start()
base = f"http://127.0.0.1:{server.server_port}"
binary = str(Path(sys.argv[1]).resolve())
secret = "sk-or-doctor-secret-123"

with tempfile.TemporaryDirectory(prefix="nubols-doctor-") as directory:
    root = Path(directory)
    state, workspace = root / "state", root / "workspace"
    state.mkdir()
    workspace.mkdir()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NUBOLS_", "AZURE_", "GOOGLE_", "AWS_"))}
    env.update(HOME=directory, PATH="/usr/bin:/bin", NUBOLS_MODELS_FETCH="0",
               NUBOLS_OPENROUTER_BASE_URL=base + "/api/v1", NUBOLS_OLLAMA_BASE_URL="http://127.0.0.1:1/v1",
               NUBOLS_OPENCODE_GO_BASE_URL="http://127.0.0.1:1")

    def doctor(config, extra=None, output="json"):
        write_config(state / 'config.json', json.dumps(config))
        args = [binary, "doctor", "--nubols-dir", state, "--workspace", workspace]
        if output:
            args += ["--output", output]
        return subprocess.run(args, cwd=workspace, env={**env, **(extra or {})}, text=True,
                              capture_output=True, timeout=30)

    # The active provider's key comes from the environment: reported by name only.
    proc = doctor({"provider": "openrouter", "model": "openrouter/vendor/model-a"},
                  {"NUBOLS_OPENROUTER_API_KEY": secret})
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert secret not in proc.stdout and secret not in proc.stderr
    report = json.loads(proc.stdout)
    checks = {c["name"]: c for c in report["checks"]}
    assert checks["OpenRouter"]["status"] == "ok", checks["OpenRouter"]
    assert checks["OpenRouter"]["detail"] == "key from NUBOLS_OPENROUTER_API_KEY", checks["OpenRouter"]
    assert checks["OpenRouter reachability"]["detail"].startswith("1 models"), checks["OpenRouter reachability"]
    assert checks["Default model"]["detail"].startswith("openrouter/vendor/model-a"), checks["Default model"]
    assert checks["Ollama"]["status"] == "off", checks["Ollama"]
    assert report["failures"] == 0, report

    # A key saved with /auth wins and is reported as such.
    (state / "oauth").mkdir(exist_ok=True)
    (state / "oauth" / "openrouter.json").write_text(json.dumps({"api_key": "saved-key"}))
    os.chmod(state / "oauth" / "openrouter.json", 0o600)
    proc = doctor({"provider": "openrouter", "model": "openrouter/vendor/model-a"},
                  {"NUBOLS_OPENROUTER_API_KEY": secret})
    checks = {c["name"]: c for c in json.loads(proc.stdout)["checks"]}
    assert checks["OpenRouter"]["detail"] == "key saved with /auth", checks["OpenRouter"]
    (state / "oauth" / "openrouter.json").unlink()

    # The active provider without a credential is a failure (exit 1).
    proc = doctor({"provider": "openrouter", "model": "openrouter/vendor/model-a"})
    report = json.loads(proc.stdout)
    assert proc.returncode == 1 and report["failures"] >= 1, proc.stdout
    assert {c["name"]: c for c in report["checks"]}["OpenRouter"]["status"] == "fail"

    # Ollama selected but not running is a failure; the generic key is never used there.
    proc = doctor({"provider": "ollama", "model": "ollama/llama3"}, {"NUBOLS_API_KEY": secret})
    assert proc.returncode == 1 and secret not in proc.stdout, proc.stdout
    assert {c["name"]: c for c in json.loads(proc.stdout)["checks"]}["Ollama"]["status"] == "fail"

    # A direct API endpoint shows the generic key's source, never its value.
    proc = doctor({"provider": "anthropic", "model": "claude-test", "url": "https://api.anthropic.com/v1/messages"},
                  {"NUBOLS_API_KEY": secret})
    checks = {c["name"]: c for c in json.loads(proc.stdout)["checks"]}
    assert checks["API key (anthropic)"]["detail"] == "key from NUBOLS_API_KEY", checks
    assert secret not in proc.stdout

    # Text output: one line per check and a closing summary.
    proc = doctor({}, output=None)
    assert "Sandbox" in proc.stdout and "safe to share" in proc.stdout, proc.stdout
    assert "\033[" not in proc.stdout, "no colour when stdout is not a terminal"

    # Keep the legacy spelling compatible, but advertise the subcommand.
    legacy = subprocess.run([binary, "--doctor", "--nubols-dir", str(state),
                             "--workspace", str(workspace), "--output", "json"],
                            env=env, capture_output=True, text=True, timeout=30)
    assert json.loads(legacy.stdout)["checks"]
    help_text = subprocess.check_output([binary, "--help"], env=env, text=True)
    assert "doctor" in help_text and "--doctor" not in help_text

    # jsonl and mode combinations are rejected.
    assert doctor({}, output="jsonl").returncode == 2
    assert subprocess.run([binary, "--doctor", "--serve"], env=env, capture_output=True).returncode == 2

server.shutdown()
print("PASS: nubols doctor (legacy --doctor alias retained)")
