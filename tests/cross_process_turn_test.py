#!/usr/bin/env python3
"""Two independent HTTP runtimes share one chat; lease waiting stays cancellable."""
import http.server
import json
import os
import pty
import re
import select
import signal
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from nubols_home import write_config

entered = threading.Event()
release = threading.Event()
seen = []
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        payload = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        prompt = next(item['content'] for item in reversed(payload['messages']) if item['role'] == 'user')
        seen.append(prompt)
        if prompt == 'ONE':
            entered.set()
            assert release.wait(15), 'provider barrier timed out'
        wire = ('data: ' + json.dumps({'choices':[{'delta':{'content':'DONE_' + prompt},'finish_reason':'stop'}]}) + '\n\ndata: [DONE]\n\n').encode()
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(wire)))
        self.end_headers()
        self.wfile.write(wire)

def free_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]

def request(port, path, body=None, method=None):
    req = urllib.request.Request(f'http://127.0.0.1:{port}' + path,
        data=None if body is None else json.dumps(body).encode(), method=method,
        headers={'Authorization':'Bearer lease-test','Content-Type':'application/json'})
    with urllib.request.urlopen(req, timeout=10) as response:
        return json.loads(response.read())

provider = http.server.ThreadingHTTPServer(('127.0.0.1',0), Provider)
threading.Thread(target=provider.serve_forever, daemon=True).start()
with tempfile.TemporaryDirectory(prefix='nubols-cross-process-turn-') as directory:
    root = Path(directory)
    state = root / 'state'
    (state / 'chats').mkdir(parents=True)
    (state / 'chats/shared.json').write_text(json.dumps([{'role':'assistant','content':'Existing conversation'}]))
    (state / 'chats/shared.session').write_text(json.dumps({'cwd':directory,'workspace_root':directory,'project_root':directory}))
    ports = [free_port(), free_port()]
    processes, logs, results, errors = [], [], {}, []
    env = {key:value for key,value in os.environ.items() if not key.startswith('NUBOLS_')}
    config = {'http_token':'lease-test','provider':'openai','model':'fixture','api_key':'test-only',
              'url':f'http://127.0.0.1:{provider.server_port}/v1/chat/completions','auto_summarize':False}
    def turn(port, prompt):
        try:
            req = urllib.request.Request(f'http://127.0.0.1:{port}/chat/shared',
                data=json.dumps({'message':prompt}).encode(),
                headers={'Authorization':'Bearer lease-test','Content-Type':'application/json'})
            events = []
            with urllib.request.urlopen(req, timeout=12) as response:
                for line in response:
                    if line.strip() == b'data: [DONE]':
                        events.append({'type':'stream_end'})
                        break
                    if line.startswith(b'data: {'):
                        events.append(json.loads(line[6:]))
                        if events[-1]['type'] == 'stream_end': break
            results[prompt] = events
        except Exception as error:
            errors.append(repr(error))
    def check_tui_wait():
        binary = str(Path(sys.argv[1]).resolve())
        pid, master = pty.fork()
        if pid == 0:
            os.chdir(directory)
            os.execve(binary, [binary,'--continue','--workspace',directory,'--nubols-dir',str(state)], env)
        os.set_blocking(master, False)
        buffer = bytearray()
        def wait_for(needle):
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                if select.select([master],[],[],.05)[0]:
                    buffer.extend(os.read(master,65536))
                clean = re.sub(rb'\x1b\[[0-?]*[ -/]*[@-~]',b'',buffer)
                if needle in clean: return
            raise AssertionError('TUI did not render ' + repr(needle) + ': ' + repr(bytes(buffer[-600:])))
        try:
            wait_for(b'Continue')
            os.write(master,b'\r')
            buffer.clear(); wait_for(b'Chat')
            wait_for(b'> ')
            buffer.clear()
            os.write(master,b'TTY\r')
            deadline = time.monotonic() + 5
            waiting = False
            while time.monotonic() < deadline:
                # The TUI's runtime, a child process, waits for the turn.
                children = Path(f'/proc/{pid}/task/{pid}/children').read_text().split()
                for descriptor in (fd for child in children for fd in Path(f'/proc/{child}/fd').glob('*')):
                    try:
                        if os.readlink(descriptor) == str(state/'chats/.shared.turn.lock'): waiting = True
                    except OSError: pass
                if waiting: break
                time.sleep(.02)
            assert waiting, 'TUI never waited on foreign turn ownership'
            while select.select([master],[],[],0)[0]: os.read(master,65536)
            buffer.clear()
            os.write(master,b'\x03')
            wait_for(b'> ')
            assert os.waitpid(pid,os.WNOHANG)[0] == 0, 'Ctrl+C exited the waiting TUI'
            assert seen == ['ONE'], 'cancelled TUI waiter reached provider'
        finally:
            try:
                if os.waitpid(pid,os.WNOHANG)[0] == 0:
                    os.write(master,b'\x04')
                    deadline = time.monotonic() + 3
                    while time.monotonic() < deadline:
                        if os.waitpid(pid,os.WNOHANG)[0] != 0: break
                        time.sleep(.02)
                    else:
                        os.kill(pid,signal.SIGKILL); os.waitpid(pid,0)
            except (ChildProcessError,OSError): pass
            os.close(master)
    try:
        for port in ports:
            config['port'] = port
            write_config(state / 'config.json', json.dumps(config))
            log = (root / f'runtime-{port}.log').open('w'); logs.append(log)
            process = subprocess.Popen([str(Path(sys.argv[1]).resolve()),'--serve','--workspace',directory,'--nubols-dir',str(state)],
                                       env=env, stdout=log, stderr=log)
            processes.append(process)
            for _ in range(100):
                try:
                    urllib.request.urlopen(f'http://127.0.0.1:{port}/health/ready',timeout=1).close()
                    break
                except OSError: time.sleep(.05)
            else: raise AssertionError('runtime did not become ready')
        first = threading.Thread(target=turn, args=(ports[0],'ONE')); first.start()
        assert entered.wait(5), 'first turn did not reach provider'
        check_tui_wait()
        queued = threading.Thread(target=turn, args=(ports[1],'CANCEL')); queued.start()
        for _ in range(100):
            runs = request(ports[1],'/runs')['runs']
            matches = [item for item in runs if item['chat'] == 'shared']
            if matches: break
            time.sleep(.02)
        else: raise AssertionError('queued run not registered')
        time.sleep(.15)
        assert seen == ['ONE'], seen
        request(ports[1],'/chat/shared/effort',{'effort':'high'},'PUT')
        request(ports[1],'/runs/' + matches[0]['id'] + '/cancel',{},'POST')
        queued.join(3)
        assert not queued.is_alive() and not errors, errors
        assert any(item['type']=='stream_end' for item in results['CANCEL']), results
        assert seen == ['ONE'], 'cancelled waiter reached the provider'
        second = threading.Thread(target=turn,args=(ports[1],'TWO')); second.start()
        time.sleep(.15)
        assert seen == ['ONE'], 'second process entered an owned turn'
        release.set()
        first.join(7); second.join(7)
        assert not first.is_alive() and not second.is_alive() and not errors, errors
        assert seen == ['ONE','TWO'], seen
        history = json.loads((state / 'chats/shared.json').read_text())
        users = [item['content'] for item in history if item.get('role')=='user']
        assert users == ['ONE','TWO'], users
        text = '\n'.join(item.get('content','') for item in history)
        assert 'DONE_ONE' in text and 'DONE_TWO' in text, history
        assert json.loads((state / 'chats/shared.session').read_text())['reasoning_effort']=='high'
        assert all(any(item['type']=='stream_end' for item in results[prompt]) for prompt in ('ONE','TWO')), results
        print('PASS: independent HTTP turns serialize, queued cancellation stops before provider work, and peer settings survive, and TUI Ctrl+C cancels lease waits')
    finally:
        release.set()
        for process in processes: process.terminate()
        for process in processes:
            try: process.wait(timeout=10)
            except subprocess.TimeoutExpired: process.kill(); process.wait()
        for log in logs: log.close()
provider.shutdown()
