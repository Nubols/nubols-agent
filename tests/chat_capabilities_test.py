#!/usr/bin/env python3
"""Choose the skills and MCP servers of one chat over HTTP, up to what the model receives."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

from nubols_home import write_config

asked = []


class Provider(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        if 'conversation titles' not in json.dumps(body):
            asked.append(json.dumps(body))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        self.wfile.write(b'data: {"type":"text","content":"ok"}\n\ndata: [DONE]\n\n')


provider = ThreadingHTTPServer(('127.0.0.1', 0), Provider)
threading.Thread(target=provider.serve_forever, daemon=True).start()

with tempfile.TemporaryDirectory(prefix='chat-capabilities-') as home:
    state = Path(home) / 'state'
    for name in ('review', 'release'):
        folder = state / 'skills' / name
        folder.mkdir(parents=True)
        (folder / 'SKILL.md').write_text(f'---\nname: {name}\ndescription: {name} skill marker\n---\nSteps')
    fixture = str(Path(__file__).parent.resolve() / 'mcp_fixture.py')
    (state / 'mcp.json').write_text(json.dumps(
        {'excluded': ['tools'], 'servers': [{'name': 'tools', 'command': [sys.executable, fixture, 'chosen']}]}))
    write_config(state / 'config.json', json.dumps(
        {'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False, 'security_mode': 'full',
         'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=home, NUBOLS_HTTP_TOKEN='selection-test', NUBOLS_MODELS_FETCH='0')

    def start():
        global base
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        base = f'http://127.0.0.1:{port}'
        process = subprocess.Popen([binary, '--serve', '--workspace', home, '--nubols-dir', str(state)],
                                   env=dict(env, NUBOLS_HTTP_PORT=str(port)), cwd=home,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(200):
            try:
                if call('/health/ready')[0] == 200:
                    return process
            except OSError:
                time.sleep(.05)
        raise AssertionError('the runtime did not start')

    def call(path, body=None, method=None, auth=True):
        headers = {'Content-Type': 'application/json'}
        if auth:
            headers['Authorization'] = 'Bearer selection-test'
        request = urllib.request.Request(base + path, headers=headers, method=method,
                                         data=None if body is None else json.dumps(body).encode())
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                return response.status, response.read().decode()
        except urllib.error.HTTPError as error:
            return error.code, error.read().decode()

    def choose(chat, body):
        status, text = call(f'/chat/{chat}/capabilities', body, 'PUT')
        return status, json.loads(text)

    def request_after(chat, message):
        asked.clear()
        assert call(f'/chat/{chat}', {'message': message})[0] == 200
        return asked[-1]

    binary = str(Path(sys.argv[1]).resolve())
    process = start()
    try:
        first = request_after('work', 'hello')
        assert 'review skill marker' in first and 'release skill marker' in first and 'fixture chosen' not in first

        assert call('/chat/work/capabilities', {'skills': []}, 'PUT', auth=False)[0] == 401
        assert choose('missing', {'skills': []})[0] == 404
        for bad in ({}, [], {'rules': []}, {'skills': 'review'}, {'skills': [1]}, {'mcps': ['nope']},
                    {'skills': ['review'], 'mcps': ['nope']}):
            assert choose('work', bad)[0] == 400, bad
        assert 'selected_skills' not in json.loads(call('/chat/work/session')[1]), 'a rejected request changes nothing'

        status, chosen = choose('work', {'skills': ['review', 'review'], 'mcps': ['tools']})
        assert status == 200 and chosen['selected_skills'] == ['review'] and chosen['selected_mcps'] == ['tools'], chosen
        second = request_after('work', 'again')
        assert 'review skill marker' in second and 'release skill marker' not in second
        assert 'fixture chosen' in second, 'the next request has the chosen server\'s tools'

        status, chosen = choose('work', {'skills': []})
        assert chosen['selected_skills'] == [] and chosen['selected_mcps'] == ['tools'], 'a missing key is unchanged'
        assert 'review skill marker' not in request_after('work', 'none')

        # An unsaved chat keeps its choice when the first message saves it.
        draft = json.loads(call('/chats/transient', {})[1])['chat']
        assert choose(draft, {'skills': ['release'], 'mcps': []})[0] == 200
        asked.clear()
        assert call(f'/chat/{draft}', {'message': 'first words', 'publish_transient': True})[0] == 200
        assert 'release skill marker' in asked[-1] and 'review skill marker' not in asked[-1]
    finally:
        process.terminate()
        process.wait(timeout=20)

    process = start()
    try:
        saved = json.loads(call('/chat/work/session')[1])
        assert saved['selected_skills'] == [] and saved['selected_mcps'] == ['tools'], 'a selection survives a restart'
        assert 'fixture chosen' in request_after('work', 'after restart')
        status, reset = choose('work', {'skills': None, 'mcps': None})
        assert status == 200 and 'selected_skills' not in reset and 'selected_mcps' not in reset, reset
        last = request_after('work', 'defaults')
        assert 'review skill marker' in last and 'release skill marker' in last and 'fixture chosen' not in last
    finally:
        process.terminate()
        process.wait(timeout=20)
print('PASS: chat skill and MCP selection, validation, inheritance, restart and model request')
