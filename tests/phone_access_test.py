#!/usr/bin/env python3
"""The user's phones on the shared runtime: off by default, pairing with a
one-time code, one key per phone, and what a phone may not do."""
import re
import http.client, json, os, stat, subprocess, sys, tempfile, threading, time
from pathlib import Path
from nubols_home import write_config
from remote_device import Device

binary = str(Path(sys.argv[1]).resolve())
APP = "https://nubols.com"
HOST = "pc.tail1234.ts.net:7443"

# Stands in for Tailscale: `mode` says how it is, `calls` keeps what was asked.
TAILSCALE = """#!/usr/bin/env python3
import json, sys, time
from pathlib import Path
here = Path(__file__).parent
mode = (here / "mode").read_text().strip()
args = sys.argv[1:]
with open(here / "calls", "a") as calls:
    calls.write(" ".join(args) + "\\n")
if args[0] == "status":
    if mode == "down":
        sys.exit("failed to connect to local tailscaled")
    print("Warning: a client version differs")
    print(json.dumps({"BackendState": "NeedsLogin" if mode == "signed-out" else "Running",
                      "Self": {"DNSName": "" if mode == "no-name" else "pc.tail1234.ts.net.", "UserID": 7},
                      "User": {"7": {"LoginName": "me@example.com"}, "8": {"LoginName": "other@example.com"}}}))
elif mode == "approve" and args[-1] != "off":
    print("Serve is not enabled on your tailnet.\\nTo enable, visit:\\n\\n         https://login.tailscale.com/f/serve?node=abc\\n", file=sys.stderr)
    sys.exit(1)
"""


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


with tempfile.TemporaryDirectory(prefix="nubols-phone-") as temp:
    home, fake = Path(temp) / "home", Path(temp) / "fake"
    state = home / ".nubols"
    state.mkdir(parents=True)
    fake.mkdir()
    write_config(state / "config.json", json.dumps({"provider": "mock", "model": "mock-model", "url": "http://127.0.0.1:1"}))
    (fake / "tailscale").write_text(TAILSCALE)
    (fake / "tailscale").chmod(0o755)
    (fake / "mode").write_text("up")
    (fake / "calls").write_text("")
    env = {k: v for k, v in os.environ.items() if not k.startswith("NUBOLS_")}
    env.update(HOME=str(home), NUBOLS_SHARED_RUNTIME_IDLE_SECONDS="1", NUBOLS_MODELS_PREFETCH="0", NUBOLS_MODELS_FETCH="0",
               NUBOLS_TAILSCALE=str(fake / "tailscale"))
    saved = state / "phone-access.json"

    def attach():
        process = subprocess.Popen([binary, "--local-runtime"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env, cwd=temp)
        return process, json.loads(process.stdout.readline())

    def detach(process):
        process.stdin.close()
        process.wait(timeout=10)

    def ask(method, path, body=None, token=None, origin=None, login=None):
        connection = http.client.HTTPConnection("127.0.0.1", runtime["port"], timeout=20)
        headers = {"Content-Type": "application/json"}
        if token:
            headers["Authorization"] = "Bearer " + token
        if origin:
            headers["Origin"] = origin
        if login:
            headers["Tailscale-User-Login"] = login
        connection.request(method, path, json.dumps(body) if body is not None else None, headers)
        response = connection.getresponse()
        data = response.read()
        return response.status, (json.loads(data) if data[:1] in (b"{", b"[") else None), response.headers

    def owner(method, path, body=None):
        return ask(method, path, body, runtime["token"])[:2]

    def status():
        return owner("GET", "/phone-access")[1]

    def threads(pid):
        return len(os.listdir("/proc/%d/task" % pid)) if sys.platform == "linux" else 0

    def pid():
        return json.loads((state / "runtime.json").read_text())["pid"]

    # Off: nothing runs, nothing is written, and no origin or pairing is let in.
    frontend, runtime = attach()
    check(status() == {"on": False, "ready": False, "problem": None, "phones": [], "request": None, "account": False, "host": "", "name": "", "icon": "", "color": ""}, "off by default: %r" % status())
    check(not saved.exists() and (fake / "calls").read_text() == "", "off touches neither the disk nor Tailscale")
    check(owner("POST", "/phone-access/code")[0] == 409, "no code while off")
    check(ask("POST", "/phone-access/claim", {"code": ""})[0] == 401 and ask("POST", "/phone-access/session", {"id": "a"})[0] == 401, "no pairing while off")
    check(ask("OPTIONS", "/chats", origin=APP)[0] == 403, "the phone app's origin is refused while off")
    check(ask("GET", "/phone-access")[0] == 401, "the settings need the owner's token")

    # Each thing that can be missing says what to do; none of them stops the retries.
    before = threads(pid())
    (fake / "mode").write_text("down")
    owner("PUT", "/phone-access", {"on": True})
    until(lambda: (status()["problem"] or {}).get("code") == "not_running", "a stopped Tailscale is reported")
    for mode, code in (("signed-out", "signed_out"), ("approve", "needs_approval")):
        (fake / "mode").write_text(mode)
        until(lambda: (status()["problem"] or {}).get("code") == code, mode + " is reported")
    check(status()["problem"]["url"] == "https://login.tailscale.com/f/serve?node=abc", "the page to approve on: %r" % status())
    (fake / "mode").write_text("up")
    until(lambda: status()["ready"], "it continues by itself")
    until(lambda: threads(pid()) <= before, "no thread stays once the address is up", 5)
    check("serve --bg --yes --https=7443 http://127.0.0.1:%d\n" % runtime["port"] in (fake / "calls").read_text(), "the runtime's port is served")

    def device(origin=APP, login=None, **claim):
        return Device(lambda path, body: ask("POST", path, body, origin=origin, login=login)[:2], HOST, **claim)

    # Pairing: the code works once, and only for the key it came with.
    link = owner("POST", "/phone-access/code")[1]["link"]
    parts = re.fullmatch(re.escape(APP) + r"/app\?c=(\d+)#pair=pc\.tail1234\.ts\.net:7443/([0-9a-f]{32})", link)
    check(parts and parts[1] not in parts[2], "the link keeps the code after the #: " + link)
    code = parts[2]
    time.sleep(.01)
    check(owner("POST", "/phone-access/code")[1]["link"].split("#")[0] != link.split("#")[0], "each link is a new address, so no old copy of the page opens")
    newer = owner("POST", "/phone-access/code")[1]["link"][-32:]
    check(device(code=code).claimed[0] == 403, "a newer code replaces the last one")
    for wrong in ("", None, 5, newer[:-1], newer + "0", "0" * 32):
        check(device(code=wrong).claimed[0] == 403, "a wrong code is refused: %r" % (wrong,))
    for wrong in (None, "", 5, "A" * 88, device().key.public[:-4]):
        check(ask("POST", "/phone-access/claim", {"code": newer, "key": wrong}, origin=APP)[0] == 400, "a wrong key is refused: %r" % (wrong,))
    waiting = device(code=newer, name="First")
    check(waiting.claimed[0] == 200 and waiting.state() == (200, {"accepted": False}), "a phone asks: %r" % (waiting.claimed,))
    # Without a code: only from the Cloud page, only while the owner's account
    # lists this computer, and only from the owner's own devices.
    asks = lambda origin=APP, login="me@example.com": device(origin, login, name="iPad")
    check(asks().claimed[0] == 403, "the Cloud page is refused until the owner allows it")
    check(owner("PUT", "/phone-access", {"account": 1})[0] == 400, "account must be a boolean")
    check(owner("PUT", "/phone-access", {"account": True})[1]["account"] and status()["host"] == "pc.tail1234.ts.net:7443", "listed, with its address")
    check(json.loads(saved.read_text())["account"] is True, "the choice is kept")
    check(ask("OPTIONS", "/chats", origin=APP)[0] == 204 and ask("OPTIONS", "/chats", origin="https://x.apps.nubols.com")[0] == 403, "only the Cloud page is let in")
    for refused in (asks(origin="https://my.nubols.com"), asks(origin=None), asks(login="other@example.com"), asks(login=None)):
        check(refused.claimed[0] == 403, "asking without a code is refused: %r" % (refused.claimed,))
    check(status()["request"]["number"] == waiting.number, "refused devices do not replace the one waiting")
    tablet = asks()
    check(tablet.claimed[0] == 200 and status()["request"] == {"name": "iPad", "number": tablet.number}, "the owner's device asks without a code")
    check(tablet.state()[1] == {"accepted": False} and waiting.state()[0] == 403, "it waits, in place of the one before")
    check(owner("POST", "/phone-access/answer", {"accept": False, "number": tablet.number})[0] == 200, "refuse it")
    check(owner("PUT", "/phone-access", {"account": False})[1]["on"] and asks().claimed[0] == 403, "taken off the account, phone access stays on")
    code = owner("POST", "/phone-access/code")[1]["link"][-32:]
    first_device = device(code=code, name="José's\n" + "é" * 80)
    number = first_device.number
    # Names: the computer's own, and what the owner calls a phone.
    check(owner("PUT", "/phone-access", {"name": 5})[0] == 400, "a name is a text")
    check(owner("PUT", "/phone-access", {"name": "Home\n PC"})[1]["name"] == "Home PC" and json.loads(saved.read_text())["name"] == "Home PC", "the computer has a name")
    check(owner("PUT", "/phone-access", {"name": "  "})[1]["name"] == "" and owner("PUT", "/phone-access", {"name": "Home PC"})[0] == 200, "and can lose it")
    look = owner("PUT", "/phone-access", {"icon": "rocket", "color": "teal"})[1]
    check(look["icon"] == "rocket" and look["color"] == "teal" and look["name"] == "Home PC" and json.loads(saved.read_text())["icon"] == "rocket", "and an icon")
    check(owner("PUT", "/phone-access", {"icon": "<svg>"})[0] == 400 and owner("PUT", "/phone-access", {"color": 5})[0] == 400, "which is only a name")
    # It waits for the owner, who sees the same number.
    check(first_device.state()[1] == {"accepted": False} and first_device.ask("/phone-access/session", first_device.proof("0" * 64))[1] == {"accepted": False}, "it is told to wait")
    check(status()["request"]["number"] == number and len(number) == 5, "both show one number: %r" % status())
    check(ask("POST", "/phone-access/answer", {"accept": True, "number": number})[0] == 401, "it cannot accept itself")
    check(owner("POST", "/phone-access/answer", {"accept": True, "number": "x"})[0] == 409, "accepting names the number")
    check(owner("POST", "/phone-access/answer", {"accept": True, "number": number, "level": "all"})[0] == 400, "an unknown level is refused")
    check(owner("POST", "/phone-access/answer", {"accept": True, "number": number})[0] == 200, "the owner accepts")
    # Its key, and only its key, gets it a token; each question is good once.
    answer, told = first_device.state()
    check(answer == 200 and told["accepted"] and len(told["nonce"]) == 64, "and it is told so")
    session = lambda proof, **more: ask("POST", "/phone-access/session", proof, origin=APP, **more)[0]
    stranger = device(code="x")
    stranger.id = first_device.id
    check(session(stranger.proof(told["nonce"])) == 401, "another key is refused")
    check(session(first_device.proof(told["nonce"])) == 401, "a question is answered once, right or wrong")
    check(session(first_device.proof(first_device.state()[1]["nonce"], host="evil.tail9.ts.net:7443")) == 401, "an answer for another computer is refused")
    for wrong in ("", "x", "A" * 88, None):
        check(session({**first_device.proof(first_device.state()[1]["nonce"]), "signature": wrong}) == 401, "a wrong signature is refused: %r" % (wrong,))
    check(session({"id": first_device.id, "nonce": "0" * 64, "signature": "x"}) == 401 and session({"id": "zz"}) == 403, "made-up questions and devices are refused")
    proof = first_device.proof(first_device.state()[1]["nonce"])
    phone = ask("POST", "/phone-access/session", proof, origin=APP)[1]["token"]
    check(session(proof) == 401, "an answer cannot be sent again")
    check(len(phone) == 64 and phone != runtime["token"], "it gets a token of its own")
    check(device(code=code).claimed[0] == 403, "a code works once")
    listed = status()["phones"]
    check(len(listed) == 1 and listed[0]["name"].startswith("José's") and len(listed[0]["name"].encode()) <= 61, "it is listed: %r" % listed)
    check(ask("GET", "/phone-access/self", token=phone)[1]["computer"] == "Home PC", "a phone learns the computer's name")
    check(ask("GET", "/phone-access/self", token=phone)[1]["icon"] == "rocket", "and its icon")
    check(ask("PUT", "/phone-access", {"icon": "bug"}, token=phone)[0] == 403, "which it cannot change")
    renamed = owner("PUT", "/phone-access/phones/" + listed[0]["id"], {"name": "My iPhone"})[1]["phones"][0]
    check(renamed["name"] == "My iPhone" and renamed["level"] == listed[0]["level"], "a phone can be renamed: %r" % renamed)
    check(owner("PUT", "/phone-access/phones/" + listed[0]["id"], {"name": " "})[1]["phones"][0]["name"] == "My iPhone", "but not to nothing")
    check(set(listed[0]) == {"id", "name", "added", "seen", "level", "sessions", "terminal"}, "the list holds no secret")
    check(listed[0]["level"] == "ask" and listed[0]["sessions"] is None, "every session, asking first, unless told otherwise")
    check(stat.S_IMODE(saved.stat().st_mode) == 0o600 and phone not in saved.read_text() and first_device.key.public in saved.read_text(), "only the public key is kept, owner-only")

    # What a phone may do.
    check(ask("GET", "/chats", token=phone, origin=APP)[0] == 200, "a phone uses the runtime")
    answer, _, headers = ask("OPTIONS", "/chats", origin=APP)
    check(answer == 204 and headers["Access-Control-Max-Age"] == "600", "the phone app's origin is allowed")
    check(ask("OPTIONS", "/chats", origin="https://my.nubols.com")[0] == 403, "other sites are not")
    for method, path in (("GET", "/phone-access"), ("PUT", "/phone-access"), ("POST", "/phone-access/code"), ("GET", "/connections"),
                         ("GET", "/connections/cloud"), ("DELETE", "/phone-access/phones/" + listed[0]["id"])):
        check(ask(method, path, {}, token=phone)[0] == 403, "a phone may not " + method + " " + path)
    check(ask("GET", "/chats", token=phone[:-1])[0] == 401, "part of a token is refused")

    # Removing one phone ends what it reads and leaves the others alone.
    def pair(name, accept=True, **grant):
        made = device(code=owner("POST", "/phone-access/code")[1]["link"][-32:], name=name)
        check(owner("POST", "/phone-access/answer", {"accept": accept, "number": made.number, **grant})[0] == 200, "answering " + name)
        return made

    refused = pair("Stranger", accept=False)
    check(refused.state()[0] == 403, "a refused phone stays out")
    other_device = pair("iPad")
    other = other_device.session()
    tabs = [other_device.session() for _ in range(8)]
    check(ask("GET", "/chats", token=other)[0] == 401 and all(ask("GET", "/chats", token=tab)[0] == 200 for tab in tabs), "a device keeps its last eight tokens")
    other = tabs[-1]
    ended = threading.Event()

    def follow():
        connection = http.client.HTTPConnection("127.0.0.1", runtime["port"], timeout=60)
        connection.request("GET", "/runs/events", headers={"Authorization": "Bearer " + phone})
        response = connection.getresponse()
        following.set()
        try:
            response.read()
        except (http.client.HTTPException, OSError):
            pass
        ended.set()

    following = threading.Event()
    threading.Thread(target=follow, daemon=True).start()
    check(following.wait(10) and not ended.wait(1.2), "a phone follows a stream")
    check(owner("DELETE", "/phone-access/phones/" + listed[0]["id"])[0] == 200, "a phone is removed")
    check(ended.wait(5), "its stream ends")
    check(ask("GET", "/chats", token=phone)[0] == 401 and first_device.state()[0] == 403, "its token and key are worthless")
    check(ask("GET", "/chats", token=other)[0] == 200, "the other phone stays")
    check(owner("DELETE", "/phone-access/phones/" + listed[0]["id"])[0] == 404, "removing it twice says so")

    # While on, the runtime waits for phones; a restart keeps them.
    first = pid()
    detach(frontend)
    time.sleep(2.5)
    check(pid() == first and ask("GET", "/chats", token=other)[0] == 200, "it stays without a frontend")
    os.kill(first, 15)
    until(lambda: not (state / "runtime.json").exists(), "it ends when told to")
    until(lambda: (fake / "calls").read_text().endswith("serve --https=7443 off\n"), "and takes its address down")
    frontend, runtime = attach()
    until(lambda: status()["ready"], "the address is back after a restart")
    check(ask("GET", "/chats", token=other)[0] == 401, "tokens end with the runtime")
    other = other_device.session()
    check(ask("GET", "/chats", token=other)[0] == 200, "its phones do not")

    # Off again: tokens stop at once, the address goes, and it ends when idle.
    owner("PUT", "/phone-access", {"on": False})
    check((fake / "calls").read_text().endswith("serve --https=7443 off\n"), "the address is taken down")
    check(ask("GET", "/chats", token=other)[0] == 401 and other_device.state()[0] == 401, "no phone gets in while off")
    check([entry["name"] for entry in status()["phones"]] == ["iPad"], "phones are remembered")
    detach(frontend)
    until(lambda: not (state / "runtime.json").exists(), "it ends when idle again")

    # Ten days unused removes a phone; nine does not.
    kept = json.loads(saved.read_text())
    kept["on"] = True
    kept["phones"].append(dict(kept["phones"][0], id="abc", name="Old"))
    # From before phones had keys: it has to connect again.
    kept["phones"].append(dict(kept["phones"][0], id="abd", name="Token", key=""))
    kept["phones"][0]["seen"] = int(time.time()) - 9 * 86400
    kept["phones"][1]["seen"] = int(time.time()) - 10 * 86400
    saved.write_text(json.dumps(kept))
    frontend, runtime = attach()
    until(lambda: status()["ready"], "the address is back")
    check([entry["name"] for entry in status()["phones"]] == ["iPad"], "an unused phone is removed: %r" % status()["phones"])
    other = other_device.session()
    check(ask("GET", "/chats", token=other)[0] == 200, "one used nine days ago is not")
    # Leaving is the phone's to do as well.
    check(ask("DELETE", "/phone-access/self", token=other)[0] == 200 and ask("GET", "/chats", token=other)[0] == 401, "a phone can leave")
    check(status()["phones"] == [], "and is gone from the list")
    owner("PUT", "/phone-access", {"on": False})
    detach(frontend)
    until(lambda: not (state / "runtime.json").exists(), "it ends again")

    # A damaged file means off, not a runtime that cannot start.
    saved.write_text('{"on": tr')
    frontend, runtime = attach()
    check(status()["on"] is False, "a damaged file means off")
    detach(frontend)
    until(lambda: not (state / "runtime.json").exists(), "the last runtime ends")
print("phone access: ok")
