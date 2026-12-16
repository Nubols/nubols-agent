#!/usr/bin/env python3
"""Offline tiny coding jobs through real HTTP/tools, concurrency and turn restart."""
from concurrent.futures import ThreadPoolExecutor
import http.client
import http.server
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())
active = peak = 0
mutex = threading.Lock()
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        global active, peak
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        messages = body["messages"]
        last = max(i for i,m in enumerate(messages) if m["role"] == "user" and "[status] " not in m["content"])
        prompt = messages[last]["content"]
        tools = [m for m in messages[last+1:] if m["role"] == "tool"]
        name = args = None
        if any("You generate descriptive conversation titles." in m.get("content","") for m in messages if m["role"] == "system"):
            answer = "Fixture coding job"
        elif prompt.startswith("JOB_"):
            index = int(prompt[4:]); count = len(tools)
            if count == 0: name,args = "read_file",{"path":f"job-{index}.py"}
            elif count == 1: name,args = "edit_file",{"path":f"job-{index}.py","old_text":"VALUE = 0","new_text":"VALUE = 1"}
            elif count == 2: name,args = "bash",{"cmd":f"python3 job-{index}.py"}
            answer = "DONE_" + prompt
        elif prompt == "INTERRUPT" and not tools:
            name,args = "bash",{"cmd":"echo $$ > interrupted.pid; sleep 60; echo survived > interrupted-finished"}
            answer = "unexpected"
        else: answer = "RECOVERED"
        with mutex: active += 1; peak = max(peak,active)
        try:
            time.sleep(.06)  # Make provider overlap observable, without a hanging barrier.
            delta = {"content":answer} if name is None else {"tool_calls":[{"index":0,"id":f"call-{len(tools)}","type":"function","function":{"name":name,"arguments":json.dumps(args)}}]}
            wire = ("data: " + json.dumps({"choices":[{"delta":delta,"finish_reason":"stop" if name is None else "tool_calls"}]}) + "\n\ndata: [DONE]\n\n").encode()
            self.send_response(200); self.send_header("Content-Type","text/event-stream"); self.send_header("Content-Length",str(len(wire))); self.end_headers()
            self.wfile.write(wire)
        except (BrokenPipeError,ConnectionResetError): pass
        finally:
            with mutex: active -= 1

provider = http.server.ThreadingHTTPServer(("127.0.0.1",0),Provider)
threading.Thread(target=provider.serve_forever,daemon=True).start()
def wait(predicate, description):
    deadline = time.monotonic()+8
    while time.monotonic()<deadline:
        if predicate(): return
        time.sleep(.02)
    raise AssertionError(description)
def alive(pid):
    try:
        value = Path(f"/proc/{pid}/stat").read_text()
        return value[value.rfind(")")+2:].split()[0] not in ("Z","X")
    except FileNotFoundError: return False

try:
    with tempfile.TemporaryDirectory(prefix="nubols-reliability-jobs-") as directory:
        root = Path(directory); state = root/"state"; (state/"chats").mkdir(parents=True); (state/"agents").mkdir(exist_ok=True)
        with socket.socket() as sock:
            sock.bind(("127.0.0.1",0)); port = sock.getsockname()[1]
        write_config(state / 'config.json', json.dumps({"port":port,"http_token":"workload-test","provider":"openai","model":"fixture","api_key":"test-only","url":f"http://127.0.0.1:{provider.server_port}/v1/chat/completions","auto_summarize":False}))
        (state/"agents/runner.md").write_text("---\npermission:\n  read_file: allow\n  edit_file: allow\n  bash: allow\n---\nComplete the tiny coding task.\n")
        env = {k:v for k,v in os.environ.items() if not k.startswith("NUBOLS_")}; env["HOME"] = directory
        process = None; logs = []
        def request(path, body=None, stream=False, method=None):
            connection = http.client.HTTPConnection("127.0.0.1",port,timeout=15)
            try:
                connection.request(method or ("GET" if body is None else "POST"),path,None if body is None else json.dumps(body),{"Authorization":"Bearer workload-test","Content-Type":"application/json"})
                response = connection.getresponse()
                assert response.status == 200, (path,response.status,response.read())
                if not stream: return json.loads(response.read())
                events = []
                deadline = time.monotonic() + 20
                while True:
                    if time.monotonic() > deadline:
                        raise TimeoutError("fixture stream exceeded its total deadline")
                    line = response.fp.readline()
                    if not line: break
                    if line.startswith(b"data: {"):
                        events.append(json.loads(line[6:]))
                        if events[-1].get("type") == "stream_end": break
                    elif line.strip() == b"data: [DONE]":
                        events.append({"type":"stream_end"}); break
                return events
            finally: connection.close()
        def start():
            log = (root/f"runtime-{len(logs)}.log").open("w"); logs.append(log)
            proc = subprocess.Popen([binary,"--serve","--workspace",directory,"--nubols-dir",str(state)],env=env,stdout=log,stderr=log)
            # Health shape is intentionally not needed by the workload contract.
            def reachable():
                assert proc.poll() is None,"runtime exited"
                try: request("/health/ready"); return True
                except OSError: return False
            wait(reachable,"runtime startup")
            return proc
        def seed(name):
            (state/f"chats/{name}.json").write_text(json.dumps([{"role":"assistant","content":"Prior checkpoint"}]))
            (state/f"chats/{name}.session").write_text(json.dumps({"cwd":directory,"workspace_root":directory,"project_root":directory,"agent_name":"runner"}))
        def turn(name,prompt): return request("/chat/"+name,{"message":prompt},True)
        try:
            for index in range(32):
                seed(f"job-{index}")
                (root/f"job-{index}.py").write_text(f"from pathlib import Path\nVALUE = 0\nassert VALUE == 1\nPath('artifact-{index}.txt').write_text('verified')\nprint('OK')\n")
            seed("recovery")
            process = start()
            # Apply the profile through the real session API; seeded metadata alone is not authoritative.
            profile = {"agent_md":"---\npermission:\n  read_file: allow\n  edit_file: allow\n  bash: allow\nhooks: []\n---\nComplete the tiny coding job."}
            for name in [f"job-{i}" for i in range(32)]+["recovery"]: request(f"/chat/{name}/agent",profile,method="PUT")
            with ThreadPoolExecutor(max_workers=4) as pool:
                for group in range(8):
                    futures = [pool.submit(turn,f"job-{i}",f"JOB_{i}") for i in range(group*4,group*4+4)]
                    for future in futures:
                        events = future.result()
                        assert events and events[-1]["type"] == "stream_end",events
                        assert not any(e.get("type") == "error" for e in events),events
            assert peak >= 3, ("jobs were not actually concurrent",peak)
            for index in range(32):
                assert (root/f"artifact-{index}.txt").read_text() == "verified"
                history = json.loads((state/f"chats/job-{index}.json").read_text())
                assert history[0]["content"] == "Prior checkpoint",history
                assert any(m.get("content") == f"DONE_JOB_{index}" for m in history),history
                results = [m for m in history if m.get("role") == "tool_result"]
                assert len(results) == 3 and all(not m.get("result",{}).get("error") for m in results),results
            for stop_signal in (signal.SIGTERM, signal.SIGKILL):
                request("/chat/recovery/agent",profile,method="PUT")
                (root/"interrupted.pid").unlink(missing_ok=True)
                with ThreadPoolExecutor(max_workers=1) as pool:
                    interrupted = pool.submit(turn,"recovery","INTERRUPT")
                    wait(lambda:(root/"interrupted.pid").exists(),"Bash never started")
                    pid = int((root/"interrupted.pid").read_text())
                    process.send_signal(stop_signal); process.wait(timeout=5)
                    try: interrupted.result(timeout=5)
                    except (OSError,http.client.HTTPException): pass
                wait(lambda:not alive(pid),"interrupted command survived runtime termination")
                assert not (root/"interrupted-finished").exists()
                checkpoint = json.loads((state/"chats/recovery.json").read_text())
                assert checkpoint[0]["content"] == "Prior checkpoint",checkpoint
                process = start()
                events = turn("recovery","RECOVER")
                assert events[-1]["type"] == "stream_end",events
                recovered = json.loads((state/"chats/recovery.json").read_text())
                assert recovered[:len(checkpoint)] == checkpoint,"restart overwrote durable checkpoint"
                assert any(m.get("content") == "RECOVERED" for m in recovered),recovered
            print(f"PASS: 32 coding jobs, overlap {peak}, real read/edit/Bash artifacts, durable history and SIGTERM/SIGKILL interrupted-turn restart")
        finally:
            if process and process.poll() is None:
                process.terminate()
                try: process.wait(timeout=5)
                except subprocess.TimeoutExpired: process.kill(); process.wait()
            for log in logs: log.close()
finally:
    provider.shutdown(); provider.server_close()
