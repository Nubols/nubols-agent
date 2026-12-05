#!/usr/bin/env python3
"""Disconnect/completion contract across every implemented streaming protocol."""
import http.server
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
from nubols_home import write_config

def wire(protocol,text,complete=False):
    if protocol == "openai_chat_completions":
        value = {"choices":[{"delta":{"content":text},"finish_reason":"stop" if complete else None}]}
    elif protocol == "anthropic_messages":
        value = {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":text}}
    elif protocol == "openai_responses": value = {"type":"response.output_text.delta","delta":text}
    else: value = {"type":"text","content":text}
    output = "data: " + json.dumps(value) + "\n\n"
    if complete:
        if protocol == "anthropic_messages": output += 'data: {"type":"message_stop"}\n\n'
        elif protocol == "openai_responses": output += 'data: {"type":"response.completed","response":{"status":"completed","output":[]}}\n\n'
        else: output += "data: [DONE]\n\n"
    return output.encode()

class Provider(http.server.BaseHTTPRequestHandler):
    attempts = {}
    def log_message(self, *_): pass
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        messages = body.get("messages",body.get("input",[]))
        content = next(m["content"] for m in messages if m.get("role") == "user")
        prompt = content if isinstance(content,str) else "".join(item.get("text","") for item in content)
        protocol = self.path.lstrip("/")
        key = (protocol,prompt); self.attempts[key] = self.attempts.get(key,0)+1
        if prompt == "DROP":
            self.connection.shutdown(socket.SHUT_RDWR); self.connection.close(); return
        payload = wire(protocol,"Partial answer")
        if prompt == "RECOVERY": payload = b"" if self.attempts[key] == 1 else wire(protocol,"Recovered",True)
        self.send_response(200); self.send_header("Content-Type","text/event-stream")
        if prompt == "TRUNCATED": self.send_header("Content-Length",str(len(payload)+100))
        self.end_headers(); self.wfile.write(payload); self.wfile.flush()
        self.close_connection = True; self.connection.shutdown(socket.SHUT_RDWR)

provider = http.server.ThreadingHTTPServer(("127.0.0.1",0),Provider)
threading.Thread(target=provider.serve_forever,daemon=True).start()
try:
    with tempfile.TemporaryDirectory(prefix="nubols-provider-drop-") as directory:
        root = Path(directory); state = root/"state"; state.mkdir()
        env = {k:v for k,v in os.environ.items() if not k.startswith("NUBOLS_")}; env["HOME"] = directory
        binary = str(Path(sys.argv[1]).resolve())
        def batch(prompt):
            return subprocess.run([binary,"--batch",prompt,"--max-requests","2","--timeout","8","--workspace",directory,"--nubols-dir",str(state)],env=env,text=True,capture_output=True,timeout=12)
        for protocol in ("openai_chat_completions","anthropic_messages","openai_responses","internal_sse"):
            write_config(state / 'config.json', json.dumps({"provider":"fixture","protocol":protocol,"model":"fixture","api_key":"test-only","url":f"http://127.0.0.1:{provider.server_port}/{protocol}","auto_summarize":False}))
            for prompt in ("DROP","TRUNCATED","CLEAN_EOF"):
                result = batch(prompt)
                assert result.returncode == 1,(protocol,prompt,result.returncode,result.stdout,result.stderr)
                print("PASS:",protocol,prompt,"reports failure rather than completion",flush=True)
            result = batch("RECOVERY")
            assert result.returncode == 0 and Provider.attempts[(protocol,"RECOVERY")] == 2,(protocol,result.stdout,result.stderr)
            session = next(line[8:] for line in result.stderr.splitlines() if line.startswith("Session "))
            assistants = [m.get("content") for m in json.loads(Path(session).read_text()) if m.get("role") == "assistant"]
            assert assistants == ["Recovered"],(protocol,assistants)
            print("PASS:",protocol,"disconnect before output retries and saves only the completed response",flush=True)
finally:
    provider.shutdown(); provider.server_close()
