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
    (linux / ".nubols/agents").mkdir(exist_ok=True)
    (linux / ".nubols/agents/there.md").write_text("---\nname: there\nicon: science\ncolor: orange\n---\n\nOnly in WSL.\n")
    (windows / "own").mkdir()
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
    env.update(HOME=str(windows), PATH=str(tools) + ":" + env["PATH"], NUBOLS_SHARED_RUNTIME_IDLE_SECONDS="2",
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
    status, session = request(main, "PUT", "/chat/in-wsl/cwd", {"path": folder})
    check(status == 200, "a WSL folder starts WSL: %s %s" % (status, session))
    check(session["cwd"] == folder and session["wsl"] == "Ubuntu", "it is named as Windows names it: %s" % session.get("cwd"))
    status, reply = request(main, "POST", "/chat/in-wsl", {"message": "hello"}, raw=True)
    check(status == 200 and b"one" in reply and b"three" in reply, "a message there streams back: %s %r" % (status, reply[:200]))
    check(request(main, "POST", "/chat/plain", {"message": "hello"}, raw=True)[0] == 200, "a message here")
    check((linux / ".nubols/chats/in-wsl.json").exists() and not (windows / ".nubols/chats/in-wsl.json").exists(), "it is kept in WSL")
    check((windows / ".nubols/chats/plain.json").exists(), "the other here")
    listed = rows()
    check(set(listed) == {"in-wsl", "plain"}, "one list: %s" % list(listed))
    check(listed["in-wsl"]["wsl"] == "Ubuntu" and "wsl" not in listed["plain"], "it says which run in WSL")
    check(listed["in-wsl"]["workspace_root"] == listed["plain"]["workspace_root"], "folders group in one list")
    check(any(e.get("run", {}).get("chat") == "in-wsl" for e in events if e["type"] == "run_status"), "its runs are followed")

    # An agent only WSL has shows its own icon in the list.
    check(request(main, "PUT", "/chat/in-wsl/agent", {"agent": "there"})[0] == 200, "an agent there")
    looks = lambda: {key: rows()["in-wsl"].get(key) for key in ("agent", "agent_icon", "agent_color")}
    wait(lambda: looks() == {"agent": "there", "agent_icon": "science", "agent_color": "orange"}, "the list names its icon: %s" % looks())
    check("agent_icon" not in rows()["plain"], "none without an agent")

    # A session stays on its side.
    check(request(main, "PUT", "/chat/plain/cwd", {"path": folder})[0] == 409, "a session here cannot move into WSL")
    check(request(main, "PUT", "/chat/in-wsl/cwd", {"path": "C:\\Users"})[0] == 409, "nor one there out of it")
    check(request(main, "PUT", "/chat/in-wsl/cwd", {"path": folder})[0] == 200, "it can move inside WSL")

    # The rest of the interface.
    found = request(main, "GET", "/chats/search?q=hello&limit=20&offset=0")[1]
    check({c["name"] for c in found["chats"]} == {"in-wsl", "plain"} and found["total"] == 2, "search finds both: %s" % found)
    page = [request(main, "GET", "/chats/search?q=hello&limit=1&offset=%d" % i)[1]["chats"][0]["name"] for i in (0, 1)]
    check(set(page) == {"in-wsl", "plain"}, "page by page: %s" % page)
    check(request(main, "PUT", "/chat/in-wsl/title", {"title": "There"})[0] == 200 and rows()["in-wsl"]["display_name"] == "There", "rename")
    created = request(main, "POST", "/chats/transient?wsl=Ubuntu")[1]["chat"]
    check(request(main, "GET", "/chat/%s/session" % created)[1]["wsl"] == "Ubuntu", "a shell's session there")
    check(request(main, "GET", "/runtime/capabilities?wsl=Ubuntu")[1]["host"].get("wsl") == "Ubuntu", "?wsl= asks WSL")
    check(request(main, "GET", "/models?wsl=-x")[0] == 400, "not any name")
    check(request(main, "GET", "/chat/in-wsl", headers={"Authorization": "Bearer no"})[0] == 401, "the token still decides")
    connection = http.client.HTTPConnection("127.0.0.1", main["port"], timeout=10)
    connection.request("POST", "/files/upload?name=a.txt&cwd=" + quote(folder), b"text", {"Authorization": "Bearer " + main["token"]})
    path = json.loads(connection.getresponse().read())["path"]
    check(path.startswith(str(linux)) and Path(path).read_text() == "text", "an attachment lands there: " + path)

    # A run there can be seen and stopped here.
    turn = threading.Thread(target=lambda: request(main, "POST", "/chat/in-wsl", {"message": "be slow"}, raw=True))
    turn.start()
    run = wait(lambda: next((r for r in request(main, "GET", "/runs")[1]["runs"] if r["chat"] == "in-wsl"), None), "its run is listed")
    began = time.time()
    check(request(main, "POST", "/runs/%s/cancel" % run["id"])[0] == 200, "and stopped")
    turn.join(15)
    check(not turn.is_alive() and time.time() - began < 3, "at once")

    # Closed and opened again: listed without starting WSL.
    check(starts.read_text().split() == ["Ubuntu"], "WSL started once: %s" % starts.read_text())
    first.stdin.close()
    wait(lambda: not (windows / ".nubols/runtime.json").exists(), "the runtime ends without a frontend")
    wait(lambda: not (linux / ".nubols/runtime.json").exists(), "and then the one in WSL")
    third, main = attach()
    check(rows()["in-wsl"]["display_name"] == "There" and starts.read_text().split() == ["Ubuntu"], "the list is there with WSL asleep")
    check(rows()["in-wsl"].get("agent_icon") == "science", "with its agent's icon")
    check("three" in json.dumps(request(main, "GET", "/chat/in-wsl")[1]) and len(starts.read_text().split()) == 2, "opening one wakes it")
    deleted = request(main, "DELETE", "/chat/in-wsl")
    check(deleted[0] in (200, 204) and "in-wsl" not in rows(), "deleting: %s %s" % (deleted, list(rows())))
    check(not (linux / ".nubols/chats/in-wsl.json").exists(), "deletes it there")
    third.stdin.close()
    wait(lambda: not (windows / ".nubols/runtime.json").exists(), "the second ends too")
    wait(lambda: not (linux / ".nubols/runtime.json").exists(), "and WSL's")

    # WSL that does not start says so.
    working = (tools / "wsl.exe").read_text()
    (tools / "wsl.exe").write_text("#!/bin/sh\necho 'There is no distribution with that name.' >&2\nexit 1\n")
    last, main = attach()
    status, refused = request(main, "PUT", "/chat/other/cwd", {"path": folder})
    check(status == 503 and "There is no distribution" in refused["error"], "the reason is shown: %s %s" % (status, refused))
    last.stdin.close()
    wait(lambda: not (windows / ".nubols/runtime.json").exists(), "the last ends")

    # "off" runs everything on this side, and hides what is in WSL.
    known = (windows / ".nubols/wsl-sessions.json").read_text()
    alone, main = attach(NUBOLS_WSL_RUNTIME="off")
    host = request(main, "GET", "/runtime/capabilities")[1]["host"]
    check("distributions" not in host and not any(row.get("wsl") for row in rows().values()), "only this side: %s" % host)
    check((windows / ".nubols/wsl-sessions.json").read_text() == known, "what was listed is kept for later")

    # WSL set up while this runtime runs, after a session was made there alone.
    (tools / "wsl.exe").write_text(working)
    there = subprocess.Popen([binary, "--local-runtime"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env={**env, "HOME": str(linux), "WSL_DISTRO_NAME": "Ubuntu"}, cwd=linux)
    own = json.loads(there.stdout.readline())
    request(own, "POST", "/chat/made-there", {"message": "hello"}, raw=True)
    there.stdin.close()
    def join(left):
        process, details = attach(NUBOLS_WSL_RUNTIME=binary, NUBOLS_WSL_DISTRO="Ubuntu", NUBOLS_WSL_LEFT=left)
        check(details["port"] == main["port"], "it joins the running one")
        return process
    joined = join("1")
    wait(lambda: "made-there" in rows(), "its sessions appear without a restart")
    check(rows()["made-there"]["wsl"] == "Ubuntu", "as WSL's")
    count = len(starts.read_text().split())
    rows(), join("1").stdin.close(), rows()
    check(len(starts.read_text().split()) == count, "read once")
    joined.stdin.close()
    alone.stdin.close()
    wait(lambda: not (windows / ".nubols/runtime.json").exists(), "it ends")
    wait(lambda: not (linux / ".nubols/runtime.json").exists(), "and WSL's")
print("PASS")
