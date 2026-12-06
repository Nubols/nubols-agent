#!/usr/bin/env python3
"""Live shutdown faults against a local provider; no accounts or paid requests."""
import ctypes
import http.server
import http.client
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
import urllib.request
from nubols_home import write_config

# The fixture is the external supervisor for deliberately orphaned jobs.
# Adopt and reap them instead of leaving zombies behind in the host PID 1.
assert ctypes.CDLL(None, use_errno=True).prctl(36, 1, 0, 0, 0) == 0, 'test subreaper setup'
binary = str(Path(sys.argv[1]).resolve())
started = threading.Event()
title_started = threading.Event()
release = threading.Event()
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        users = [m['content'] for m in body['messages'] if m['role'] == 'user']
        prompt = users[0]
        if prompt.startswith('Name this chat') or prompt == 'HANG':
            (title_started if prompt.startswith('Name this chat') else started).set()
            release.wait(15)
            delta = {'content': 'late answer'}
        elif prompt.startswith(('BACKGROUND', 'DAEMON')):
            if any(m['role'] == 'tool' for m in body['messages']):
                if prompt.endswith('_WAIT'):
                    started.set(); release.wait(15)
                delta = {'content': 'done'}
            else:
                cmd = "(trap '' TERM; echo $BASHPID > background.pid; exec sleep 60) >/dev/null 2>&1 & while [ ! -s background.pid ]; do sleep .01; done"
                if prompt.startswith('DAEMON'):
                    cmd = "python3 daemon.py; while [ ! -s background.pid ]; do sleep .01; done"
                delta = {'tool_calls': [{'index': 0, 'id': 'background', 'type': 'function', 'function': {'name': 'bash', 'arguments': json.dumps({'cmd': cmd})}}]}
        elif prompt.startswith('DELEGATE') and not any(m['role'] == 'tool' for m in body['messages']):
            delta = {'tool_calls': [{'index': 0, 'id': 'delegate', 'type': 'function', 'function': {
                'name': 'create_subagent', 'arguments': json.dumps({'name': 'slow', 'agent': 'runner', 'task': 'CHILD', 'start': True})}}]}
        elif prompt == 'APPROVAL':
            delta = {'tool_calls': [{'index': 0, 'id': 'approval', 'type': 'function', 'function': {'name': 'bash', 'arguments': json.dumps({'cmd': 'printf approved > permission-result'})}}]}
        elif prompt == 'MCP':
            delta = {'tool_calls': [{'index': 0, 'id': 'load', 'type': 'function', 'function': {'name': 'load_mcp', 'arguments': json.dumps({'name': 'hung'})}}]}
        elif prompt.startswith('You are a subagent') or prompt == 'BASH':
            cmd = "echo $$ > shell.pid; (trap '' TERM; echo $BASHPID > child.pid; sleep 60 & echo $! > sleep.pid; wait) & wait; echo survived > finished"
            delta = {'tool_calls': [{'index': 0, 'id': 'slow', 'type': 'function', 'function': {
                'name': 'bash', 'arguments': json.dumps({'cmd': cmd})}}]}
        else: delta = {'content': 'done'}
        payload = ('data: ' + json.dumps({'choices': [{'delta': delta, 'finish_reason': 'tool_calls' if 'tool_calls' in delta else 'stop'}]}) + '\n\ndata: [DONE]\n\n').encode()
        try:
            self.send_response(200); self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Content-Length', str(len(payload))); self.end_headers(); self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError): pass

provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
threading.Thread(target=provider.serve_forever, daemon=True).start()
def alive(pid):
    try:
        text = Path(f'/proc/{pid}/stat').read_text()
        return text[text.rfind(')')+2:].split()[0] not in ('Z', 'X')
    except (FileNotFoundError, ProcessLookupError): return False

def wait_for(predicate, label):
    until = time.monotonic() + 8
    while not predicate() and time.monotonic() < until: time.sleep(.02)
    assert predicate(), label

try:
    with tempfile.TemporaryDirectory(prefix='nubols-shutdown-') as directory:
        root = Path(directory); state = root/'state'; (state/'agents').mkdir(parents=True)
        env = {k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}; env['HOME'] = directory
        config = {'provider': 'openai', 'model': 'fixture', 'api_key': 'test-only',
                  'url': f'http://127.0.0.1:{provider.server_port}/v1/chat/completions', 'auto_summarize': False}
        write_config(state / 'config.json', json.dumps(config))
        (state/'agents/runner.md').write_text('---\ntools:\n  bash: allow\n  create_subagent: allow\n  load_mcp: allow\n---\nRun the requested command.\n')
        mcp_script = root/'hung_mcp.py'
        mcp_script.write_text('import os,signal,subprocess,time\nfrom pathlib import Path\nsignal.signal(signal.SIGTERM,signal.SIG_IGN)\nPath("mcp.pid").write_text(str(os.getpid()))\nchild=subprocess.Popen(["sleep","60"])\nPath("mcp-child.pid").write_text(str(child.pid))\ntime.sleep(60)\n')
        (state/'mcp.json').write_text(json.dumps({'excluded':['hung'],'servers':[{'name':'hung','command':['python3',str(mcp_script)]}]}))
        common = [binary, '--workspace', directory, '--nubols-dir', str(state)]
        for prompt in ['HANG', 'BASH', 'DELEGATE', 'MCP']:
            for sig in [signal.SIGINT, signal.SIGTERM]:
                print('shutdown case', prompt, sig.name, flush=True)
                started.clear(); release.clear()
                for file in ['shell.pid', 'child.pid', 'sleep.pid', 'mcp.pid', 'mcp-child.pid', 'finished']:
                    (root/file).unlink(missing_ok=True)
                proc = subprocess.Popen(common+['--batch', prompt, '--yes']+([] if prompt == 'MCP' else ['--agent','runner']), env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                owned = []
                try:
                    if prompt == 'HANG': assert started.wait(8), 'provider request started'
                    else:
                        files = ['mcp.pid','mcp-child.pid'] if prompt == 'MCP' else ['shell.pid','child.pid','sleep.pid']
                        wait_for(lambda: all((root/file).exists() and (root/file).read_text().strip().isdigit() for file in files), f'owned descendants started: {prompt}/{sig.name}')
                        owned = [int((root/file).read_text()) for file in files]
                    stop_at = time.monotonic(); proc.send_signal(sig)
                    out, err = proc.communicate(timeout=5)
                    assert proc.returncode == 130 and time.monotonic()-stop_at < 5, (prompt, sig, out, err)
                    for pid in owned: wait_for(lambda pid=pid: not alive(pid), 'owned command process survived shutdown')
                    assert not (root/'finished').exists(), 'cancelled command continued'
                except Exception as error:
                    if proc.poll() is None: proc.terminate()
                    out, err = proc.communicate(timeout=5)
                    raise AssertionError((prompt, sig.name, str(error), out, err)) from error
                finally:
                    release.set()
                    if proc.poll() is None: proc.kill(); proc.wait()
                    for pid in owned:
                        if alive(pid): os.kill(pid, signal.SIGKILL)
        (root/'daemon.py').write_text("import os,signal,time\nfrom pathlib import Path\nif os.fork(): os._exit(0)\nos.setsid()\nif os.fork(): os._exit(0)\nsignal.signal(signal.SIGTERM,signal.SIG_IGN)\nPath('background.pid').write_text(str(os.getpid()))\ntime.sleep(60)\n")
        # A service survives its Bash call, but not the owning runtime.
        for kind in ['BACKGROUND', 'DAEMON']:
            for sig in [None, signal.SIGINT, signal.SIGTERM, signal.SIGKILL]:
                print('shutdown background service', kind, sig.name if sig else 'normal exit', flush=True)
                (root/'background.pid').unlink(missing_ok=True)
                started.clear(); release.clear()
                proc = subprocess.Popen(common+['--batch', kind+'_WAIT' if sig else kind, '--yes', '--agent', 'runner'], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                pid = None
                try:
                    wait_for(lambda: (root/'background.pid').exists() and (root/'background.pid').read_text().strip().isdigit(), 'background service started')
                    pid = int((root/'background.pid').read_text())
                    if sig:
                        assert started.wait(8), 'Bash returned and next request started'
                        assert alive(pid), 'service should remain alive between tool calls'
                        if os.environ.get('NUBOLS_PROFILE_SHUTDOWN') and kind == 'DAEMON' and sig == signal.SIGTERM:
                            stat = Path(f'/proc/{pid}/stat').read_text()
                            owner = int(stat[stat.rfind(')')+2:].split()[1])
                            for label, measured in [('runtime', proc.pid), ('command-owner', owner)]:
                                values = {}
                                for line in Path(f'/proc/{measured}/smaps_rollup').read_text().splitlines():
                                    if ':' in line:
                                        key, value = line.split(':', 1)
                                        if key in ('Rss', 'Pss', 'Private_Clean', 'Private_Dirty'): values[key] = int(value.split()[0])
                                print('ownership-memory-kib', label, json.dumps(values, sort_keys=True), flush=True)
                        proc.send_signal(sig)
                    out, err = proc.communicate(timeout=5)
                    if sig == signal.SIGKILL:
                        assert proc.returncode == -signal.SIGKILL, (out, err)
                        wait_for(lambda: not alive(pid), 'subreaper lease must detect runtime SIGKILL')
                    else:
                        assert proc.returncode == (130 if sig else 0), (out, err)
                        wait_for(lambda: not alive(pid), 'background service survived owner exit')
                finally:
                    release.set()
                    if proc.poll() is None: proc.kill(); proc.wait()
                    if pid and alive(pid): os.kill(pid, signal.SIGKILL)
        # If a kill/OOM/crash also removes the subreaper, only external job
        # supervision can clean a daemon in another session. Prove that boundary.
        print('abrupt whole-job loss requires external supervisor', flush=True)
        (root/'background.pid').unlink(missing_ok=True)
        started.clear(); release.clear()
        proc = subprocess.Popen(common+['--batch', 'DAEMON_WAIT', '--yes', '--agent', 'runner'], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        pid = owner = None
        try:
            assert started.wait(8), 'daemon command returned'
            pid = int((root/'background.pid').read_text())
            stat = Path(f'/proc/{pid}/stat').read_text()
            owner = int(stat[stat.rfind(')')+2:].split()[1])
            assert owner != proc.pid and owner > 1, 'daemon adopted by separate command owner'
            os.kill(owner, signal.SIGKILL); proc.kill()
            proc.communicate(timeout=5)
            assert alive(pid), 'whole-job loss prevents internal cleanup'
            os.kill(pid, signal.SIGKILL) # external test supervisor
            wait_for(lambda: not alive(pid), 'external cleanup removes escaped daemon')
        finally:
            release.set()
            if proc.poll() is None: proc.kill(); proc.wait()
            if pid and alive(pid): os.kill(pid, signal.SIGKILL)
        # MCP stdio processes do not use Bash leases. If the runtime cannot
        # execute their destructor, external job supervision must clean them.
        print('abrupt MCP loss requires external supervisor', flush=True)
        for file in ['mcp.pid', 'mcp-child.pid']: (root/file).unlink(missing_ok=True)
        with (root/'abrupt-mcp.log').open('w') as log:
            proc = subprocess.Popen(common+['--batch', 'MCP', '--yes'], env=env, stdout=log, stderr=log)
            owned = []
            try:
                wait_for(lambda: all((root/file).exists() and (root/file).read_text().strip().isdigit() for file in ['mcp.pid', 'mcp-child.pid']), 'abrupt MCP descendants started')
                owned = [int((root/file).read_text()) for file in ['mcp.pid', 'mcp-child.pid']]
                proc.kill(); proc.wait(timeout=5)
                assert all(alive(pid) for pid in owned), 'hung MCP cannot run runtime destructor cleanup after SIGKILL'
                for pid in owned: os.kill(pid, signal.SIGKILL)
                for pid in owned: wait_for(lambda pid=pid: not alive(pid), 'external MCP cleanup failed')
            finally:
                if proc.poll() is None: proc.kill(); proc.wait()
                for pid in owned:
                    if alive(pid): os.kill(pid, signal.SIGKILL)
        # HTTP starts a background title request beside the foreground stream.
        # Both must be cancelled; neither worker may be detached at shutdown.
        started.clear(); title_started.clear(); release.clear()
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
        config.update(port=port, http_token='shutdown-fixture')
        write_config(state / 'config.json', json.dumps(config))
        base = f'http://127.0.0.1:{port}'
        proc = subprocess.Popen(common+['--serve'], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        def ready():
            try: urllib.request.urlopen(base+'/health/ready', timeout=.3).close(); return True
            except OSError: return False
        reader_errors = []
        def request():
            try:
                req = urllib.request.Request(base+'/chat/shutdown', data=json.dumps({'message': 'HANG'}).encode(), headers={'Authorization': 'Bearer shutdown-fixture', 'Content-Type': 'application/json'})
                with urllib.request.urlopen(req, timeout=10) as response: response.read()
            except (OSError, http.client.IncompleteRead): pass # connection shutdown is expected
            except Exception as error: reader_errors.append(error)
        reader = threading.Thread(target=request, daemon=True)
        try:
            wait_for(ready, 'HTTP runtime ready'); reader.start()
            assert started.wait(8) and title_started.wait(8), 'foreground and title provider requests started'
            stop_at = time.monotonic(); proc.terminate()
            out, err = proc.communicate(timeout=5)
            assert proc.returncode == 0 and time.monotonic()-stop_at < 5, (out, err)
            assert 'Shutdown grace exceeded' not in err, err
            reader.join(timeout=2); assert not reader.is_alive(), 'HTTP stream remained blocked'
            assert not reader_errors, reader_errors
        finally:
            release.set()
            if proc.poll() is None: proc.kill(); proc.wait()
        # An unanswered HTTP approval owns the chat lock. Cancellation must
        # release it without a frontend posting an answer or notifying the CV.
        print('HTTP shutdown during unanswered approval', flush=True)
        release.set()
        (state/'agents/ask.md').write_text('---\ntools:\n  bash: ask\n---\nAsk before running commands.\n')
        permission = threading.Event(); reader_errors.clear()
        proc = subprocess.Popen(common+['--serve'], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        def pending_approval():
            try:
                req = urllib.request.Request(base+'/chat/approval-shutdown', data=json.dumps({'message': 'APPROVAL', 'agent': 'ask'}).encode(), headers={'Authorization': 'Bearer shutdown-fixture', 'Content-Type': 'application/json'})
                with urllib.request.urlopen(req, timeout=10) as response:
                    for line in response:
                        if line.startswith(b'data: {') and json.loads(line[6:]).get('type') == 'user_input': permission.set()
            except (OSError, http.client.IncompleteRead): pass
            except Exception as error: reader_errors.append(error)
        reader = threading.Thread(target=pending_approval, daemon=True)
        try:
            wait_for(ready, 'approval HTTP runtime ready'); reader.start()
            assert permission.wait(8), 'approval presented without answering'
            proc.terminate(); out, err = proc.communicate(timeout=5)
            assert proc.returncode == 0 and 'Shutdown grace exceeded' not in err, (out, err)
            reader.join(timeout=2); assert not reader.is_alive() and not reader_errors, reader_errors
            assert not (root/'permission-result').exists(), 'shutdown must not accept pending command'
        finally:
            if proc.poll() is None: proc.kill(); proc.wait()
        print('PASS: hung transports, delegated trees, background daemons, queued/title work, unanswered approval and abrupt-loss boundaries')
finally:
    release.set(); provider.shutdown(); provider.server_close()
    until = time.monotonic() + 5
    while True:
        try: adopted, _ = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError: break
        if adopted == 0:
            assert time.monotonic() < until, 'fixture left an owned process alive'
            time.sleep(.02)
