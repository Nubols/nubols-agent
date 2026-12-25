#!/usr/bin/env python3
"""Revision-checked document editing through an isolated, real HTTP runtime."""
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

with tempfile.TemporaryDirectory(prefix="nubols-document-http-") as directory:
    root = Path(directory)
    state = root / "state"
    state.mkdir()
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    (state / "config.json").write_text(json.dumps({"port": port, "http_token": "document-test"}))
    env = {key: value for key, value in os.environ.items() if not key.startswith("NUBOLS_")}
    base = f"http://127.0.0.1:{port}"
    def request(path, body=None, authenticated=True, method=None, revision=None):
        headers = {"Content-Type": "application/json"}
        if authenticated:
            headers["Authorization"] = "Bearer document-test"
        if revision is not None:
            headers["If-Match"] = revision
        data = json.dumps(body).encode() if body is not None else None
        try:
            with urllib.request.urlopen(urllib.request.Request(
                    base + path, data=data, headers=headers,
                    method=method or ("PUT" if body is not None else "GET")), timeout=5) as response:
                return response.status, json.load(response)
        except urllib.error.HTTPError as error:
            return error.code, error.read().decode()
    with (root / "runtime.log").open("w") as log:
        process = subprocess.Popen([str(Path(sys.argv[1]).resolve()), "--serve",
            "--workspace", directory, "--nubols-dir", str(state)],
            env=env, stdout=log, stderr=log)
        try:
            for _ in range(100):
                try:
                    urllib.request.urlopen(base + "/health/ready", timeout=1).close()
                    break
                except OSError:
                    time.sleep(.05)
            path = "/configuration/documents/rules/review"
            assert request(path, authenticated=False)[0] == 401
            status, initial = request(path)
            assert status == 200 and initial["revision"] == "missing" and not initial["exists"]
            assert request(path, {"content": "No revision"})[0] == 428
            status, saved = request(path, {"content": "First", "expected_revision": initial["revision"]})
            assert status == 200
            status, loaded = request(path)
            assert loaded["content"] == "First" and loaded["revision"] == saved["revision"]
            assert request(path, {"content": "Second", "expected_revision": loaded["revision"]})[0] == 200
            assert request(path, {"content": "Overwrite", "expected_revision": loaded["revision"]})[0] == 409
            assert request(path)[1]["content"] == "Second"
            invalid = "/configuration/documents/skills/invalid"
            assert request(invalid, {"content": "Broken", "expected_revision": "missing"})[0] == 400
            assert not request(invalid)[1]["exists"]
            skill = "/configuration/documents/skills/example"
            assert request(skill, {"content": "---\nname: example\ndescription: Example\n---\nInstructions",
                                   "expected_revision": "missing"})[0] == 200
            catalog = request("/capabilities")[1]
            assert any(item["name"] == "example" for item in catalog["skills"])
            legacy = "/capabilities/rules/review"
            before = request(path)[1]
            assert request(legacy, {"content": "Third", "expected_revision": before["revision"]})[0] == 200
            assert request(legacy, {"content": "Stale", "expected_revision": before["revision"]})[0] == 409
            assert request(legacy, method="DELETE", revision=before["revision"])[0] == 409
            assert request(path)[1]["content"] == "Third"
            assert request(legacy, method="DELETE")[0] == 428
            current = request(path)[1]
            assert request(legacy, method="DELETE", revision=current["revision"])[0] == 200
            assert not request(path)[1]["exists"]
            agent_path = "/agents/Reviewer"
            assert request(agent_path, {"agent_md": "Review carefully.", "expected_revision": "missing"})[0] == 201
            agent = request("/configuration/documents/agents/Reviewer")[1]
            assert agent["agent"]["name"] == "Reviewer" and agent["agent"]["prompt"] == "Review carefully."
            assert request(agent_path, {"agent_md": "New", "expected_revision": agent["revision"]})[0] == 201
            assert request(agent_path, {"agent_md": "Stale", "expected_revision": agent["revision"]})[0] == 409
            listed = lambda: {item["name"]: item for item in request("/agents")[1]["agents"]}
            assert listed()["Reviewer"]["icon"] == listed()["Reviewer"]["color"] == request("/agents")[1]["default"]["color"] == "" and request("/agents")[1]["default"]["icon"] == ""
            revision = request("/configuration/documents/agents/Reviewer")[1]["revision"]
            assert request(agent_path, {"agent_md": "---\nicon: search\ncolor: teal\n---\nReview.", "expected_revision": revision})[0] == 201
            assert listed()["Reviewer"]["icon"] == "search" and listed()["Reviewer"]["color"] == "teal"
            assert request("/configuration/documents/agents/Reviewer")[1]["agent"]["color"] == "teal"
            # Chats of a deleted agent change to Default; those of other agents stay.
            assert request("/agents/Other", {"agent_md": "Other.", "expected_revision": "missing"})[0] == 201
            chats = state / "chats"
            chats.mkdir(exist_ok=True)
            for chat, used in (("reviews", "Reviewer"), ("saved", "Reviewer"), ("others", "Other")):
                (chats / f"{chat}.json").write_text('[{"role":"user","content":"hi"}]')
                (chats / f"{chat}.session").write_text(json.dumps({"agent": used, "model": "kept/model"}))
            agent_of = lambda chat: request(f"/chat/{chat}/session")[1]["agent"] or "Default"
            assert agent_of("reviews") == "Reviewer"
            assert request("/capabilities/agents/Reviewer", method="DELETE", revision=revision)[0] == 409
            revision = request("/configuration/documents/agents/Reviewer")[1]["revision"]
            assert request("/capabilities/agents/Reviewer", method="DELETE", revision=revision)[0] == 200
            assert "Reviewer" not in listed()
            assert [agent_of(chat) for chat in ("reviews", "saved", "others")] == ["Default", "Default", "Other"]
            saved = json.loads((chats / "saved.session").read_text())
            assert not saved.get("agent") and saved["model"] == "kept/model"
            # An agent's file deleted by hand leaves its chat working, with Default.
            Path(request("/configuration/documents/agents/Other")[1]["source"]).unlink()
            assert agent_of("others") == "Default"
            assert request("/chat/others/effort", {"effort": "high"})[0] == 200
            # The built-in agents stay, also when a file replaces them.
            for name in ("configurer", "Default"):
                document = f"/configuration/documents/agents/{name}"
                revision = request(document)[1]["revision"]
                assert request(f"/agents/{name}", {"agent_md": "---\nicon: star\ncolor: pink\n---\nMine.", "expected_revision": revision})[0] == 201
                revision = request(document)[1]["revision"]
                assert request(f"/capabilities/agents/{name}", method="DELETE", revision=revision)[0] == 400
                assert request(document)[1]["exists"]
            assert listed()["configurer"]["icon"] == "star" and request("/agents")[1]["default"]["icon"] == "star"
            assert listed()["configurer"]["color"] == request("/agents")[1]["default"]["color"] == "pink"

            entry_path = "/configuration/entries/hooks/http-hook"
            initial_hook = request(entry_path)[1]
            assert initial_hook["revision"] == "missing"
            hook_path = "/capabilities/hooks/http-hook"
            assert request(hook_path, {"event": "webhook", "path": "/hook", "prompt": "First",
                                       "expected_revision": initial_hook["revision"]})[0] == 201
            hook = request(entry_path)[1]
            assert request(hook_path, {"prompt": "Second", "expected_revision": hook["revision"]})[0] == 200
            assert request(hook_path, {"prompt": "Stale", "expected_revision": hook["revision"]})[0] == 409
            assert request(hook_path, method="DELETE", revision=hook["revision"])[0] == 409
            assert request(entry_path)[1]["value"]["prompt"] == "Second"
            assert request("/mcps", {"name": "new-mcp", "transport": "stdio",
                "command": ["cat"], "expected_revision": "missing"}, method="POST")[0] == 201
            mcp = request("/configuration/entries/mcps/new-mcp")[1]
            assert request("/mcps", {"name": "new-mcp", "description": "Updated",
                "expected_revision": mcp["revision"]}, method="POST")[0] == 200
            assert request("/mcps", {"name": "new-mcp", "description": "Stale",
                "expected_revision": mcp["revision"]}, method="POST")[0] == 409
            assert request("/mcps", {"name": "invalid", "transport": "stdio",
                "command": [1], "expected_revision": "missing"}, method="POST")[0] == 400
            assert request("/capabilities/mcps/new-mcp", method="DELETE")[0] == 428
            # A rule kept in a project's own folder, away from the runtime's.
            from urllib.parse import quote
            project = root / "project"
            project.mkdir()
            query = "?folder=" + quote(str(project))
            rule = "/capabilities/rules/style" + query
            document = "/configuration/documents/rules/style" + query
            assert request(document)[0] == 400
            assert not (project / ".nubols").exists(), "reading creates nothing"
            assert request(rule, {"content": "Use tabs", "expected_revision": "missing"})[0] == 200
            saved_file = project / ".nubols" / "rules" / "style.md"
            assert saved_file.read_text() == "Use tabs"
            assert not (state / "rules" / "style.md").exists()
            assert request(rule, {"content": "Again", "expected_revision": "missing"})[0] == 409
            status, loaded = request(document)
            assert status == 200 and loaded["content"] == "Use tabs" and loaded["source"] == str(saved_file)
            named = lambda path: [item for item in request(path)[1]["rules"] if item["name"] == "style"]
            assert named("/capabilities") == []
            listed = named("/capabilities" + query + "&folder=" + quote(str(project)) + "&folder=/missing")
            assert len(listed) == 1 and listed[0]["folder"] == str(project) and listed[0]["scope"] == "project"
            assert request(rule, method="DELETE", revision=loaded["revision"])[0] == 200 and not saved_file.exists()
            new = {"content": "x", "expected_revision": "missing"}
            for bad in ("/capabilities/rules/style?folder=relative", "/capabilities/rules/style?folder=/missing/folder",
                        "/capabilities/skills/style" + query):
                assert request(bad, new)[0] == 400, bad
            print("configuration document HTTP tests passed")
        finally:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
