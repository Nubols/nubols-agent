#!/usr/bin/env python3
"""Server mode: a steered message reaches the running turn quickly. A command
still running is moved to a background terminal (not stopped), and the tool
result names it; an answer still streaming is cut and its partial text kept."""
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.request
from pathlib import Path
from nubols_home import write_config

asked = []  # (chat, last message) of each model request


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass

    def send(self, event):
        self.wfile.write(('data: ' + json.dumps(event) + '\n\n').encode()); self.wfile.flush()

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            self.send({'type': 'text', 'content': 'Steer Test'})
        else:
            # The step's status line (a silent event) follows its tool results.
            history = [m for m in request['messages'] if m.get('event') != 'status']
            last = history[-1]
            asked.append(last)
            content = str(last.get('content', ''))
            try:
                if last.get('role') == 'user' and content == 'run long':
                    self.send({'type': 'tool', 'name': 'bash', 'args': {'cmd': 'touch started; sleep 4; echo LONG_DONE'}})
                elif last.get('role') == 'user' and content == 'watch it':
                    self.send({'type': 'tool', 'name': 'bash', 'args': {'cmd': 'sleep 3; echo LAST_LINE; sleep 0.15', 'background': True}})
                elif last.get('role') == 'tool_result' and last.get('name') == 'bash' and 'LAST_LINE' in json.dumps(history[-2:]):
                    self.send({'type': 'tool', 'name': 'terminal', 'args': {'action': 'read', 'name': last['result']['terminal'],
                                                                           'timeout': 10, 'until': 'LAST_LINE'}})
                elif last.get('role') == 'user' and content == 'talk long':
                    self.send({'type': 'text', 'content': 'PARTIAL_START'})
                    for _ in range(100):  # 10 s of text unless the steer cuts it
                        time.sleep(0.1)
                        self.send({'type': 'text', 'content': '.'})
                    self.send({'type': 'text', 'content': 'NEVER_REACHED'})
                else:
                    self.send({'type': 'text', 'content': 'ok'})
            except OSError:
                return
        self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-steer-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False,
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='steer-test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None, method=None, timeout=10):
        body = None if data is None else json.dumps(data).encode()
        return urllib.request.urlopen(urllib.request.Request(
            f'http://127.0.0.1:{port}{path}', data=body, method=method,
            headers={'Authorization': 'Bearer steer-test', 'Content-Type': 'application/json'}), timeout=timeout)

    debug = []
    def events_dump():
        return [e for e in debug[-1][-8:]] if debug else []

    def wait(predicate, what, timeout=15):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if predicate():
                return
            time.sleep(0.05)
        raise AssertionError((what, events_dump()))

    def start_turn(chat, message):
        events = []
        def run():
            with request(f'/chat/{chat}', {'message': message}, timeout=60) as response:
                for line in response:
                    if line.startswith(b'data: {'):
                        event = json.loads(line[6:])
                        events.append(event)
                        if event.get('type') == 'user_input':
                            try:
                                with request(f'/chat/{chat}/input', {'choice': 1}):
                                    pass
                            except Exception as error:
                                events.append({'type': 'input_error', 'error': repr(error), 'body': getattr(error, 'read', lambda: b'')().decode()})
        debug.append(events)
        thread = threading.Thread(target=run); thread.start()
        return thread, events

    def steer(chat, text):
        with request(f'/chat/{chat}/queue', {'message': text}) as response:
            item = json.load(response)['id']
        started = time.monotonic()
        with request(f'/chat/{chat}/queue/{item}/steer', {}):
            pass
        return started

    def saved(chat):
        with request(f'/chat/{chat}') as response:
            value = json.load(response)
        return value['messages'] if isinstance(value, dict) else value

    try:
        for _ in range(200):
            try:
                with request('/health/ready'):
                    break
            except OSError:
                time.sleep(0.05)

        # A running command moves to a background terminal; the turn goes on.
        thread, events = start_turn('cmd', 'run long')
        wait(lambda: any(e.get('type') == 'tool_output' for e in events) or (root / 'started').exists(), 'the command starts')
        time.sleep(0.5)
        started = steer('cmd', 'while it runs')
        wait(lambda: any(m.get('role') == 'user' and str(m.get('content', '')).endswith('while it runs') for m in asked),
             ('the steered message reaches the model', asked), timeout=10)
        assert time.monotonic() - started < 3, 'the steer waited for the command to finish'
        thread.join(10)
        messages = saved('cmd')
        result = next(call['result'] for m in messages for call in m.get('tool_calls', []) if call.get('name') == 'bash')
        assert result.get('running') is True, result
        text = json.dumps(result)
        assert 'The user sent a message while this ran' in text and 'background terminal' in text, result
        assert 'LONG_DONE' not in text, 'the command was waited for'
        users = [m for m in messages if m.get('role') == 'user']
        assert [m['content'] for m in users] == ['run long', 'while it runs'] and users[1].get('steered'), users
        # The command was not stopped: its finish notice arrives later.
        wait(lambda: any('LONG_DONE' in json.dumps(m) for m in saved('cmd')), 'the moved command finishes', timeout=15)

        # An answer still streaming is cut; its partial text is kept.
        thread, events = start_turn('talk', 'talk long')
        wait(lambda: any(e.get('type') == 'text' and 'PARTIAL_START' in str(e) for e in events)
             or sum(1 for e in events if e.get('type') == 'text') > 3, ('the answer streams', events[-5:]))
        time.sleep(0.5)
        started = steer('talk', 'stop typing')
        wait(lambda: any(m.get('role') == 'user' and str(m.get('content', '')).endswith('stop typing') for m in asked),
             ('the steered message reaches the model', asked), timeout=10)
        assert time.monotonic() - started < 3, 'the steer waited for the answer to finish'
        thread.join(10)
        assert not any(e.get('status') == 'stopped' for e in events), 'a steer stopped the turn'
        messages = saved('talk')
        roles = [m.get('role') for m in messages]
        assert roles[:4] == ['user', 'assistant', 'user', 'assistant'], roles
        cut = messages[1]
        cut_text = json.dumps(cut)
        assert 'PARTIAL_START' in cut_text and 'NEVER_REACHED' not in cut_text, cut
        assert messages[2]['content'] == 'stop typing' and messages[2].get('steered'), messages[2]
        # A read that matches a command's last line also sees it exit, so no
        # finish notice repeats what the agent already read.
        thread, events = start_turn('watch', 'watch it')
        thread.join(30)
        messages = saved('watch')
        read = next(call['result'] for m in messages for call in m.get('tool_calls', []) if call.get('name') == 'terminal')
        assert read.get('waited') == 'exited' and read.get('exit_code') == 0 and 'LAST_LINE' in read.get('output', ''), read
        time.sleep(1.5)
        assert not any(m.get('role') == 'event' for m in saved('watch')), ('the exit was reported twice', saved('watch'))

        print('PASS: steering moves a running command to a background terminal and cuts a streaming answer; a read that sees the exit claims its notice')
    finally:
        process.terminate()
        process.wait(10)
        provider.shutdown()
