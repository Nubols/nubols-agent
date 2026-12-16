#!/usr/bin/env python3
"""Machine-readable batch contract: exactly one final result, unambiguous outcomes."""
import http.server
import json
import os
import signal
import time
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from nubols_home import write_config

class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        prompt = next(m["content"] for m in body["messages"] if m["role"] == "user")
        if prompt == "FAIL" or (prompt.startswith("You are a subagent created by") and "CHILD_PROVIDER_FAIL" in prompt):
            wire = b'{"error":{"message":"fixture provider failure"}}'
            self.send_response(400); self.send_header("Content-Length",str(len(wire))); self.end_headers(); self.wfile.write(wire); return
        if prompt == "SAVEFAIL":
            # Replace this fixture's current chat with a directory. The final
            # atomic snapshot save must fail after measured provider usage.
            target = max((state/"chats").glob("batch-*.json"),key=lambda p:p.name)
            target.unlink(); target.mkdir()
        if prompt == "HANG":
            time.sleep(4)
            return
        delta = {"content":"DONE"}
        if prompt in ("ASK", "TOOL_FAIL") and not any(m["role"] == "tool" for m in body["messages"]):
            delta = {"tool_calls":[{"index":0,"id":"permission","type":"function","function":{"name":"bash","arguments":json.dumps({"cmd":"exit 7" if prompt == "TOOL_FAIL" else "printf approved > approved"})}}]}
        tools = [m for m in body["messages"] if m["role"] == "tool"]
        if prompt.startswith("DELEGATE") and not tools:
            delta = {"tool_calls":[{"index":0,"id":"child","type":"function","function":{"name":"create_subagent","arguments":json.dumps({"name":"contract-child","task":"CHILD_PROVIDER_FAIL" if prompt == "DELEGATE_PROVIDER_FAIL" else "CHILD_FAIL" if prompt == "DELEGATE_FAIL" else "CHILD_ASK", "agent":"ask", "start":True})}}]}
        elif prompt.startswith("You are a subagent created by"):
            if not tools:
                delta = {"tool_calls":[{"index":0,"id":"child-tool","type":"function","function":{"name":"bash","arguments":json.dumps({"cmd":"exit 7" if "CHILD_FAIL" in prompt else "printf approved > approved"})}}]}
            else:
                delta = {"tool_calls":[{"index":0,"id":"child-done","type":"function","function":{"name":"update_subagent","arguments":json.dumps({"state":"done","report":"Fixture child finished"})}}]}
        if prompt == "SLOW" and not tools:
            delta = {"tool_calls":[{"index":0,"id":"slow","type":"function","function":{"name":"bash","arguments":json.dumps({"cmd":"printf started > started; sleep 60; printf finished > finished"})}}]}
        wire = ("data: " + json.dumps({"choices":[{"delta":delta,"finish_reason":"tool_calls" if "tool_calls" in delta else "stop"}]}) + "\n\ndata: " + json.dumps({"choices":[],"usage":{"prompt_tokens":100,"completion_tokens":20,"total_tokens":120,"prompt_tokens_details":{"cached_tokens":40}}}) + "\n\ndata: [DONE]\n\n").encode()
        self.send_response(200); self.send_header("Content-Type","text/event-stream"); self.send_header("Content-Length",str(len(wire))); self.end_headers(); self.wfile.write(wire)

provider = http.server.ThreadingHTTPServer(("127.0.0.1",0),Provider)
threading.Thread(target=provider.serve_forever,daemon=True).start()
try:
    with tempfile.TemporaryDirectory(prefix="nubols-batch-contract-") as directory:
        root = Path(directory); state = root/"state"; (state/"agents").mkdir(parents=True)
        write_config(state / 'config.json', json.dumps({"provider":"openai","model":"fixture","api_key":"test-only","url":f"http://127.0.0.1:{provider.server_port}/chat/completions","auto_summarize":False,"subagents_enabled":True}))
        (state/"agents/deny.md").write_text("---\npermission:\n  bash: deny\n---\nComplete the request.\n")
        (state/"agents/ask.md").write_text("---\npermission:\n  bash: ask\n---\nComplete the request.\n")
        env = {k:v for k,v in os.environ.items() if not k.startswith("NUBOLS_")}; env["HOME"] = directory
        common = [str(Path(sys.argv[1]).resolve()),"--workspace",directory,"--nubols-dir",str(state)]
        def validate(result, mode, status, code, session=True):
            assert result.returncode == code,(mode,status,result.returncode,result.stdout,result.stderr)
            if mode == "json": final = json.loads(result.stdout)
            else:
                events = [json.loads(line) for line in result.stdout.splitlines()]
                assert sum(e.get("type") == "result" for e in events) == 1,events
                assert events[-1]["type"] == "result",events
                assert [e["sequence"] for e in events] == list(range(1,len(events)+1)),events
                final = events[-1]
            assert final["schema_version"] == 1 and final["type"] == "result",final
            assert final["status"] == status and final["exit_code"] == code,final
            assert bool(final["session_id"]) == session and isinstance(final["usage"],dict),final
            assert isinstance(final["tool_errors"],list) and isinstance(final["permission_failures"],list),final
            if status == "permission_denied": assert final["permission_failures"],final
            if status == "failed": assert final["errors"] or final["reason"],final
            print("PASS:",mode,status,code,flush=True)
            return final
        for mode in ("json","jsonl"):
            def run(prompt, *flags):
                return subprocess.run(common+["--batch",prompt,"--output",mode]+list(flags),env=env,text=True,capture_output=True,timeout=12)
            measured = validate(run("DONE"),mode,"completed",0)
            assert measured["usage"]["tokens"] == 120 and measured["usage"]["cached"] == 40,measured
            assert measured["usage"]["priced_requests"] == 0 and measured["usage"]["unknown_pricing_requests"] == 1,measured
            for flags in (("--security","bad","--output",mode), ("--output",mode,"--security","bad")):
                invalid = subprocess.run(common+["--batch","DONE"]+list(flags),env=env,text=True,capture_output=True,timeout=6)
                validate(invalid,mode,"invalid_request",2,session=False)
            validate(run("FAIL"),mode,"failed",1)
            failed_save = validate(run("SAVEFAIL"),mode,"failed",1)
            assert failed_save["usage"]["tokens"] == 120 and failed_save["reason"] == "runtime_failure",failed_save
            for broken in (state/"chats").glob("batch-*.json"):
                if broken.is_dir(): broken.rmdir()
            validate(run("ASK","--agent","ask"),mode,"permission_denied",3)
            denied = validate(run("ASK","--agent","deny"),mode,"permission_denied",3)
            assert denied["tool_errors"][0]["result"]["error_code"] == "permission_denied",denied
            recovered = validate(run("TOOL_FAIL","--yes"),mode,"completed",0)
            assert recovered["tool_errors"][0]["result"]["exit_code"] == 7,recovered
            cap = validate(run("TOOL_FAIL","--yes","--max-requests","1"),mode,"failed",1)
            assert cap["reason"] == "request_budget" and cap["usage"]["requests"] == 1,cap
            deadline = validate(run("HANG","--timeout","1"),mode,"failed",1)
            assert deadline["reason"] == "time_budget",deadline
            validate(run("DONE","--agent","missing"),mode,"invalid_request",2,session=False)
            validate(run(" "),mode,"invalid_request",2,session=False)
            delegated = validate(run("DELEGATE_FAIL","--yes"),mode,"completed",0)
            assert any(e["source_session_id"] and e["result"].get("exit_code") == 7 for e in delegated["tool_errors"]),delegated
            assert delegated["usage"]["requests"] > 2,delegated
            validate(run("DELEGATE_ASK"),mode,"permission_denied",3)
            validate(run("DELEGATE_PROVIDER_FAIL","--yes"),mode,"failed",1)
            config_path = state/"config.json"
            config = json.loads(config_path.read_text()); config["unsafe_commands"] = ["printf approved > approved"]
            config_path.write_text(json.dumps(config))
            validate(run("ASK","--yes","--security","full"),mode,"permission_denied",3)
            del config["unsafe_commands"]; config_path.write_text(json.dumps(config))
            config["provider"] = "opencode-go"; config["protocol"] = "openai_chat_completions"
            config_path.write_text(json.dumps(config))
            subscription = validate(run("DONE"),mode,"completed",0)
            assert subscription["usage"]["subscription_requests"] == 1 and subscription["usage"]["priced_requests"] == 0,subscription
            assert subscription["usage"]["estimated_api_cost"] == 0,subscription
            config["provider"] = "openai"
            config["model_prices"] = {"openai/fixture":{"input_per_million":2,"output_per_million":10,"cached_input_per_million":1}}
            config_path.write_text(json.dumps(config))
            priced = validate(run("DONE"),mode,"completed",0)
            assert priced["usage"]["priced_requests"] == 1 and abs(priced["usage"]["estimated_api_cost"]-.000360)<1e-9,priced
            del config["model_prices"]; config_path.write_text(json.dumps(config))
            process = subprocess.Popen(common+["--batch","DONE","--output",mode],env=env,text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            process.stdout.close()
            process.wait(timeout=6)
            assert process.returncode != 0,"broken structured stdout reported success"
            process.stderr.close()
            for sig in (signal.SIGINT,signal.SIGTERM):
                process = subprocess.Popen(common+["--batch","HANG","--output",mode],env=env,text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
                # Session is emitted before the request; wait for runtime startup
                # rather than cancelling before signal handlers are installed.
                assert process.stderr.readline().startswith("Session ")
                time.sleep(.15)
                process.send_signal(sig)
                out,err = process.communicate(timeout=6)
                validate(subprocess.CompletedProcess(process.args,process.returncode,out,err),mode,"cancelled",130)
            process = subprocess.Popen(common+["--batch","SLOW","--yes","--output",mode],env=env,text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            try:
                limit = time.monotonic()+5
                while not (root/"started").exists() and time.monotonic()<limit:
                    time.sleep(.02)
                assert (root/"started").exists(),"Bash did not start"
                prefix = ""
                if mode == "jsonl":
                    while True:
                        line = process.stdout.readline()
                        assert line,"JSONL events were not delivered while Bash was running"
                        prefix += line
                        if json.loads(line)["type"] == "tool_call": break
                process.send_signal(signal.SIGINT)
                out,err = process.communicate(timeout=6)
                out = prefix + out
                validate(subprocess.CompletedProcess(process.args,process.returncode,out,err),mode,"cancelled",130)
                assert not (root/"finished").exists(),"cancelled Bash finished"
            finally:
                if process.poll() is None: process.kill(); process.communicate()
                (root/"started").unlink(missing_ok=True)
        assert not (root/"approved").exists(),"denied tool executed"
finally:
    provider.shutdown(); provider.server_close()
