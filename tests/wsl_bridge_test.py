#!/usr/bin/env python3
"""Sessions in WSL through the runtime on Windows. A `wsl.exe` on the PATH that
runs its command in another home stands in for the distribution, so two real
runtimes talk to each other here."""
import http.client, json, os, subprocess, sys, tempfile, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import quote
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())


def check(condition, message):
    if not condition:
        raise SystemExit("FAIL: " + message)


class Model(BaseHTTPRequestHandler):
    """Answers with the folder its system prompt names, slowly when asked to."""
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"])).decode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        words = ["one ", "two ", "three"] + (["."] * 40 if "be slow" in body else [])
        try:
            for word in words:
                self.wfile.write(b"data: " + json.dumps({"choices": [{"index": 0, "delta": {"content": word}}]}).encode() + b"\n\n")
                self.wfile.flush()
                time.sleep(0.1)
            self.wfile.write(b'data: {"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n')
        except OSError:
            pass
        self.close_connection = True


with tempfile.TemporaryDirectory(prefix="nubols-wsl-") as temp:
    temp = Path(temp)
    model = ThreadingHTTPServer(("127.0.0.1", 0), Model)
    threading.Thread(target=model.serve_forever, daemon=True).start()
    windows, linux, tools = temp / "windows", temp / "linux", temp / "bin"
    for home in (windows, linux):
        (home / ".nubols").mkdir(parents=True)
        write_config(home / ".nubols" / "config.json", json.dumps(
            {"provider": "openai", "model": "mock-model", "url": "http://127.0.0.1:%d/v1/chat/completions" % model.server_port}))
    (linux / "project").mkdir()
    (windows / ".nubols/agents").mkdir(exist_ok=True)
    (windows / ".nubols/agents/shared.md").write_text("---\nname: shared\nicon: science\ncolor: orange\nhooks:\n  - morning\n---\n\nOne of both.\n")
    # Of the other home, which nothing reads.
    (linux / ".nubols/agents").mkdir(exist_ok=True)
    (linux / ".nubols/agents/there.md").write_text("---\nname: there\n---\n\nOnly in WSL.\n")
    (windows / "own").mkdir()
    # Above the Windows home: neither side looks there.
    (temp / ".nubols/agents").mkdir(parents=True)
    (temp / ".nubols/agents/default.md").write_text("---\nmodel: not-this-one\n---\n")
    tools.mkdir()
    starts = temp / "starts"
    (tools / "wsl.exe").write_text("""#!/bin/sh
echo "$2" >> '%s'
while [ "$1" != --exec ]; do shift; done
shift
cd '%s' && exec env -u NUBOLS_WSL_RUNTIME -u NUBOLS_WSL_DISTRO HOME='%s' WSL_DISTRO_NAME=Ubuntu "$@"
""" % (starts, linux, linux))
    (tools / "wslpath").write_text('#!/bin/sh\nprintf "%s\\n" "$2"\n')
    for tool in tools.iterdir():
        tool.chmod(0o755)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NUBOLS_", "WSL"))}
    # Without the Claude Code of whoever runs this.
    plain = [part for part in env["PATH"].split(":") if part and not (Path(part) / "claude").exists() and not (Path(part) / "agy").exists()]
    env.update(HOME=str(windows), PATH=":".join([str(tools), *plain]), NUBOLS_SHARED_RUNTIME_IDLE_SECONDS="2",
               NUBOLS_MODELS_PREFETCH="0", NUBOLS_MODELS_FETCH="0", OPENAI_API_KEY="test")

    def attach(**extra):
        process = subprocess.Popen([binary, "--local-runtime"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env={**env, **extra}, cwd=temp)
        return process, json.loads(process.stdout.readline())

    def request(details, method, path, body=None, headers=None, raw=False):
        connection = http.client.HTTPConnection("127.0.0.1", details["port"], timeout=30)
        sent = {"Authorization": "Bearer " + details["token"], **(headers or {})}
        if body is not None:
            sent["Content-Type"] = "application/json"
        connection.request(method, path, json.dumps(body) if body is not None else None, sent)
        response = connection.getresponse()
        data = response.read()
        if raw:
            return response.status, data
        try:
            return response.status, json.loads(data)
        except ValueError:
            return response.status, data.decode()

    def rows():
        return {row["name"]: row for row in request(main, "GET", "/chats")[1]["chats"]}

    def wait(condition, message, seconds=15):
        deadline = time.time() + seconds
        while time.time() < deadline:
            if value := condition():
                return value
            time.sleep(0.1)
        raise SystemExit("FAIL: " + message)

    folder = "\\\\wsl.localhost\\Ubuntu" + str(linux / "project").replace("/", "\\")
    # Without the app's Linux program nothing changes.
    first, main = attach()
    check(request(main, "PUT", "/chat/plain/cwd", {"path": str(windows / "own")})[0] == 200, "a folder of its own")
    check(not (windows / ".nubols" / "wsl.json").exists() and not starts.exists(), "WSL is left alone")
    second, _ = attach(NUBOLS_WSL_RUNTIME=binary)
    second.stdin.close()
    check((windows / ".nubols" / "wsl.json").exists(), "a running runtime learns of the program from the next app")

    events = []

    def follow():
        connection = http.client.HTTPConnection("127.0.0.1", main["port"], timeout=60)
        connection.request("GET", "/runs/events", headers={"Authorization": "Bearer " + main["token"]})
        response = connection.getresponse()
        try:
            while line := response.fp.readline():
                if line.startswith(b"data: "):
                    events.append(json.loads(line[6:]))
        except (OSError, ValueError, AttributeError):
            pass
    threading.Thread(target=follow, daemon=True).start()

    # The folder decides.
    # WSL's own runtime keeps its address apart, one for each Nubols folder.
    digest = subprocess.run(["cksum"], input=str(windows / ".nubols").encode(), capture_output=True).stdout.split()[0].decode()
    there = linux / ".local/state/nubols" / digest / "runtime.json"
    chats = windows / ".nubols/chats"
    status, session = request(main, "PUT", "/chat/in-wsl/cwd", {"path": folder})
    check(status == 200, "a WSL folder starts WSL: %s %s" % (status, session))
    check(session["cwd"] == folder and session["wsl"] == "Ubuntu", "it is named as Windows names it: %s" % session.get("cwd"))
    check(there.exists(), "WSL's runtime runs beside this one")
    status, reply = request(main, "POST", "/chat/in-wsl", {"message": "hello"}, raw=True)
    check(status == 200 and b"one" in reply and b"three" in reply, "a message there streams back: %s %r" % (status, reply[:200]))
    check(request(main, "POST", "/chat/plain", {"message": "hello"}, raw=True)[0] == 200, "a message here")
    check((chats / "in-wsl.json").exists() and (chats / "plain.json").exists(), "both are kept in one folder")
    check(not (linux / ".nubols/chats/in-wsl.json").exists(), "nothing in the other home")
    check(json.loads((chats / "in-wsl.session").read_text())["cwd"] == folder, "its folder is saved as Windows names it")
    listed = rows()
    check(set(listed) == {"in-wsl", "plain"}, "one list, each once: %s" % list(listed))
    check(listed["in-wsl"]["wsl"] == "Ubuntu" and "wsl" not in listed["plain"], "it says which run in WSL")
    check(listed["in-wsl"]["cwd"] == folder, "and their folder: %s" % listed["in-wsl"]["cwd"])
    check(any(e.get("run", {}).get("chat") == "in-wsl" for e in events if e["type"] == "run_status"), "its runs are followed")

    # One set of agents and settings.
    names = lambda query: {a["name"] for a in request(main, "GET", "/agents" + query)[1]["agents"]}
    check("shared" in names("") and names("") == names("?wsl=Ubuntu"), "the same agents: %s %s" % (names(""), names("?wsl=Ubuntu")))
    check(request(main, "PUT", "/chat/in-wsl/agent", {"agent": "shared"})[0] == 200, "an agent there")
    looks = lambda: {key: rows()["in-wsl"].get(key) for key in ("agent", "agent_icon", "agent_color")}
    check(looks() == {"agent": "shared", "agent_icon": "science", "agent_color": "orange"}, "the list names its icon: %s" % looks())

    # Hooks are watched here alone, and run where their session does.
    hooks = windows / ".nubols/hooks.json"
    watched = windows / "watched.txt"
    watched.write_text("a")
    hooks.write_text(json.dumps({"hooks": [{"name": "morning", "event": "file", "path": str(watched), "prompt": "It changed."}]}))
    time.sleep(3)
    watched.write_text("changed")
    fired = lambda: (chats / "in-wsl.json").read_text().count("It changed.")
    wait(fired, "a hook reaches its session in WSL", 20)
    time.sleep(3)
    check(fired() == 1, "once: %d" % fired())
    hooks.unlink()

    # A session moves with its folder.
    check(request(main, "PUT", "/chat/plain/cwd", {"path": folder})[0] == 200 and rows()["plain"]["wsl"] == "Ubuntu", "into WSL")
    check(b"three" in request(main, "POST", "/chat/plain", {"message": "again"}, raw=True)[1], "and goes on there")
    check((chats / "plain.json").read_text().count('"hello"') == 1, "with what it said before")
    check(request(main, "PUT", "/chat/plain/cwd", {"path": str(windows / "own")})[0] == 200 and "wsl" not in rows()["plain"], "and back")

    # The rest of the interface.
    found = request(main, "GET", "/chats/search?q=hello&limit=20&offset=0")[1]
    check({c["name"] for c in found["chats"]} == {"in-wsl", "plain"} and found["total"] == 2, "search finds both once: %s" % found)
    check(request(main, "PUT", "/chat/in-wsl/title", {"title": "There"})[0] == 200 and rows()["in-wsl"]["display_name"] == "There", "rename")
    created = request(main, "POST", "/chats/transient?wsl=Ubuntu")[1]["chat"]
    check(request(main, "GET", "/chat/%s/session" % created)[1]["wsl"] == "Ubuntu", "a shell's session there")
    host = request(main, "GET", "/runtime/capabilities")[1]["host"]
    check(host.get("mode") == "folder", "it says how sessions are placed: %s" % host)
    check(request(main, "GET", "/runtime/capabilities?wsl=Ubuntu")[1]["host"].get("wsl") == "Ubuntu", "?wsl= asks WSL")
    check(request(main, "GET", "/models?wsl=-x")[0] == 400, "not any name")
    check(request(main, "GET", "/chat/in-wsl", headers={"Authorization": "Bearer no"})[0] == 401, "the token still decides")
    check(request(main, "POST", "/runtime/hook", {"chat": "plain", "content": "x"})[0] == 404, "only WSL's runtime takes hooks")
    connection = http.client.HTTPConnection("127.0.0.1", main["port"], timeout=10)
    connection.request("POST", "/files/upload?name=a.txt&cwd=" + quote(folder), b"text", {"Authorization": "Bearer " + main["token"]})
    path = json.loads(connection.getresponse().read())["path"]
    check(path.startswith(str(temp)) and Path(path).read_text() == "text", "an attachment lands there: " + path)

    # A run there can be seen and stopped here, and its session stays meanwhile.
    turn = threading.Thread(target=lambda: request(main, "POST", "/chat/in-wsl", {"message": "be slow"}, raw=True))
    turn.start()
    run = wait(lambda: next((r for r in request(main, "GET", "/runs")[1]["runs"] if r["chat"] == "in-wsl"), None), "its run is listed")
    check((rows()["in-wsl"].get("run") or {}).get("id") == run["id"], "also in the list: %s" % rows()["in-wsl"].get("run"))
    check(request(main, "PUT", "/chat/in-wsl/cwd", {"path": str(windows / "own")})[0] == 409, "it cannot move while it works")
    began = time.time()
    check(request(main, "POST", "/runs/%s/cancel" % run["id"])[0] == 200, "and stopped")
    turn.join(15)
    check(not turn.is_alive() and time.time() - began < 3, "at once")

    # Closed and opened again: everything is listed without starting WSL.
    check(starts.read_text().split() == ["Ubuntu"], "WSL started once: %s" % starts.read_text())
    first.stdin.close()
    wait(lambda: not (windows / ".nubols/runtime.json").exists(), "the runtime ends without a frontend")
    wait(lambda: not there.exists(), "and then the one in WSL")
    third, main = attach()
    check(rows()["in-wsl"]["display_name"] == "There" and rows()["in-wsl"]["agent_icon"] == "science", "the list is there with WSL asleep")
    check(request(main, "GET", "/chats/search?q=hello&limit=20&offset=0")[1]["total"] == 2, "and so is search")
    check(starts.read_text().split() == ["Ubuntu"], "which stays asleep")
    check("three" in json.dumps(request(main, "GET", "/chat/in-wsl")[1]) and len(starts.read_text().split()) == 2, "opening one wakes it")
    third.stdin.close()
    wait(lambda: not (windows / ".nubols/runtime.json").exists(), "the second ends too")
    wait(lambda: not there.exists(), "and WSL's")

    # The setting changes only where sessions run: never which there are.
    def with_mode(mode, **extra):
        process, details = attach(NUBOLS_WSL_RUNTIME=binary, NUBOLS_WSL_MODE=mode, **extra)
        return process, details
    everything = {"in-wsl", "plain"}
    # Claude Code on Windows serves folders in WSL while WSL has none.
    def put_claude(path, signed_in):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("#!/bin/sh\necho '%s'\n" % json.dumps({"loggedIn": signed_in, "authMethod": "claude.ai"}))
        path.chmod(0o755)

    def claude(**params):
        query = "&".join("%s=%s" % item for item in {"refresh": "1", **params}.items())
        return request(main, "GET", "/auth/claude?" + query)[1]["status"]

    def doctor(**extra):
        answer = subprocess.run([binary, "doctor", "--output", "json"], env={**env, **extra}, cwd=temp, capture_output=True, text=True, timeout=60)
        return {item["name"]: item["detail"] for item in json.loads(answer.stdout)["checks"]}

    both, main = with_mode("folder", NUBOLS_WSL_DISTRO="Ubuntu")
    put_claude(windows / ".local/bin/claude.exe", False)
    check(claude(wsl="Ubuntu") == "signed_out", "WSL uses the one on Windows")
    found = doctor()
    check(found["Claude Code (WSL)"].startswith("Ubuntu: not installed"), "doctor says WSL has none: %s" % found)
    put_claude(linux / ".local/bin/claude", True)
    check(claude(wsl="Ubuntu") == "connected", "its own goes first")
    check(doctor()["Claude Code (WSL)"] == "Ubuntu: " + str(linux / ".local/bin/claude"), "doctor shows where")
    put_claude(temp / "elsewhere/agy", True)
    check(doctor(NUBOLS_WSL_ANTIGRAVITY=str(temp / "elsewhere/agy"))["Antigravity (WSL)"] == "Ubuntu: " + str(temp / "elsewhere/agy"),
          "a path the user set counts")
    (linux / ".local/bin/claude").unlink()
    both.stdin.close()
    wait(lambda: not (windows / ".nubols/runtime.json").exists(), "it ends")

    alone, main = with_mode("windows")
    check(set(rows()) == everything and not any(row.get("wsl") for row in rows().values()), "always Windows lists all, here: %s" % rows())
    check("shared" in names("") and rows()["in-wsl"]["agent_icon"] == "science", "with their agents")
    running, joined = with_mode("wsl", NUBOLS_WSL_DISTRO="Ubuntu")
    check(claude() == "missing", "always WSL uses only the Claude Code there: " + claude())
    put_claude(linux / ".local/bin/claude", True)
    check(claude() == "connected", "and its provider page asks there")
    check(joined["port"] == main["port"], "a running runtime learns of the change")
    check(set(rows()) == everything and all(row.get("wsl") == "Ubuntu" for row in rows().values()), "always WSL lists all, there: %s" % rows())
    check(rows()["plain"]["cwd"] == str(windows / "own"), "in the same folders: %s" % rows()["plain"]["cwd"])
    check("shared" in names(""), "with the same agents")
    check(b"three" in request(main, "POST", "/chat/plain", {"message": "in Linux now"}, raw=True)[1], "a session goes on in WSL")
    check(b"three" in request(main, "POST", "/chat/brand-new", {"message": "new"}, raw=True)[1], "a new one starts there")
    check(request(main, "GET", "/chat/plain/session")[1]["model"] == "mock-model", "with the same default agent")
    check(rows()["brand-new"].get("wsl") == "Ubuntu" and there.exists(), "it says so")
    for process in (alone, running):
        process.stdin.close()
    wait(lambda: not (windows / ".nubols/runtime.json").exists(), "it ends")
    wait(lambda: not there.exists(), "and WSL's")

    # WSL that does not start says so, and what is saved can still be deleted.
    (tools / "wsl.exe").write_text("#!/bin/sh\necho 'There is no distribution with that name.' >&2\nexit 1\n")
    last, main = with_mode("folder")
    status, refused = request(main, "PUT", "/chat/other/cwd", {"path": folder})
    check(status == 503 and "There is no distribution" in refused["error"], "the reason is shown: %s %s" % (status, refused))
    check(request(main, "DELETE", "/chat/in-wsl")[0] in (200, 204) and "in-wsl" not in rows(), "deleting needs no WSL")
    check(not (chats / "in-wsl.json").exists(), "and is for good")
    last.stdin.close()
    wait(lambda: not (windows / ".nubols/runtime.json").exists(), "the last ends")
print("PASS")
