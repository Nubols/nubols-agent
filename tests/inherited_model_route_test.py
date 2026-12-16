#!/usr/bin/env python3
"""Exercise inherited routing through HTTP and a real local SSE provider."""
import http.server
import fcntl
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

requests = []
quota_requests = []

class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        assert self.path == '/v1/models', self.path
        content = json.dumps({'data': [{
            'id': 'deepseek-v4-pro',
            'name': 'DeepSeek V4 Pro',
            'api': {'chat-completions': {'sdk': {'aisdk': '@ai-sdk/openai-compatible'}}},
            'limit': {'context': 1000000},
        }]}).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(content)))
        self.end_headers()
        self.wfile.write(content)

    def do_POST(self):
        payload = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        requests.append((self.path, payload['model']))
        if 'QUOTA_TEST' in json.dumps(payload.get('messages', [])):
            quota_requests.append(self.path)
            content = json.dumps({'error': {'message': 'Monthly usage limit reached. Resets in 8 days. Enable usage from your available balance.'}})
            self.send_response(429)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(content)))
            self.end_headers()
            self.wfile.write(content.encode())
            return
        content = 'data: ' + json.dumps({'choices': [{'delta': {'content': 'ROUTE_OK'}, 'finish_reason': None}]}) + '\n\ndata: [DONE]\n\n'
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(content)))
        self.end_headers()
        self.wfile.write(content.encode())

provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
threading.Thread(target=provider.serve_forever, daemon=True).start()
with tempfile.TemporaryDirectory(prefix='nubols-inherited-route-') as directory:
    root = Path(directory)
    state = root / 'state'
    state.mkdir()

    def peer_settings(**changes):
        # A peer must use the same stable sidecar lock and atomic replacement
        # as Nubols. Truncating this live file can race final usage writes and
        # make them recover an older backup instead of the peer's settings.
        path = state / 'chats/inherited.session'
        with Path(str(path) + '.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            settings = json.loads(path.read_text())
            settings.update(changes)
            temporary = path.with_suffix('.peer')
            temporary.write_text(json.dumps(settings))
            os.replace(temporary, path)
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'port': port, 'http_token': 'route-test',
                                                 'model': 'opencode-go/deepseek-v4-pro'}))
    # The Default agent carries the model; config.json only the runtime settings.
    (state / 'agents' / 'default.md').write_text('---\nmodel: opencode-go/deepseek-v4-pro\ntools: {}\n---\nReply briefly.\n')
    env = {k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(NUBOLS_OPENCODE_GO_BASE_URL=f'http://127.0.0.1:{provider.server_port}/v1', NUBOLS_OPENCODE_GO_API_KEY='test-only')
    with (root / 'runtime.log').open('w') as log:
        process = subprocess.Popen([str(Path(sys.argv[1]).resolve()), '--serve', '--workspace', directory, '--nubols-dir', str(state)], env=env, stdout=log, stderr=log)
        try:
            for _ in range(100):
                try:
                    urllib.request.urlopen(f'http://127.0.0.1:{port}/health/ready', timeout=1).close()
                    break
                except OSError:
                    time.sleep(.05)
            for fields in ({'reasoning_effort': 'invalid'}, {'model': ''}):
                request = urllib.request.Request(f'http://127.0.0.1:{port}/chat/rejected',
                    data=json.dumps({'message': 'Must not run', 'security_mode': 'full', **fields}).encode(),
                    headers={'Authorization': 'Bearer route-test', 'Content-Type': 'application/json'})
                try:
                    urllib.request.urlopen(request, timeout=10)
                    raise AssertionError('Invalid first-turn settings accepted')
                except urllib.error.HTTPError as error:
                    assert error.code == 400, error.code
                path = state / 'chats/rejected.session'
                assert not path.exists() or 'security_mode' not in json.loads(path.read_text())
            print('PASS: rejected first-turn settings do not persist security changes')
            catalog = urllib.request.Request(f'http://127.0.0.1:{port}/models',
                headers={'Authorization': 'Bearer route-test'})
            with urllib.request.urlopen(catalog, timeout=10) as response:
                models = json.load(response)['models']
            assert any(model['slug'] == 'opencode-go/deepseek-v4-pro' and model['display_name'] == 'DeepSeek V4 Pro'
                       for model in models), models
            print('PASS: OpenCode model catalog accepts structured API metadata')
            for name, fields in [('inherited', {}), ('sentinel', {'model':'default'})]:
                request = urllib.request.Request(f'http://127.0.0.1:{port}/chat/{name}', data=json.dumps({'message':'Say ROUTE_OK without tools.', **fields}).encode(), headers={'Authorization':'Bearer route-test','Content-Type':'application/json'})
                with urllib.request.urlopen(request, timeout=15) as response:
                    output = response.read().decode()
                assert 'ROUTE_OK' in output, output
                assert requests[-1] == ('/v1/chat/completions','deepseek-v4-pro'), requests
                print(f'PASS: {name} HTTP chat reaches the inherited model provider')
            request = urllib.request.Request(f'http://127.0.0.1:{port}/chat/inherited', data=json.dumps({'message':'QUOTA_TEST'}).encode(), headers={'Authorization':'Bearer route-test','Content-Type':'application/json'})
            with urllib.request.urlopen(request, timeout=10) as response:
                output = response.read().decode()
            assert '**429: monthly quota exhausted; resets in 8 days**' in output, output
            # The provider's own error follows as a JSON block.
            assert '```json' in output and 'Monthly usage limit reached' in output, output
            assert len(quota_requests) == 1, 'Monthly quota must not be retried'
            print('PASS: monthly quota is displayed in chat immediately without retries')
            # The runtime has already cached this session; a peer now selects
            # another model. Effort-only HTTP changes must preserve that choice.
            settings_path = state / 'chats/inherited.session'
            peer_settings(provider='openai', url='http://127.0.0.1:1/peer', model='peer-model')
            for effort in ('low', 'default'):
                request = urllib.request.Request(f'http://127.0.0.1:{port}/chat/inherited/effort',
                    data=json.dumps({'effort':effort}).encode(), method='PUT',
                    headers={'Authorization':'Bearer route-test','Content-Type':'application/json'})
                with urllib.request.urlopen(request, timeout=10) as response: response.read()
                saved = json.loads(settings_path.read_text())
                assert saved['model'] == 'peer-model' and saved['url'] == 'http://127.0.0.1:1/peer', saved
                assert saved.get('reasoning_effort', '') == ('low' if effort == 'low' else ''), saved
            print('PASS: HTTP effort changes and resets preserve peer model settings')
            peer_settings(reasoning_effort='high')
            request = urllib.request.Request(f'http://127.0.0.1:{port}/chat/inherited/model',
                data=json.dumps({'model':'default'}).encode(), method='PUT',
                headers={'Authorization':'Bearer route-test','Content-Type':'application/json'})
            with urllib.request.urlopen(request, timeout=10) as response:
                effective = json.loads(response.read())
            assert effective['reasoning_effort'] == 'high', effective
            saved = json.loads(settings_path.read_text())
            assert saved['reasoning_effort'] == 'high', saved
            assert all(key not in saved for key in ('provider', 'url', 'model')), saved
            print('PASS: HTTP model reset preserves peer effort')

        finally:
            process.terminate()
            process.wait(timeout=10)
provider.shutdown()
