#!/usr/bin/env python3
"""Start a subagent as the user and report it to the parent, over HTTP."""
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

release = threading.Event()
asked = []
report_fails = False


class Provider(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        text = json.dumps(body)
        if 'conversation titles' in text:
            reply = 'Title'
        elif 'Write the final report' in text:
            asked.append(text)
            reply = '' if report_fails else 'REPORT BODY'
        elif 'You are a subagent created by' in text:
            asked.append(text)
            release.wait(20)
            reply = 'child findings'
        else:
            reply = 'parent reply'
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        if reply:
            self.wfile.write(f'data: {json.dumps({"type": "text", "content": reply})}\n\n'.encode())
        self.wfile.write(b'data: [DONE]\n\n')


provider = ThreadingHTTPServer(('127.0.0.1', 0), Provider)
threading.Thread(target=provider.serve_forever, daemon=True).start()

with tempfile.TemporaryDirectory(prefix='user-subagent-') as home:
    state = Path(home) / 'state'
    (state / 'agents').mkdir(parents=True)
    (state / 'agents/review.md').write_text('---\ndescription: Reviews\n---\nREVIEW PROFILE PROMPT')
    write_config(state / 'config.json', json.dumps(
        {'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False, 'security_mode': 'full',
         'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=home, NUBOLS_HTTP_TOKEN='subagent-test', NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_PORT=str(port))

    def call(path, body=None, auth=True):
        headers = {'Content-Type': 'application/json'}
        if auth:
            headers['Authorization'] = 'Bearer subagent-test'
        request = urllib.request.Request(f'http://127.0.0.1:{port}{path}', headers=headers,
                                         data=None if body is None else json.dumps(body).encode())
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                return response.status, response.read().decode()
        except urllib.error.HTTPError as error:
            return error.code, error.read().decode()

    def history(chat):
        return json.loads((state / 'chats' / f'{chat}.json').read_text())

    def wait(check, what):
        deadline = time.time() + 20
        while not check():
            assert time.time() < deadline, what
            time.sleep(.05)

    process = subprocess.Popen([str(Path(sys.argv[1]).resolve()), '--serve', '--workspace', home, '--nubols-dir', str(state)],
                               env=env, cwd=home, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        def ready():
            try:
                return call('/health/ready')[0] == 200
            except OSError:
                return False
        wait(ready, 'server start')
        assert call('/chat/parent', {'message': 'PARENT QUESTION'})[0] == 200

        assert call('/chat/parent/subagents', {'task': 'x'}, auth=False)[0] == 401
        assert call('/chat/missing/subagents', {'task': 'x'})[0] == 404
        for bad in ({}, {'task': ''}, {'task': 1}, {'task': 'x', 'agent': 1}, {'task': 'x', 'agent': 'nobody'}):
            assert call('/chat/parent/subagents', bad)[0] == 400, bad

        status, text = call('/chat/parent/subagents', {'task': 'Check the parser', 'agent': 'review'})
        assert status == 201, text
        created = json.loads(text)
        child = created['chat']
        assert created == {'chat': 'sub-check-the-parser', 'parent': 'parent', 'agent': 'review'}, created
        wait(lambda: asked, 'the child asked its model')
        assert 'REVIEW PROFILE PROMPT' in asked[0] and 'PARENT QUESTION' in asked[0], 'profile and parent context'
        assert call(f'/chat/{child}/report', {})[0] == 409, 'a running subagent has no report yet'
        release.set()
        wait(lambda: not json.loads(call('/runs')[1])['runs'], 'every run ended')
        assert call(f'/chat/{child}/subagents', {'task': 'deeper'})[0] == 400, 'one level only'

        before = history('parent')
        assert call('/chat/parent/report', {})[0] == 400 and call('/chat/missing/report', {})[0] == 404
        report_fails = True
        assert call(f'/chat/{child}/report', {})[0] == 502 and history('parent') == before, 'a failed report changes nothing'
        report_fails = False
        status, text = call(f'/chat/{child}/report', {'note': 'mention tabs'})
        assert status == 200 and json.loads(text) == {'chat': child, 'parent': 'parent', 'report': 'REPORT BODY'}, text
        assert 'Extra report note: mention tabs' in asked[-1]
        last = history('parent')[-1]
        assert last['role'] == 'assistant' and last['content'] == f'[subagent report: {child}]\n\nREPORT BODY', last
        meta = json.loads(call(f'/chat/{child}/session')[1])['meta']
        assert meta['status'] == 'done' and meta['terminal'], meta
    finally:
        release.set()
        process.terminate()
        process.wait(timeout=20)
print('PASS: user subagent creation, parent context, one level, busy and failed reports, parent delivery')
