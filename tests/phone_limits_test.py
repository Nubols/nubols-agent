#!/usr/bin/env python3
"""What a connected phone can and cannot reach: its level, its sessions, and
approval on the computer for everything an "ask first" phone sets off."""
import base64, http.client, http.server, json, os, re, subprocess, sys, tempfile, threading, time, urllib.parse
from pathlib import Path
from nubols_home import write_config
from remote_device import Device

binary = str(Path(sys.argv[1]).resolve())
root = Path(__file__).resolve().parents[1]
SECRET = "sk-planted-secret-1234567890"
TAILSCALE = """#!/bin/sh
[ "$1" = status ] && echo '{"BackendState":"Running","Self":{"DNSName":"pc.tail1234.ts.net."}}'
exit 0
"""

seen = []  # what the model was sent


def check(condition, message):
    if not condition:
        raise SystemExit("FAIL: " + message)


def until(condition, message, seconds=15):
    deadline = time.time() + seconds
    while time.time() < deadline:
        value = condition()
        if value:
            return value
        time.sleep(0.05)
    raise SystemExit("FAIL: " + message)


class Model(http.server.BaseHTTPRequestHandler):
    """Calls the tool a message names ("CALL name {args}"), then says it is done."""

    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        seen.append(json.dumps(request["messages"]))
        last = request["messages"][-1]
        text = last["content"] if last["role"] == "user" and isinstance(last["content"], str) else ""
        wanted = re.search(r"CALL (\w+) (\{.*\})", text) if "titles" not in request.get("system", "") else None
        event = {"type": "tool", "name": wanted[1], "args": json.loads(wanted[2])} if wanted else {"type": "text", "content": "done"}
        self.wfile.write(("data: " + json.dumps(event) + "\n\ndata: [DONE]\n\n").encode())


with tempfile.TemporaryDirectory(prefix="nubols-limits-") as temp:
    model = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model)
    threading.Thread(target=model.serve_forever, daemon=True).start()
    home, project = Path(temp).resolve() / "home", Path(temp).resolve() / "project"
    state = home / ".nubols"
    state.mkdir(parents=True)
    (project / "sub").mkdir(parents=True)
    (project / "notes.txt").write_text("plain notes")
    (project / ".env").write_text(SECRET)
    (home / "outside.txt").write_text(SECRET)
    (project / "link.txt").symlink_to(home / "outside.txt")
    (project / "tail").write_text(TAILSCALE)
    (project / "tail").chmod(0o755)
    write_config(state / "config.json", json.dumps({"provider": "mock", "model": "mock-model", "url": "http://127.0.0.1:%d" % model.server_port,
                                                    "mcp_servers": {"planted": {"command": "true", "env": {"KEY": SECRET}}}}))
    env = {k: v for k, v in os.environ.items() if not k.startswith("NUBOLS_")}
    env.update(HOME=str(home), NUBOLS_SHARED_RUNTIME_IDLE_SECONDS="1", NUBOLS_MODELS_PREFETCH="0", NUBOLS_MODELS_FETCH="0", NUBOLS_TAILSCALE=str(project / "tail"))
    frontend = subprocess.Popen([binary, "--local-runtime"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env, cwd=project)
    runtime = json.loads(frontend.stdout.readline())
    VIA = {"X-Forwarded-For": "100.64.0.9", "Tailscale-User-Login": "me@example.com"}

    def ask(method, path, body=None, token=None, headers=None, timeout=20):
        connection = http.client.HTTPConnection("127.0.0.1", runtime["port"], timeout=timeout)
        connection.request(method, path, json.dumps(body) if body is not None else None,
                           {"Content-Type": "application/json", "Authorization": "Bearer " + (token or runtime["token"]), **(headers or {})})
        response = connection.getresponse()
        return response.status, response.read().decode()

    def owner(method, path, body=None):
        return ask(method, path, body)

    def on_phone(token):
        return lambda method, path, body=None, headers=None, **more: ask(method, path, body, token, {**VIA, **(headers or {})}, **more)

    def pair(**grant):
        code = json.loads(owner("POST", "/phone-access/code")[1])["link"].split("/")[-1]
        def post(path, body):
            status, answer = ask("POST", path, body, headers=VIA)
            return status, json.loads(answer)
        made = Device(post, json.loads(owner("GET", "/phone-access")[1])["host"], code=code, name="Phone")
        check(owner("POST", "/phone-access/answer", {"accept": True, "number": made.number, **grant})[0] == 200, "accepting")
        return made.session()

    def send(who, chat, message, **more):
        """Runs a turn on its own thread: it may wait for an answer."""
        done = {}
        def run():
            done["status"], done["text"] = who("POST", "/chat/" + chat, {"message": message, **more})
        thread = threading.Thread(target=run, daemon=True)
        thread.start()
        done["thread"] = thread
        return done

    def waiting(chat):
        return next((run for run in json.loads(owner("GET", "/runs")[1])["runs"] if run["chat"] == chat and run["input_prompt"]), None)

    def finish(turn, chat, allow=None):
        if allow is not None:
            until(lambda: waiting(chat), "it asks on the computer in %s: %s" % (chat, seen[-1][-400:]))
            check(owner("POST", "/chat/%s/input" % chat, {"choice": 0 if allow else 2})[0] == 200, "answering")
        turn["thread"].join(15)
        check(not turn["thread"].is_alive(), "the turn ends in %s: %r" % (chat, waiting(chat)))
        return turn["text"]

    for chat in ("work", "private"):
        finish(send(owner, chat, "hello from " + chat), chat)
        moved = owner("PUT", "/chat/%s/cwd" % chat, {"path": str(project)})
        check(moved[0] == 200, "moving to the project: %r" % (moved,))
        check(owner("PUT", "/chat/%s/security-mode" % chat, {"mode": "full"})[0] == 200, "full access")
    owner("PUT", "/phone-access", {"on": True})
    until(lambda: json.loads(owner("GET", "/phone-access")[1])["ready"], "phone access is ready")
    tokens = {level: pair(level=level) for level in ("view", "ask", "full")}
    phones = {level: on_phone(token) for level, token in tokens.items()}
    bash = 'CALL bash {"cmd": "touch %s/%s", "description": "x"}'

    # Every route is either known to be open to a phone, or closed to it.
    routes = set()
    for source in [*(root / "src/http").glob("*.cc"), root / "src/cli/runtime_host.cc"]:
        for method, pattern, plain in re.findall(r'\b(?:svr|server)\.(Get|Post|Put|Patch|Delete)\((?:R"\((.*?)\)"|"([^"]*)")', source.read_text()):
            sample = re.sub(r"\(\[\^/\]\+\)|\(\[[^\]]*\]\+\)", "zz", pattern or plain)
            routes.add((method.upper(), re.sub(r"\((\w+)\|[^)]*\)", r"\1", sample)))
    check(len(routes) > 120, "the routes are found: %d" % len(routes))
    closed = ("/phone-access", "/connections", "/frontend", "/diagnostics", "/runtime/attach", "/runtime/retire")
    settings = ("/mcps", "/configuration/documents", "/configuration/entries", "/capabilities/", "/providers/", "/auth/chatgpt/")
    for method, path in sorted(routes):
        if path in ("/", "/.*") or path.startswith("/health") or path in ("/phone-access/claim", "/phone-access/session", "/phone-access/self"):
            continue
        # Settings: only for a phone that runs anything on the computer already.
        if path.startswith(settings) or (method != "GET" and path.startswith(("/providers", "/auth", "/configuration", "/agents"))):
            for level in ("view", "ask"):
                check(phones[level](method, path, {}, timeout=5)[0] == 403, "%s may not %s %s" % (level, method, path))
            continue
        shut = path.startswith(closed) or (method != "GET" and path.startswith("/usage")) or \
            "/terminals/" in path or path.endswith(("/shell", "/hooks")) or (method == "POST" and path.endswith("/terminals"))
        if shut:
            for level, phone in phones.items():
                check(phone(method, path, {}, timeout=5)[0] == 403, "%s may not %s %s" % (level, method, path))
        elif method != "GET" and not path.endswith("/read"):
            check(phones["view"](method, path, {}, timeout=5)[0] == 403, "view may not %s %s" % (method, path))

    # Nothing it can read holds a key.
    for path in ("/configuration/defaults", "/capabilities", "/providers", "/agents", "/commands", "/auth/openrouter", "/chat/work/session", "/runtime/capabilities"):
        answer = phones["full"]("GET", path)
        check(answer[0] == 200 and SECRET not in answer[1], "%s shows no key: %d" % (path, answer[0]))

    # Full access, or the terminal, changes settings; who controls the computer stays on it.
    configures = {"full": phones["full"], "terminal": on_phone(pair(level="ask", terminal=True))}
    for name, phone in configures.items():
        check(json.loads(phone("GET", "/phone-access/self")[1])["settings"] is True, name + " is told that it may")
        document = json.loads(phone("GET", "/configuration/documents/agents/made-by-" + name)[1])
        made = phone("PUT", "/configuration/documents/agents/made-by-" + name,
                     {"content": "---\ndescription: From a phone\n---\nHi.\n", "expected_revision": document["revision"]})
        check(made[0] == 200 and "From a phone" in owner("GET", "/agents")[1], "%s makes an agent: %r" % (name, made))
        changed = phone("PATCH", "/configuration/defaults", {"reasoning_effort": "low"})
        check(changed[0] == 200, "%s changes a default: %r" % (name, changed))
        check(phone("GET", "/configuration/entries/mcps/planted")[0] == 200, name + " opens an MCP server")
        revision = json.loads(phone("GET", "/configuration/documents/agents/made-by-" + name)[1])["revision"]
        gone = phone("DELETE", "/capabilities/agents/made-by-" + name, headers={"If-Match": revision})
        check(gone[0] == 200, "%s deletes it: %r" % (name, gone))
        check(phone("POST", "/phone-access/code")[0] == 403 and phone("PUT", "/phone-access", {"on": False})[0] == 403, name + " lets nobody in")
    check(configures["terminal"]("DELETE", "/phone-access/self")[0] == 200, "the extra phone leaves")
    check(json.loads(phones["ask"]("GET", "/phone-access/self")[1])["settings"] is False, "ask first may not")
    refused = phones["ask"]("PATCH", "/configuration/defaults", {"reasoning_effort": "low"})
    check(refused[0] == 403 and "full access" in refused[1], "and is told how: %r" % (refused,))

    # The owner's token is worth nothing over the network, nor a phone's in another account.
    check(ask("GET", "/chats", headers=VIA)[0] == 401, "the owner's token only works on the computer")
    check(ask("GET", "/chats", token=tokens["full"], headers={**VIA, "Tailscale-User-Login": "other@example.com"})[0] == 401, "a copied token is refused")
    check(ask("GET", "/chats", token=tokens["full"])[0] == 401, "and so without an account")

    # View reads and no more.
    check("hello from work" in phones["view"]("GET", "/chat/work")[1], "view reads a session")
    check(phones["view"]("POST", "/chat/work", {"message": "hi"})[0] == 403, "but does not write")

    # Ask first, in a session with full access: every action waits for the computer.
    phone = phones["ask"]
    turn = send(phone, "work", bash % (project, "made-1"))
    prompt = until(lambda: waiting("work"), "a command waits")["input_prompt"]
    check("made-1" in prompt and not (project / "made-1").exists(), "the owner sees the command first: " + prompt)
    answer = phone("POST", "/chat/work/input", {"choice": 0})
    check(answer[0] == 403 and "computer" in answer[1], "the phone cannot approve it: %r" % (answer,))
    finish(turn, "work", allow=False)
    check(not (project / "made-1").exists(), "declined, it does not run")
    finish(send(phone, "work", bash % (project, "made-2")), "work", allow=True)
    check((project / "made-2").exists(), "approved, it runs, asking once")
    finish(send(phone, "work", 'CALL edit_file {"path": "notes.txt", "old_text": "plain", "new_text": "changed"}'), "work", allow=False)
    check((project / "notes.txt").read_text() == "plain notes", "an edit waits too")
    finish(send(phone, "work", 'CALL read_file {"path": "notes.txt"}'), "work")
    check("1: plain notes" in seen[-1] or '"plain notes' in seen[-1].replace("\\", ""), "a project file is read unasked: " + seen[-1][-600:])
    for path in (".env", "link.txt", "../home/outside.txt", str(home / "outside.txt"), str(state / "runtime.json"), "sub/../.env"):
        finish(send(phone, "work", 'CALL read_file {"path": "%s"}' % path), "work", allow=False)
        check(SECRET not in seen[-1], "a declined file is not read: " + path)
    finish(send(phone, "work", 'CALL search_files {"pattern": "planted", "include_hidden": true}'), "work", allow=False)

    # The ways around it.
    for message in ("/security full", " /security full", "/model x", "/anything"):
        check(phone("POST", "/chat/work", {"message": message})[0] == 403, "no command: " + message)
        check(phone("POST", "/chat/work/queue", {"message": message})[0] == 403, "nor queued: " + message)
    for body in ({"message": "x", "security_mode": "full"}, {"message": "x", "agent_md": "---\npermission:\n  bash: allow\n---\n"}):
        check(phone("POST", "/chat/fresh", body)[0] == 403, "no settings in a message: %r" % body)
    check(phone("PUT", "/chat/work/security-mode", {"mode": "full"})[0] == 403, "no change of mode")
    check(phone("PUT", "/chat/work/agent", {"agent_md": "---\n---\n"})[0] == 403, "no agent of its own")
    check(phone("GET", "/workspace/file?path=" + urllib.parse.quote(str(home / "outside.txt")))[0] == 403, "no files")
    for path in ("/chat/work/../../phone-access", "//phone-access", "/phone-access/", "/PHONE-ACCESS", "/chat/work%2Finput", "/chat/work/input/", "/phone%2Daccess"):
        check(phone("POST", path, {"choice": 0})[0] in (403, 404), "no odd path: " + path)
    check(phone("HEAD", "/connections")[0] == 403 and phone("PATCH", "/configuration/defaults", {})[0] == 403, "no other method")
    # A new session, a queued message, and a subagent are held to the same.
    finish(send(phone, "fresh", bash % (project, "made-3")), "fresh", allow=False)
    slow = send(phone, "work", bash % (project, "made-4"))
    until(lambda: waiting("work"), "the first waits")
    check(phone("POST", "/chat/work/queue", {"message": bash % (project, "made-5")})[0] == 202, "a message is queued")
    owner("POST", "/chat/work/queue", {"message": "from the owner"})
    finish(slow, "work", allow=False)
    until(lambda: (waiting("work") or {}).get("input_prompt", "").find("made-5") > 0, "the queued one asks too")
    owner("POST", "/chat/work/input", {"choice": 2})
    until(lambda: not json.loads(owner("GET", "/runs")[1])["runs"], "all is quiet")
    check(not list(project.glob("made-[1345]")), "nothing ran unasked")
    # Even by an agent that is allowed everything.
    (state / "agents").mkdir(exist_ok=True)
    (state / "agents/boss.md").write_text("---\ntools:\n  bash: allow\n  create_subagent: allow\n---\nDelegate.\n")
    check(phone("PUT", "/chat/work/agent", {"agent": "boss"})[0] == 200, "a phone picks one of the owner's agents")
    finish(send(phone, "work", bash % (project, "made-9")), "work", allow=False)
    check(not (project / "made-9").exists(), "an agent's own permission does not skip the owner")
    call = 'CALL create_subagent {"name": "helper", "task": %s}' % json.dumps(bash % (project, "made-6"))
    finish(send(phone, "work", call), "work", allow=True)
    child = until(lambda: next((run for run in json.loads(owner("GET", "/runs")[1])["runs"] if run["chat"].startswith("sub-") and run["input_prompt"]), None), "its subagent asks too")
    owner("POST", "/chat/%s/input" % child["chat"], {"choice": 2})
    until(lambda: not json.loads(owner("GET", "/runs")[1])["runs"], "all is quiet again")
    check(not (project / "made-6").exists(), "and does not run")

    # When the owner writes there, the session follows its own mode again.
    finish(send(owner, "work", bash % (project, "made-7")), "work")
    check((project / "made-7").exists(), "the owner is not asked")
    finish(send(phones["full"], "work", bash % (project, "made-8")), "work")
    check((project / "made-8").exists(), "nor is a phone with full access")

    # The terminal is a permission of its own, off until the owner allows it.
    entries = {entry["level"]: entry for entry in json.loads(owner("GET", "/phone-access")[1])["phones"]}
    check(all(entry["terminal"] is False for entry in entries.values()), "no phone starts with a terminal")
    shell = {"name": "shell-1", "command": "", "user_shell": True, "rows": 24, "columns": 80}
    for level, phone in phones.items():
        answer = phone("POST", "/chat/work/terminals", shell)
        check(answer[0] == 403 and "terminal" in answer[1], "%s opens no shell: %r" % (level, answer))
    check(owner("PUT", "/phone-access/phones/" + entries["view"]["id"], {"terminal": "yes"})[0] == 400, "it is on or off")
    check(phones["view"]("PUT", "/phone-access/phones/" + entries["view"]["id"], {"terminal": True})[0] == 403, "no phone allows itself")
    # Allowed, even to a phone that only reads chosen sessions, it opens its own shell.
    check(owner("PUT", "/phone-access/phones/" + entries["view"]["id"], {"terminal": True, "sessions": ["work"]})[0] == 200, "allowing the terminal")
    phone = phones["view"]
    check(json.loads(phone("GET", "/phone-access/self")[1])["terminal"] is True, "the phone knows")
    check(json.loads(phones["ask"]("GET", "/phone-access/self")[1])["terminal"] is False, "and only that one")
    place = json.loads(phone("POST", "/chats/transient")[1])["chat"]
    check(phone("POST", "/chat/%s/terminals" % place, shell)[0] == 201, "it opens a shell")
    printed = []
    def show():
        connection = http.client.HTTPConnection("127.0.0.1", runtime["port"], timeout=30)
        connection.request("GET", "/chat/%s/terminals/shell-1/stream?offset=0" % place, headers={"Authorization": "Bearer " + tokens["view"], **VIA})
        response = connection.getresponse()
        try:
            while line := response.readline():
                if line.startswith(b'data: {'):
                    printed.append(base64.b64decode(json.loads(line[6:]).get("data", "")).decode(errors="replace"))
        except (OSError, http.client.HTTPException):
            pass
        printed.append("END")
    threading.Thread(target=show, daemon=True).start()
    until(lambda: printed, "it follows the shell")
    typed = lambda text: phone("POST", "/chat/%s/terminals/shell-1/input" % place, {"data": base64.b64encode(text.encode()).decode()})[0]
    check(typed("echo typed-$((40+2))\n") == 200, "it types")
    until(lambda: "typed-42" in "".join(printed), "the command runs: %r" % printed)
    check(phones["full"]("GET", "/chat/%s/terminals/shell-1/stream" % place)[0] == 403, "another phone does not see it")
    # It is the terminal and nothing more.
    for method, path in (("POST", "/chat/work"), ("POST", "/chat/%s" % place), ("GET", "/chat/private"), ("POST", "/chat/work/shell"), ("GET", "/connections"), ("PUT", "/chat/work/security-mode"), ("DELETE", "/chat/work/terminals")):
        check(phone(method, path, {"message": "x", "command": "id", "mode": "full"})[0] == 403, "still no %s %s" % (method, path))
    # Withdrawn, the open shell ends at once.
    check(owner("PUT", "/phone-access/phones/" + entries["view"]["id"], {"terminal": False, "sessions": None})[0] == 200, "withdrawing it")
    until(lambda: printed[-1] == "END", "its screen closes")
    check(typed("id\n") == 403, "it types no more")
    until(lambda: not [item for item in json.loads(owner("GET", "/chat/%s/terminals" % place)[1])["items"] if item.get("running")], "and the shell is stopped")

    # Chosen sessions: the others do not exist for it.
    listed = json.loads(owner("GET", "/phone-access")[1])["phones"]
    ident = next(entry["id"] for entry in listed if entry["level"] == "full")
    check(owner("PUT", "/phone-access/phones/" + ident, {"sessions": ["work"]})[0] == 200, "choosing sessions")
    phone = phones["full"]
    for path in ("/chats", "/chats?view=selection", "/sessions", "/runs", "/sidebar/order", "/chats/search?q=hello"):
        answer = phone("GET", path)
        zipped = ask("GET", path, token=tokens["full"], headers={**VIA, "Accept-Encoding": "gzip"})
        check(zipped[0] == 200 and zipped[1][:1] == "{", "a browser reads it as well")
        check(answer[0] == 200 and "private" not in answer[1], "%s hides it: %r" % (path, answer))
        check("private" in owner("GET", path)[1] or path in ("/runs", "/sidebar/order"), "%s has it for the owner" % path)
    check('"work"' in phone("GET", "/chats")[1] and "hello from work" in phone("GET", "/chat/work")[1], "the chosen one stays")
    for method, path in (("GET", "/chat/private"), ("GET", "/chat/private/events"), ("POST", "/chat/private"), ("DELETE", "/chat/private"), ("GET", "/chat/%70rivate"),
                         ("GET", "/changes"), ("GET", "/changes?chat=private"), ("GET", "/changes/1"), ("GET", "/usage"), ("POST", "/chats/transient"), ("POST", "/chat/work/fork"), ("POST", "/runs/1/cancel")):
        check(phone(method, path, {"message": "x"})[0] == 403, "it may not %s %s" % (method, path))
    events = []
    def follow():
        connection = http.client.HTTPConnection("127.0.0.1", runtime["port"], timeout=30)
        connection.request("GET", "/runs/events", headers={"Authorization": "Bearer " + tokens["full"], **VIA})
        response = connection.getresponse()
        try:
            while line := response.readline():
                events.append(line.decode())
        except (OSError, http.client.HTTPException):
            pass
        events.append("END")
    threading.Thread(target=follow, daemon=True).start()
    until(lambda: any("run_snapshot" in line for line in events), "it follows events")
    finish(send(owner, "private", "again"), "private")
    finish(send(owner, "work", "again"), "work")
    until(lambda: any('"work"' in line for line in events), "it hears about its session")
    check(not any("private" in line for line in events), "and not about the others: %r" % events)
    check(owner("PUT", "/phone-access/phones/" + ident, {"level": "nope"})[0] == 400 and owner("PUT", "/phone-access/phones/" + ident, {"sessions": "x"})[0] == 400, "nonsense is refused")
    owner("PUT", "/phone-access", {"on": False})
    until(lambda: events[-1] == "END", "off ends every stream")
    check(phone("GET", "/chats")[0] == 401, "and every phone")
    frontend.stdin.close()
    frontend.wait(timeout=10)
    until(lambda: not (state / "runtime.json").exists(), "the runtime ends")
print("phone limits: ok (%d routes)" % len(routes))
