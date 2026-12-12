#!/usr/bin/env python3
"""Open, type into, resize and follow terminals, and run the user's !commands, over HTTP."""
import base64
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time

from nubols_home import write_config

asked = []


class Provider(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        text = self.rfile.read(int(self.headers['Content-Length'])).decode()
        if 'conversation titles' not in text:
            asked.append(text)
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        self.wfile.write(b'data: {"type":"text","content":"ok"}\n\ndata: [DONE]\n\n')


provider = ThreadingHTTPServer(('127.0.0.1', 0), Provider)
threading.Thread(target=provider.serve_forever, daemon=True).start()

with tempfile.TemporaryDirectory(prefix='terminal-stream-') as home:
    state = Path(home) / 'state'
    state.mkdir()
    project = Path(home) / 'project'
    project.mkdir()
    write_config(state / 'config.json', json.dumps(
        {'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False, 'security_mode': 'full',
         'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=home, NUBOLS_HTTP_TOKEN='terminal-test', NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_PORT=str(port))

    def open_request(path, body=None, auth=True):
        connection = http.client.HTTPConnection('127.0.0.1', port, timeout=30)
        headers = {'Content-Type': 'application/json'}
        if auth:
            headers['Authorization'] = 'Bearer terminal-test'
        connection.request('GET' if body is None else 'POST', path, None if body is None else json.dumps(body), headers)
        return connection.getresponse()

    def call(path, body=None, auth=True):
        response = open_request(path, body, auth)
        text = response.read().decode()
        return response.status, json.loads(text) if text.startswith(('{', '[')) else text

    def follow(path):
        """Yield the stream's events; terminal output arrives decoded."""
        response = open_request(path)
        assert response.status == 200, response.read()
        for line in response:
            line = line.decode().strip()
            if line == 'data: [DONE]':
                return
            if line.startswith('data: '):
                event = json.loads(line[6:])
                if event['type'] == 'terminal_output':
                    event['data'] = base64.b64decode(event['data'])
                yield event

    def type_in(chat, terminal, text):
        return call(f'/chat/{chat}/terminals/{terminal}/input', {'data': base64.b64encode(text.encode()).decode()})

    def shell(chat, command, **options):
        status, started = call(f'/chat/{chat}/shell', dict(command=command, **options))
        assert status == 201, started
        return started

    def finish(chat, started):
        events = list(follow(f'/chat/{chat}/terminals/{started["terminal"]}/stream'))
        return b''.join(e['data'] for e in events if e['type'] == 'terminal_output'), events[-1]

    def history(chat):
        return json.loads((state / 'chats' / f'{chat}.json').read_text())

    process = subprocess.Popen([str(Path(sys.argv[1]).resolve()), '--serve', '--workspace', str(project), '--nubols-dir', str(state)],
                               env=env, cwd=project, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(200):
            try:
                if call('/health/ready')[0] == 200:
                    break
            except OSError:
                time.sleep(.05)
        assert call('/chat/work', {'message': 'hello'})[0] == 200

        # A terminal of the user's own.
        path = '/chat/work/terminals'
        assert call(path, {'name': 'mine'}, auth=False)[0] == 401
        assert call('/chat/missing/terminals', {'name': 'mine'})[0] == 404
        for bad in ([], {'name': 1}, {'rows': 0}, {'columns': 'x'}):
            assert call(path, bad)[0] == 400, bad
        status, opened = call(path, {'name': 'mine', 'command': 'stty size; read line; echo "got:$line"; stty size; exit 7',
                                     'rows': 31, 'columns': 97})
        assert status == 201 and opened['terminal'] == 'mine', opened
        assert call(path, {'name': 'mine'})[0] == 409, 'a running name is taken'
        seen, resized = b'', False
        for event in follow(f'{path}/mine/stream'):
            if event['type'] == 'terminal_output':
                seen += event['data']
                if b'31 97' in seen and not resized:
                    resized = True
                    assert call(f'{path}/mine/size', {'rows': 12, 'columns': 34})[0] == 200
                    assert type_in('work', 'mine', 'héllo\r')[0] == 200
                if b'12 34' in seen:
                    break
        assert 'got:héllo'.encode() in seen, seen
        assert call(f'{path}/mine/stop', {})[0] == 200
        assert type_in('work', 'mine', 'late')[0] == 409 and type_in('work', 'nobody', 'x')[0] == 404
        assert call(f'{path}/mine/input', {'data': 'not base64!'})[0] == 400
        replay = list(follow(f'{path}/mine/stream'))
        assert replay[0]['type'] == 'terminal_start' and replay[-1]['type'] == 'terminal_exit'
        whole = b''.join(e['data'] for e in replay if e['type'] == 'terminal_output')
        tail = list(follow(f'{path}/mine/stream?offset={len(whole) - 5}'))
        assert b''.join(e['data'] for e in tail if e['type'] == 'terminal_output') == whole[-5:], 'a reader can resume'
        assert call(path, {'name': 'mine', 'command': 'true'})[0] == 201, 'a finished name is free again'

        # The user's !command, in the chat's folder, saved without a turn.
        turns = len(asked)
        started = shell('work', 'pwd; echo $TERM; printf "\\033[31mred\\033[0m\\n"; exit 3', term='xterm-kitty')
        output, end = finish('work', started)
        assert str(project).encode() in output and b'xterm-kitty' in output and b'\x1b[31mred' in output, output
        assert end['exit_code'] == 3 and not end['cancelled'] and len(asked) == turns, end
        assert all(t['name'] != started['terminal'] for t in call(path)[1]['items']), 'it is not a listed terminal'
        entry = history('work')[-1]
        assert entry['role'] == 'shell' and entry['exit_code'] == 3 and entry['output'].endswith('red\n'), entry
        assert '\x1b' not in entry['output'] and 'First 3 output lines' in entry['context'], entry
        assert end['history_revision'] == call('/chat/work?view=transcript')[1]['history_revision']
        assert call('/chat/work', {'message': 'what happened?'})[0] == 200 and 'I ran this shell command' in asked[-1]

        # A slow reader gets every byte of a fast command.
        output, end = finish('work', shell('work', 'seq 1 300000'))
        assert output.replace(b'\r\n', b'\n') == b''.join(b'%d\n' % n for n in range(1, 300001)), len(output)
        assert end['output_truncated'] and len(history('work')[-1]['output']) <= 16384

        # One at a time, and it can be typed into and cancelled.
        started = shell('work', 'cat')
        assert call('/chat/work/shell', {'command': 'true'})[0] == 409, 'the chat is busy'
        assert type_in('work', started['terminal'], 'abc\r')[0] == 200
        assert call(f'/runs/{started["run_id"]}/cancel', {})[0] == 200
        output, end = finish('work', started)
        assert b'abc' in output and end['cancelled'] and end['exit_code'] == 130, (output, end)
        for bad in ({}, {'command': ''}, {'command': 1}, {'command': 'true', 'rows': -1}):
            assert call('/chat/work/shell', bad)[0] == 400, bad

        # Before its first message a chat has no file; the command still joins it.
        draft = call('/chats/transient', {})[1]['chat']
        finish(draft, shell(draft, 'echo before-first-message'))
        assert call(f'/chat/{draft}?view=transcript')[1]['messages'][0]['output'] == 'before-first-message\n'
        asked.clear()
        status, stream = call(f'/chat/{draft}', {'message': 'first words', 'publish_transient': True})
        events = [json.loads(line[6:]) for line in stream.splitlines() if line.startswith('data: {')]
        saved = next(e['chat'] for e in events if e['type'] == 'chat_published')
        assert 'before-first-message' in asked[-1], 'the model sees it'
        assert [m['role'] for m in history(saved)][:2] == ['shell', 'user']
    finally:
        process.terminate()
        process.wait(timeout=20)
print('PASS: terminal open, stream, resume, input, resize; !command output, history, backpressure, cancel and unsaved chat')
