#!/usr/bin/env python3
"""The shared local runtime: one per .nubols directory for every frontend, held
by leases, ending once idle; several terminal frontends at once; and the
connections the terminal and the desktop app share; and crashes on either side."""
import fcntl, http.client, http.server, json, os, pty, re, select, shutil, signal, socket, ssl, stat, struct, subprocess, sys, tempfile, termios, threading, time
from pathlib import Path
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())


def check(condition, message):
    if not condition:
        raise SystemExit("FAIL: " + message)


with tempfile.TemporaryDirectory(prefix="nubols-shared-") as temp:
    home = Path(temp) / "home"
    state = home / ".nubols"
    state.mkdir(parents=True)
    write_config(state / "config.json", json.dumps({"provider": "mock", "model": "mock-model", "url": "http://127.0.0.1:1"}))
    env = {k: v for k, v in os.environ.items() if not k.startswith("NUBOLS_")}
    env.update(HOME=str(home), NUBOLS_SHARED_RUNTIME_IDLE_SECONDS="2", NUBOLS_MODELS_PREFETCH="0", NUBOLS_MODELS_FETCH="0")

    def attach():
        process = subprocess.Popen([binary, "--local-runtime"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env, cwd=temp)
        line = process.stdout.readline()
        details = json.loads(line)
        check("port" in details, "attach printed no endpoint: %r" % line)
        return process, details

    def request(details, method, path, body=None, token=True, headers=None):
        connection = http.client.HTTPConnection("127.0.0.1", details["port"], timeout=10)
        sent = dict(headers or {})
        if token:
            sent["Authorization"] = "Bearer " + details["token"]
        if body is not None:
            sent["Content-Type"] = "application/json"
        connection.request(method, path, json.dumps(body) if body is not None else None, sent)
        response = connection.getresponse()
        data = response.read()
        return response.status, (json.loads(data) if data and response.getheader("Content-Type", "").startswith("application/json") else None)

    def runtime_pid():
        return json.loads((state / "runtime.json").read_text())["pid"]

    def alive(pid):
        try:
            os.kill(pid, 0)
            return True
        except ProcessLookupError:
            return False

    # Several frontends starting at once share one runtime.
    first, endpoint = attach()
    others = [attach() for _ in range(3)]
    check(all(details["port"] == endpoint["port"] and details["token"] == endpoint["token"] for _, details in others),
          "every frontend gets the same runtime")
    if sys.platform == "linux":
        # Windows reserves blocks of ports from 49152 up, which WSL cannot relay.
        check(20000 <= endpoint["port"] <= 32767, "the port is one Windows can reach: %s" % endpoint["port"])
    pid = runtime_pid()
    check(stat.S_IMODE((state / "runtime.json").stat().st_mode) == 0o600, "runtime.json is owner-only")
    check(subprocess.run([binary, "--internal-shared-runtime", "--nubols-dir", str(state)], env=env, cwd=temp,
                         timeout=30).returncode == 3, "a second runtime for the same directory refuses to start")
    check(request(endpoint, "GET", "/connections", token=False)[0] == 401, "the runtime needs its token")

    # Two terminal frontends follow it at once; neither replaces the other.
    received = {"a": [], "b": []}

    def follow(client):
        connection = http.client.HTTPConnection("127.0.0.1", endpoint["port"], timeout=30)
        connection.request("GET", "/frontend/events?client=" + client, headers={"Authorization": "Bearer " + endpoint["token"]})
        response = connection.getresponse()
        while True:
            line = response.fp.readline()
            if not line:
                return
            if line.startswith(b"data: "):
                received[client].append(json.loads(line[6:]))

    for client in received:
        threading.Thread(target=follow, args=(client,), daemon=True).start()
    time.sleep(0.5)
    status, created = request(endpoint, "POST", "/chats/transient")
    check(status == 201, "a chat opens")
    chat = created["chat"]
    for client in received:
        check(request(endpoint, "PUT", "/frontend/focus", {"chat": chat, "client": client})[0] == 200, "focus is per client")
    request(endpoint, "POST", "/chat/" + chat, {"message": "hello"})
    deadline = time.time() + 15
    while time.time() < deadline and not all(any(e.get("type") == "run_status" for e in events) for events in received.values()):
        time.sleep(0.1)
    check(all(any(e.get("type") == "run_status" for e in events) for events in received.values()),
          "both frontends follow the runtime's runs: %r" % {k: [e.get("type") for e in v] for k, v in received.items()})

    # The connections the terminal and the app share.
    status, _ = request(endpoint, "POST", "/connections", {"name": "box", "address": "me@box", "workspace": "/srv"})
    check(status == 201, "a connection is saved")
    check(request(endpoint, "POST", "/connections", {"name": "box", "address": "me@box", "workspace": "/srv"})[0] == 200,
          "saving it again is not an error")
    check(request(endpoint, "POST", "/connections", {"name": "box", "address": "me@other"})[0] == 409, "a taken name is refused")
    check(request(endpoint, "POST", "/connections", {"name": "cloud", "address": "me@x"})[0] == 400, "reserved names are refused")
    saved = home / ".config/nubols/connections/box.json"
    check(json.loads(saved.read_text()) == {"address": "me@box", "workspace": "/srv"}, "it is the terminal's file")
    listed = subprocess.run([binary, "connections", "list"], env=env, capture_output=True, text=True, timeout=10).stdout
    check("box" in listed and "me@box" in listed, "the terminal lists it: %r" % listed)
    status, data = request(endpoint, "GET", "/connections")
    check(data == {"connections": [{"name": "box", "address": "me@box", "workspace": "/srv"}], "cloud": False}, "listed: %r" % data)
    check(request(endpoint, "DELETE", "/connections/box")[0] == 204 and not saved.exists(), "a connection is forgotten")
    check(request(endpoint, "DELETE", "/connections/box")[0] == 404, "forgetting it twice says so")

    cloud = {"origin": "https://cloud.example", "workspace_id": "ws", "token": "nubols_device_x", "url": "https://cloud.example/w/ws"}
    check(request(endpoint, "PUT", "/connections/cloud", cloud)[0] == 200, "a Cloud session is saved")
    cloud_file = home / ".config/nubols/cloud.json"
    check(stat.S_IMODE(cloud_file.stat().st_mode) == 0o600, "the Cloud session is owner-only")
    status, data = request(endpoint, "GET", "/connections/cloud")
    check(data["cloud"] == dict(cloud, auto_connect=True), "the Cloud session reads back: %r" % data)
    check(request(endpoint, "PUT", "/connections/cloud", dict(cloud, origin="ftp://x"))[0] == 400, "a bad origin is refused")
    check(request(endpoint, "DELETE", "/connections/cloud")[0] == 204 and not cloud_file.exists(), "the Cloud session is forgotten")
    check(request(endpoint, "GET", "/connections/cloud")[1] == {"cloud": None}, "none is left")

    # It stays while any frontend holds it, and ends once none does.
    first.stdin.close()
    first.wait(timeout=10)
    time.sleep(4)
    check(alive(pid), "the runtime outlives the frontend that started it")
    for process, _ in others:
        process.kill()
        process.wait(timeout=10)
    deadline = time.time() + 15
    while time.time() < deadline and alive(pid):
        time.sleep(0.2)
    check(not alive(pid), "the runtime ends once no frontend holds it")
    check(not (state / "runtime.json").exists(), "it removes runtime.json")

    # The next frontend starts a fresh one.
    again, details = attach()
    check(details["port"] and runtime_pid() != pid, "a new runtime starts after the last ended")
    again.stdin.close()
    again.wait(timeout=10)
    pid = runtime_pid()
    deadline = time.time() + 15
    while time.time() < deadline and alive(pid):
        time.sleep(0.2)
    check(not alive(pid), "that one ends too")

prompts = []


class Provider(http.server.BaseHTTPRequestHandler):
    """A reply that takes a while: its first part, then the rest."""

    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if "You generate descriptive conversation titles." in request.get("system", ""):
            self.wfile.write(b'data: {"type":"text","content":"Crash"}\n\ndata: [DONE]\n\n')
            return
        prompts.append(request["messages"][-1]["content"])
        try:
            self.wfile.write(b'data: {"type":"text","content":"FIRST_PART "}\n\n')
            self.wfile.flush()
            time.sleep(3)
            self.wfile.write(b'data: {"type":"text","content":"SECOND_PART"}\n\ndata: [DONE]\n\n')
        except OSError:
            pass


def tls_relay(target, cert, key):
    """A stand-in Cloud address: TLS on a free port, passed through to `target`."""
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    server = socket.socket()
    server.bind(("127.0.0.1", 0))
    server.listen(16)

    def pump(src, dest):
        try:
            while data := src.recv(65536):
                dest.sendall(data)
        except OSError:
            pass
        for end in (src, dest):
            try:
                end.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def serve(client):
        try:
            secure = tls.wrap_socket(client, server_side=True)
        except OSError:
            return client.close()
        upstream = socket.create_connection(("127.0.0.1", target))
        threading.Thread(target=pump, args=(secure, upstream), daemon=True).start()
        pump(upstream, secure)

    def accept():
        while True:
            try:
                client, _ = server.accept()
            except OSError:
                return
            threading.Thread(target=serve, args=(client,), daemon=True).start()

    threading.Thread(target=accept, daemon=True).start()
    return server


def terminal(folder, env):
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 100, 0, 0))
    process = subprocess.Popen([binary], stdin=slave, stdout=slave, stderr=slave, env=env, cwd=folder, start_new_session=True)
    os.close(slave)
    output = bytearray()

    def until(done, seconds=15):
        deadline = time.monotonic() + seconds
        while not done():
            assert time.monotonic() < deadline, output.decode(errors="replace")[-1500:]
            if select.select([master], [], [], 0.05)[0]:
                try:
                    output.extend(os.read(master, 65536))
                except OSError:
                    time.sleep(0.05)

    return process, master, output, until


def gone(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0] == "Z"
    except (OSError, IndexError):
        return True


with tempfile.TemporaryDirectory(prefix="nubols-shared-crash-") as temp:
    home = Path(temp) / "home"
    state = home / ".nubols"
    state.mkdir(parents=True)
    provider = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    write_config(state / "config.json", json.dumps({"provider": "mock", "model": "mock-model",
                                                    "url": f"http://127.0.0.1:{provider.server_port}/agent"}))
    env = {k: v for k, v in os.environ.items() if not k.startswith("NUBOLS_")}
    env.update(HOME=str(home), TERM="xterm-256color", NUBOLS_SHARED_RUNTIME_IDLE_SECONDS="2", NUBOLS_MODELS_PREFETCH="0")

    # A terminal that dies mid-turn leaves the turn to finish: others may watch it.
    process, master, output, until = terminal(temp, env)
    until(lambda: b"> " in output)
    pid = json.loads((state / "runtime.json").read_text())["pid"]
    os.write(master, b"PROMPT_ONE\r")
    until(lambda: b"FIRST_PART" in output)
    process.kill()
    process.wait()
    os.close(master)
    check(not gone(pid), "the runtime outlives a terminal that crashed during a turn")
    deadline = time.time() + 20
    while time.time() < deadline and not gone(pid):
        time.sleep(0.2)
    check(gone(pid), "it ends once the turn is done and nothing holds it")
    saved = "".join(f.read_text() for f in (state / "chats").glob("*.json"))
    check("PROMPT_ONE" in saved and "SECOND_PART" in saved, "the whole reply is saved: " + saved[-500:])
    check(prompts == ["PROMPT_ONE"], "the turn ran once: %r" % prompts)

    # A runtime that crashes ends its terminals, which say so.
    process, master, output, until = terminal(temp, env)
    until(lambda: b"> " in output)
    os.kill(json.loads((state / "runtime.json").read_text())["pid"], signal.SIGKILL)
    until(lambda: process.poll() is not None)
    os.close(master)
    check(process.returncode == 1 and b"Nubols stopped unexpectedly." in output, "the terminal reports the crash")
    provider.shutdown()

# A terminal follows a Cloud sign-in that the app saves or removes while it runs.
with tempfile.TemporaryDirectory(prefix="nubols-shared-follow-") as temp:
    root = Path(temp)
    for name in ("home", "cloud"):
        (root / name / ".nubols").mkdir(parents=True)
        write_config(root / name / ".nubols" / "config.json",
                     json.dumps({"provider": "mock", "model": "mock-model", "url": "http://127.0.0.1:1"}))
    cert, key = root / "test.crt", root / "test.key"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1", "-keyout", str(key),
                    "-out", str(cert), "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1"],
                   check=True, capture_output=True)
    base = {k: v for k, v in os.environ.items() if not k.startswith("NUBOLS_")}
    # Another runtime stands in for the Cloud one.
    cloud = subprocess.Popen([binary, "--local-runtime"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             env=dict(base, HOME=str(root / "cloud")), cwd=temp)
    cloud_runtime = json.loads(cloud.stdout.readline())
    relay = tls_relay(cloud_runtime["port"], cert, key)
    env = dict(base, HOME=str(root / "home"), TERM="xterm-256color", NUBOLS_SHARED_RUNTIME_IDLE_SECONDS="2",
               NUBOLS_MODELS_PREFETCH="0", NUBOLS_CLOUD_URL="https://cloud.test", SSL_CERT_FILE=str(cert))
    process, master, output, until = terminal(temp, env)
    until(lambda: b"> " in output)
    shared = json.loads((root / "home" / ".nubols" / "runtime.json").read_text())

    def as_app(method, path, body=None):
        connection = http.client.HTTPConnection("127.0.0.1", shared["port"], timeout=10)
        connection.request(method, path, json.dumps(body) if body is not None else None,
                           {"Authorization": "Bearer " + shared["token"], "Content-Type": "application/json"})
        return connection.getresponse().status

    def runtimes_in_chats():
        begin = len(output)
        os.write(master, b"/chats\r")
        until(lambda: re.search(rb"Runtime .*?\((\d)/(\d)\)", bytes(output[begin:])))
        count = int(re.findall(rb"Runtime .*?\((\d)/(\d)\)", bytes(output[begin:]))[-1][1])
        os.write(master, b"\x03")
        time.sleep(0.5)
        return count

    check(runtimes_in_chats() == 1, "only Local before the app signs in")
    check(as_app("PUT", "/connections/cloud", {"origin": "https://cloud.test", "workspace_id": "w1",
                                               "token": cloud_runtime["token"],
                                               "url": "https://127.0.0.1:%d" % relay.getsockname()[1]}) == 200,
          "the app saves a Cloud sign-in")
    check(runtimes_in_chats() == 2, "/chats shows the Cloud runtime the app signed in to")
    check(as_app("DELETE", "/connections/cloud") == 204, "the app disconnects Cloud")
    check(runtimes_in_chats() == 1, "/chats drops it once the app disconnects")
    os.write(master, b"/exit\r")
    until(lambda: process.poll() is not None)
    os.close(master)
    relay.close()
    cloud.stdin.close()
    cloud.wait(timeout=10)


# An updated app does not join the version it replaces, unless that is in use.
with tempfile.TemporaryDirectory(prefix="nubols-updated-") as temp:
    home = Path(temp) / "home"
    (home / ".nubols").mkdir(parents=True)
    write_config(home / ".nubols/config.json", json.dumps({"provider": "mock", "model": "mock-model", "url": "http://127.0.0.1:1"}))
    env = {k: v for k, v in os.environ.items() if not k.startswith("NUBOLS_")}
    env.update(HOME=str(home), NUBOLS_SHARED_RUNTIME_IDLE_SECONDS="8", NUBOLS_MODELS_PREFETCH="0", NUBOLS_MODELS_FETCH="0")
    copies = {}
    for name in ("old", "new"):
        folder = Path(temp) / "runtimes" / name
        folder.mkdir(parents=True)
        copies[name] = shutil.copy2(binary, folder / "nubols")

    def join(program):
        process = subprocess.Popen([program, "--local-runtime"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env, cwd=temp)
        return process, json.loads(process.stdout.readline())["port"]

    old, port = join(copies["old"])
    new, shared = join(copies["new"])
    check(shared == port, "it joins one in use")
    new.stdin.close(), new.wait()
    old.stdin.close(), old.wait()
    terminal, shared = join(binary)
    check(shared == port, "another program joins whichever runs")
    terminal.stdin.close(), terminal.wait()
    began = time.time()
    new, fresh = join(copies["new"])
    running = json.loads((home / ".nubols/runtime.json").read_text())
    check(fresh != port and running["executable"] == str(Path(copies["new"]).resolve()), "it replaces one nobody uses: %s" % running["executable"])
    check(time.time() - began < 6, "at once: %.1f s" % (time.time() - began))
    new.stdin.close(), new.wait()
    os.kill(running["pid"], signal.SIGTERM)
print("PASS: shared runtime")
