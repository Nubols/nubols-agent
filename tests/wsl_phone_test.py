#!/usr/bin/env python3
"""A phone connected to the runtime on Windows keeps its limits in sessions that
run in WSL: it asks on the computer first, and sees only its sessions."""
import http.client, http.server, json, os, re, subprocess, sys, tempfile, threading, time
from pathlib import Path
from nubols_home import write_config
from remote_device import Device

binary = str(Path(sys.argv[1]).resolve())
VIA = {"X-Forwarded-For": "100.64.0.9", "Tailscale-User-Login": "me@example.com"}


def check(condition, message):
    if not condition:
        raise SystemExit("FAIL: " + message)


def until(condition, message, seconds=15):
    deadline = time.time() + seconds
    while time.time() < deadline:
        if value := condition():
            return value
        time.sleep(0.05)
    raise SystemExit("FAIL: " + message)


class Model(http.server.BaseHTTPRequestHandler):
    """Runs the command a message names ("RUN command"), then says it is done."""

    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        last = request["messages"][-1]
        text = last["content"] if last["role"] == "user" and isinstance(last["content"], str) else ""
        wanted = re.search(r"RUN (.+)", text) if "titles" not in request.get("system", "") else None
        event = {"type": "tool", "name": "bash", "args": {"cmd": wanted[1], "description": "x"}} if wanted else {"type": "text", "content": "done"}
        self.wfile.write(("data: " + json.dumps(event) + "\n\ndata: [DONE]\n\n").encode())


with tempfile.TemporaryDirectory(prefix="nubols-wsl-phone-") as temp:
    temp = Path(temp).resolve()
    model = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model)
    threading.Thread(target=model.serve_forever, daemon=True).start()
    windows, linux, tools = temp / "windows", temp / "linux", temp / "bin"
    for home in (windows, linux):
        (home / ".nubols").mkdir(parents=True)
        write_config(home / ".nubols/config.json", json.dumps({"provider": "mock", "model": "mock-model", "url": "http://127.0.0.1:%d" % model.server_port}))
    tools.mkdir()
    (tools / "wsl.exe").write_text("""#!/bin/sh
while [ "$1" != --exec ]; do shift; done
shift
cd '%s' && exec env -u NUBOLS_WSL_RUNTIME HOME='%s' WSL_DISTRO_NAME=Ubuntu "$@"
""" % (linux, linux))
    (tools / "wslpath").write_text('#!/bin/sh\nprintf "%s\\n" "$2"\n')
    (tools / "tail").write_text("""#!/bin/sh
[ "$1" = status ] && echo '{"BackendState":"Running","Self":{"DNSName":"pc.tail1234.ts.net."}}'
exit 0
""")
    for tool in tools.iterdir():
        tool.chmod(0o755)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NUBOLS_", "WSL"))}
    env.update(HOME=str(windows), PATH=str(tools) + ":" + env["PATH"], NUBOLS_SHARED_RUNTIME_IDLE_SECONDS="1", NUBOLS_MODELS_PREFETCH="0",
               NUBOLS_MODELS_FETCH="0", NUBOLS_TAILSCALE=str(tools / "tail"), NUBOLS_WSL_RUNTIME=binary)
    frontend = subprocess.Popen([binary, "--local-runtime"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env, cwd=temp)
    runtime = json.loads(frontend.stdout.readline())

    def ask(method, path, body=None, token=None, headers=None):
        connection = http.client.HTTPConnection("127.0.0.1", runtime["port"], timeout=20)
        connection.request(method, path, json.dumps(body) if body is not None else None,
                           {"Content-Type": "application/json", "Authorization": "Bearer " + (token or runtime["token"]), **(headers or {})})
        response = connection.getresponse()
        return response.status, response.read().decode()

    def pair(**grant):
        code = json.loads(ask("POST", "/phone-access/code")[1])["link"].split("/")[-1]
        def post(path, body):
            status, answer = ask("POST", path, body, headers=VIA)
            return status, json.loads(answer)
        made = Device(post, json.loads(ask("GET", "/phone-access")[1])["host"], code=code, name="Phone")
        check(ask("POST", "/phone-access/answer", {"accept": True, "number": made.number, **grant})[0] == 200, "accepting")
        token = made.session()
        return lambda method, path, body=None: ask(method, path, body, token, VIA)

    for chat in ("work", "private"):
        folder = "\\\\wsl.localhost\\Ubuntu" + str(linux).replace("/", "\\")
        check(ask("PUT", "/chat/%s/cwd" % chat, {"path": folder})[0] == 200, "a session in WSL")
        check(ask("POST", "/chat/" + chat, {"message": "hello"})[0] == 200, "with a message")
        check(ask("PUT", "/chat/%s/security-mode" % chat, {"mode": "full"})[0] == 200, "that never asks its owner")
    ask("PUT", "/phone-access", {"on": True})
    until(lambda: json.loads(ask("GET", "/phone-access")[1])["ready"], "phone access is ready")

    def turn(who, message):
        thread = threading.Thread(target=who, args=("POST", "/chat/work", {"message": message}), daemon=True)
        thread.start()
        return thread

    def waiting():
        return next((run for run in json.loads(ask("GET", "/runs")[1])["runs"] if run["chat"] == "work" and run["input_prompt"]), None)

    phone = pair(level="ask", sessions=["work"])
    thread = turn(phone, "RUN touch %s/refused" % linux)
    until(waiting, "a phone's command asks on the computer, in WSL too")
    check(not (linux / "refused").exists(), "and waits")
    check(phone("POST", "/chat/work/input", {"choice": 0})[0] == 403, "the phone cannot answer it")
    check(ask("POST", "/chat/work/input", {"choice": 2})[0] == 200, "the computer can")
    thread.join(15)
    check(not thread.is_alive() and not (linux / "refused").exists(), "no means no")
    thread = turn(ask, "RUN touch %s/own" % linux)
    thread.join(15)
    check((linux / "own").exists(), "the owner's next message follows the session's mode again")

    names = {chat["name"] for chat in json.loads(phone("GET", "/chats")[1])["chats"]}
    check(names == {"work"}, "it lists only its sessions: %s" % names)
    check(phone("GET", "/chat/private")[0] == 403, "and opens no other")
    check(phone("POST", "/chat/work/terminals", {"name": "x", "command": "id"})[0] == 403, "nor a terminal")
    check(pair(level="view")("POST", "/chat/work", {"message": "RUN touch %s/view" % linux})[0] == 403, "one that only looks sends nothing")
    frontend.stdin.close()
    ask("PUT", "/phone-access", {"on": False})
    until(lambda: not (windows / ".nubols/runtime.json").exists() and not (linux / ".nubols/runtime.json").exists(), "both runtimes end")
print("PASS")
