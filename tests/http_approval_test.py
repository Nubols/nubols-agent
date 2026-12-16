#!/usr/bin/env python3
"""Real HTTP approval flow with a deterministic local provider and isolated files."""
import http.server
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from nubols_home import write_config

class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        messages = body['messages']
        start = max(i for i, message in enumerate(messages) if message['role'] == 'user' and '[status] ' not in message['content'])
        prompt = messages[start]['content']
        count = sum(message['role'] == 'tool' for message in messages[start:])
        name, args = None, None
        if count == 0:
            name = 'bash'
            args = {'cmd': 'printf approved > approved.txt' if prompt == 'APPROVE_TURN' else 'printf denied > denied.txt'}
        elif count == 1 and prompt == 'APPROVE_TURN':
            name, args = 'edit_file', {'path': 'note.txt', 'old_text': 'before', 'new_text': 'after'}
        delta = {'content': 'verified'} if name is None else {'tool_calls': [{
            'index': 0, 'id': f'call-{count}', 'type': 'function',
            'function': {'name': name, 'arguments': json.dumps(args)}}]}
        chunk = {'choices': [{'delta': delta, 'finish_reason': 'tool_calls' if name else 'stop'}]}
        content = ('data: ' + json.dumps(chunk) + '\n\ndata: [DONE]\n\n').encode()
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(content)))
        self.end_headers()
        self.wfile.write(content)

provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
threading.Thread(target=provider.serve_forever, daemon=True).start()
with tempfile.TemporaryDirectory(prefix='nubols-http-approval-') as directory:
    root = Path(directory)
    state = root / 'state'
    (state / 'agents').mkdir(parents=True)
    (root / 'note.txt').write_text('before')
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    config = {'port': port, 'http_token': 'approval-test', 'provider': 'openai',
              'model': 'fixture', 'url': f'http://127.0.0.1:{provider.server_port}/v1/chat/completions',
              'api_key': 'test-only', 'auto_summarize': False}
    write_config(state / 'config.json', json.dumps(config))
    (state / 'agents/ask.md').write_text('---\ntools:\n  bash: ask\n  edit_file: ask\n---\nUse the requested tools.\n')
    env = {k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}
    base = f'http://127.0.0.1:{port}'
    headers = {'Authorization': 'Bearer approval-test', 'Content-Type': 'application/json'}
    def turn(prompt, choice):
        events = []
        request = urllib.request.Request(base + '/chat/approval', headers=headers,
                                         data=json.dumps({'message': prompt, 'agent': 'ask'}).encode())
        with urllib.request.urlopen(request, timeout=15) as response:
            for line in response:
                if not line.startswith(b'data: {'): continue
                event = json.loads(line[6:])
                events.append(event)
                if event['type'] == 'user_input':
                    assert event['options'] == ['Yes', 'Yes, and auto-accept for this turn', 'No'], event
                    with urllib.request.urlopen(urllib.request.Request(base + '/chat/approval/input',
                        headers=headers, data=json.dumps({'choice': choice}).encode()), timeout=5) as reply:
                        assert reply.status == 200
                if event['type'] == 'stream_end': break
        return events
    with (root / 'runtime.log').open('w') as log:
        process = subprocess.Popen([str(Path(sys.argv[1]).resolve()), '--serve',
            '--workspace', directory, '--nubols-dir', str(state)], env=env, stdout=log, stderr=log)
        try:
            for _ in range(100):
                try:
                    urllib.request.urlopen(base + '/health/ready', timeout=1).close()
                    break
                except OSError: time.sleep(.05)
            approved = turn('APPROVE_TURN', 1)
            assert sum(e['type'] == 'user_input' for e in approved) == 1, approved
            assert (root / 'approved.txt').read_text() == 'approved'
            assert (root / 'note.txt').read_text() == 'after'
            refused = turn('DENY_NEXT', 2)
            assert sum(e['type'] == 'user_input' for e in refused) == 1, refused
            assert not (root / 'denied.txt').exists()
            result = next(e['result'] for e in refused if e['type'] == 'tool_result')
            assert result['declined'] and result['error'] == 'What should Nubols do instead?', result
            assert json.loads((state / 'config.json').read_text()) == {k: v for k, v in config.items() if k != 'model'}, 'approval must not persist policy'
            print('PASS: HTTP auto-accept crosses tools, expires at turn end, and No asks for direction')
        finally:
            process.terminate()
            process.wait(timeout=10)
provider.shutdown()
