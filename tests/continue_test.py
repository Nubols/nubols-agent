#!/usr/bin/env python3
"""Offline startup continuation: project scope, legacy locations, and persistence."""
import fcntl, json, os, pty, re, select, struct, subprocess, sys, tempfile, termios, time
from pathlib import Path
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())
ansi = re.compile(rb"\x1b\[[0-?]*[ -/]*[@-~]")
with tempfile.TemporaryDirectory(prefix="nubols-continue-") as temp:
    root = Path(temp)
    project = root / "project"; nested = project / "src/deep"
    nested.mkdir(parents=True); (project / ".git").write_text("gitdir: ignored\n")
    other = root / "other"; other.mkdir()
    state = root / "state"; (state / "chats").mkdir(parents=True)
    write_config(state / 'config.json', json.dumps({"provider":"mock", "model":"mock-model", "url":"http://127.0.0.1:1"}))
    def seed(name, location, age):
        p = state / "chats" / (name + ".json")
        p.write_text(json.dumps([{"role":"user","content":"seed"},{"role":"assistant","content":"ANSWER_"+name}]))
        os.utime(p, (age, age))
        if location is not None: (state / "chats" / (name + ".session")).write_text(json.dumps(location))
    (state / "agents/reviewer.md").write_text("---\nname: reviewer\n---\nReview.\n")
    seed("old-local", {"agent":"reviewer","security_mode":"sandbox","cwd":str(project),"project_root":str(project)}, 10)
    seed("recent-local", {"model":"chosen-model","provider":"mock","reasoning_effort":"low","cwd":str(nested),"project_root":str(project)}, 20)
    seed("outside", {"cwd":str(other),"project_root":str(other)}, 30)
    seed("legacy", None, 40)
    seed("relative", {"cwd":"src/deep","workspace_root":str(project)}, 15)
    seed("missing", {"cwd":str(project / "deleted"),"project_root":str(project)}, 5)
    seed("child-one", {"cwd":str(nested), "project_root":str(project),
                       "kind":"subagent","parent_chat":"recent-local"}, 25)
    seed("child-two", {"cwd":str(nested), "project_root":str(project),
                       "kind":"subagent","parent_chat":"recent-local"}, 24)
    (state / "hooks.json").write_text(json.dumps({"hooks": [{"event":"webhook","path":"/selector-test","name":"selector-test","default":True,"prompt":"unused"}]}))
    legacy_before = (state / "chats/legacy.json").read_bytes()
    env = {k:v for k,v in os.environ.items() if not k.startswith("NUBOLS_")}
    env.update(HOME=temp, TERM="xterm-256color", NUBOLS_OPENCODE_GO_BASE_URL="http://127.0.0.1:1")
    class App:
        def __init__(self, directory):
            self.master, slave = pty.openpty()
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH",30,120,0,0))
            self.proc = subprocess.Popen([binary,"--continue","--workspace",str(directory),"--nubols-dir",str(state)],stdin=slave,stdout=slave,stderr=slave,env=env)
            os.close(slave); self.raw=bytearray()
        def text(self):
            while select.select([self.master],[],[],0)[0]:
                try: self.raw.extend(os.read(self.master,65536))
                except OSError: break
            return ansi.sub(b"",bytes(self.raw)).decode(errors="replace").replace("\r", "")
        def wait(self, needle):
            deadline=time.monotonic()+15
            while time.monotonic()<deadline:
                if needle in self.text(): return
                assert self.proc.poll() is None, self.text()
                time.sleep(.01)
            raise AssertionError(self.text())
        def send(self, text): os.write(self.master,text.encode())
        def close(self):
            self.proc.terminate()
            try:self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:self.proc.kill();self.proc.wait()
            os.close(self.master)
    def toggle_hooks(app, name, paused, key="s"):
        begin = len(app.raw); app.send(key)
        deadline = time.monotonic()+5
        while time.monotonic() < deadline:
            app.text()
            saved = json.loads((state / "chats" / (name+".session")).read_text())
            frame = bytes(app.raw[begin:])
            if saved.get("hooks_paused",False) == paused and frame:
                assert b"\x1b[?25h" not in frame and b"\x1b[?7h" not in frame, "S keeps picker mounted"
                assert b"A\x1b[J" not in frame, "S paints before clearing unused tail"
                return
            time.sleep(.01)
        raise AssertionError("Hook toggle did not persist and redraw")
    app=App(nested)
    try:
        app.wait("Ctrl+Q scope")
        first=app.text()
        assert "recent local" in first and "relative" in first and "old local" in first
        assert "outside" not in first and "legacy" not in first
        assert "├ child one" in first and "└ child two" in first, first
        assert first.index("recent local") < first.index("child one") < first.index("child two") < first.index("relative")
        assert first.index("recent local") < first.index("relative") < first.index("old local")
        assert str(project) in first and "directory missing" in first
        assert not (state / "chats/legacy.session").exists(), "listing preserves legacy metadata"
        # --continue shares the searchable /chats picker: actions use Ctrl.
        toggle_hooks(app,"recent-local",True,"\x13")
        toggle_hooks(app,"recent-local",False,"\x13")
        before_toggle = len(app.raw)
        app.send("\x11");app.wait("Continue All chats · Runtime Local (1/1)\n")
        toggle_output = bytes(app.raw[before_toggle:])
        assert b"\x1b[?25h" not in toggle_output and b"\x1b[?7h" not in toggle_output, "Q keeps the picker mounted"
        assert b"A\x1b[J" not in toggle_output, "Q paints before clearing the unused tail"
        assert "outside" in app.text() and "directory unknown" in app.text()
        app.send("\x11");time.sleep(.2);app.send("\r");app.wait("ANSWER_recent-local");app.wait("· Chosen-Model · Low")
        assert "Chat recent local" in app.text() and "· Chosen-Model · Low" in app.text(), app.text()
        assert "Agent Default" not in app.text() and "Security Default" not in app.text()
        app.send("/cwd\r");app.wait("Directory "+str(nested))
        begin = len(app.raw); app.send("/chats recent local\r")
        deadline=time.monotonic()+5
        while time.monotonic()<deadline:
            app.text()
            if "Sessions All chats · Runtime Local (1/1)" in re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", app.raw[begin:].decode(errors="replace")): break
            time.sleep(.01)
        else: raise AssertionError("Chat picker did not open")
        # /chats is searchable, so its actions use Ctrl+S and Ctrl+X.
        toggle_hooks(app,"recent-local",True,"\x13")
        toggle_hooks(app,"recent-local",False,"\x13")
        # The /chats argument starts as the search; Ctrl+U clears it.
        assert b"Search: recent local" in app.raw[begin:]
        begin = len(app.raw); app.send("\x15zzz-no-chat")
        deadline = time.monotonic()+5
        while b"Search: zzz-no-chat\xe2\x96\x8f  (0/" not in app.raw[begin:]:
            assert time.monotonic() < deadline, "typed letters filter instead of acting"
            app.text(); time.sleep(.01)
        assert b"No matches" in app.raw[begin:]
        saved = json.loads((state / "chats" / "recent-local.session").read_text())
        assert not saved.get("hooks_paused", False), "letters no longer toggle hooks in /chats"
        begin = len(app.raw); app.send("\x1b")
        deadline = time.monotonic()+5
        while b"type to filter" not in app.raw[begin:]:
            assert time.monotonic() < deadline, "Esc clears the search before closing"
            app.text(); time.sleep(.01)
        # Typing searches transcripts like GET /chats/search, not just titles.
        begin = len(app.raw); app.send("answer_recent")
        deadline = time.monotonic()+5
        # A matching parent includes its two subagents even when they do not match.
        while not re.search(rb"\(3/\d+\)", app.raw[begin:]):
            assert time.monotonic() < deadline, bytes(app.raw[begin:])[-600:]
            app.text(); time.sleep(.01)
        assert b"recent local" in app.raw[begin:] and b"No matches" not in app.raw[begin:]
        assert b"child one" in app.raw[begin:] and b"child two" in app.raw[begin:]
        app.send("\x03");time.sleep(.1)
        # Change chat twice. The second visit must use the chat's own model.
        for query, chat_label, prompt_label in [("old local", "Chat old local", "· reviewer · Mock-Model · Medium"),
                                                ("recent local", "Chat recent local", "· Chosen-Model · Low")]:
            app.raw.clear()
            app.send("/chats " + query + "\r")
            app.wait("Search: " + query)
            app.send("\r")
            app.wait(chat_label)
            app.wait(prompt_label)
        app.send("/exit\r");app.proc.wait(timeout=5)
    finally:app.close()
    assert (state / "chats/legacy.json").read_bytes()==legacy_before
    # Unknown legacy sessions remain accessible by explicitly toggling all chats.
    app=App(other)
    try:
        app.wait("Ctrl+Q scope");app.send("\x11");app.wait("directory unknown")
        app.send("\r");app.wait("Legacy chat has no reliable directory")
        app.wait("ANSWER_legacy")
        location=json.loads((state / "chats/legacy.session").read_text())
        assert location["cwd"]==str(other) and location["project_root"]==str(other)
    finally:app.close()
    empty=root / "empty";empty.mkdir();(empty / ".nubols").mkdir()
    app=App(empty)
    try:
        app.wait("No chats in this project.");app.send("\r");time.sleep(.2)
        assert "Where we left off" not in app.text()
        app.send("\x11");app.wait("recent local");app.send("\x03");app.wait("Tip:")
    finally:app.close()
    # A known missing cwd is never silently rebound to the launch directory.
    isolated=root / "isolated";isolated.mkdir();(isolated / ".git").mkdir()
    seed("gone", {"cwd":str(isolated / "gone"),"project_root":str(isolated)}, 50)
    app=App(isolated)
    try:
        app.wait("directory missing");app.send("\r");app.wait("Cannot open chat: saved directory is missing")
        assert json.loads((state / "chats/gone.session").read_text())["cwd"]==str(isolated / "gone")
        deadline = time.monotonic() + 5
        while app.text().count("Esc new chat") < 2:
            assert time.monotonic() < deadline, app.text()
            time.sleep(.01)
        app.send("\x03");app.wait("Tip:")
    finally:app.close()
    assert "--continue" in subprocess.check_output([binary,"--help"],text=True)
    assert subprocess.run([binary,"--resume"],capture_output=True).returncode != 0
print("PASS: project continuation, recent ordering, Q toggle, empty scope, legacy preservation/migration, absolute cwd, missing directories")
