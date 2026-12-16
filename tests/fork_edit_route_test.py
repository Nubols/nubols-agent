#!/usr/bin/env python3
"""Fork and edit against an isolated runtime and local, unpaid provider fixture."""
import base64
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
import urllib.error
import urllib.parse
import urllib.request
from nubols_home import write_config

provider_requests = []
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        payload = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        provider_requests.append(payload)
        race = 'RACE_TOOL' in json.dumps(payload.get('messages', [])) and not any(message.get('role') == 'tool' for message in payload.get('messages', []))
        delta = {'tool_calls':[{'index':0,'id':'race-tool','type':'function','function':{'name':'NonexistentTool','arguments':'{}'}}]} if race else {'content':'EDIT_OK'}
        data = ('data: ' + json.dumps({'choices':[{'delta':delta,'finish_reason':None}]}) + '\n\ndata: [DONE]\n\n').encode()
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
threading.Thread(target=provider.serve_forever, daemon=True).start()
with tempfile.TemporaryDirectory(prefix='nubols-fork-edit-http-') as directory:
    root = Path(directory)
    state = root / 'state'
    chats = state / 'chats'
    chats.mkdir(parents=True)
    project = root / 'project'
    project.mkdir()
    image = root / 'image.png'
    image.write_bytes(base64.b64decode('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+a3x8AAAAASUVORK5CYII='))
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'port':port, 'http_token':'fork-edit-test', 'model':'opencode-go/deepseek-v4-pro'}))
    (state / 'agents' / 'default.md').write_text('---\nmodel: opencode-go/deepseek-v4-pro\ntools: {}\n---\nReply briefly.\n')
    original = f'QUESTION_OLD [Image 1]\n\nAttached files:\n[Image 1]\t{image}'
    history = [{'role':'user','content':'FIRST','created_at_ms':1}, {'role':'assistant','content':'FIRST_REPLY','created_at_ms':2},
               {'role':'user','content':original,'created_at_ms':3}, {'role':'assistant','content':'OLD_WORK','created_at_ms':4}]
    (chats / 'original.json').write_text(json.dumps(history))
    (chats / 'original.session').write_text(json.dumps({'display_name':'Original chat','cwd':str(project),'project_root':str(project),'workspace_root':directory,'security_mode':'sandbox','opencode_session_id':'old-id'}))
    (chats / 'original/assets').mkdir(parents=True)
    (chats / 'original/assets/nested.txt').write_text('session file')
    (chats / 'original/assets/photo.png').write_bytes(image.read_bytes())
    history[0]['content'] = f'FIRST [Image 1]\n\nAttached files:\n[Image 1]\t{chats}/original/assets/photo.png'
    (chats / 'original.json').write_text(json.dumps(history))
    env = {key:value for key,value in os.environ.items() if not key.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_OPENCODE_GO_BASE_URL=f'http://127.0.0.1:{provider.server_port}/v1', NUBOLS_OPENCODE_GO_API_KEY='test-only')
    base = f'http://127.0.0.1:{port}'
    def request(path, data=None, authenticated=True):
        headers = {'Content-Type':'application/json'}
        if authenticated: headers['Authorization']='Bearer fork-edit-test'
        req = urllib.request.Request(base+path, data=json.dumps(data).encode() if data is not None else None, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=15) as response: return response.status, response.read().decode()
        except urllib.error.HTTPError as error: return error.code, error.read().decode()
    with (root/'runtime.log').open('w') as log:
        runtime = subprocess.Popen([str(Path(sys.argv[1]).resolve()), '--serve', '--workspace', directory, '--nubols-dir', str(state)], env=env, stdout=log, stderr=log)
        try:
            for _ in range(100):
                try:
                    urllib.request.urlopen(base+'/health/ready', timeout=1).close(); break
                except OSError: time.sleep(.05)
            assert request('/chat/original/fork', {'through_message':1}, False)[0] == 401
            snapshot = json.loads(request('/chat/original')[1])
            assert snapshot['messages'][1]['history_end_index'] == 1
            transcript = json.loads(request('/chat/original?view=transcript')[1])
            assert transcript['history_revision'] == snapshot['history_revision']
            assert transcript['messages'] == history
            assert request('/chat/original?view=transcript&limit=2')[0] == 400
            assert request('/chat/original', {'message': 'discard', 'history_revision': None})[0] == 400
            assert request('/chat/original', {'message': 'discard', 'history_revision': ''})[0] == 400
            assert request('/chat/original', {'message': 'discard', 'history_revision': 'stale'})[0] == 409
            assert request('/chat/original', {'message': 'discard', 'history_revision': 'stale', 'model': 'default'})[0] == 400
            assert json.loads((chats / 'original.json').read_text()) == history
            status, data = request('/chat/original/fork', {'through_message':1,'history_revision':snapshot['history_revision']})
            assert status == 201, data
            fork = json.loads(data)['chat']
            assert fork == 'original fork'
            fork_history = json.loads(request('/chat/'+urllib.parse.quote(fork))[1])['messages']
            assert len(fork_history) == 2
            assert str(chats/fork/'assets/photo.png') in fork_history[0]['content']
            assert (chats/fork/'assets/photo.png').read_bytes() == image.read_bytes()
            settings = json.loads((chats/(fork+'.session')).read_text())
            assert settings['cwd'] == str(project) and settings['security_mode'] == 'sandbox'
            assert settings['display_name'] == 'Original chat fork'
            assert (chats/fork/'assets/nested.txt').read_text() == 'session file'
            assert json.loads((chats/'original.json').read_text()) == history
            assert request('/chat/original/fork', {'through_message':1,'history_revision':'stale'})[0] == 409
            images = json.loads(request('/chat/original/images', {'content':original})[1])['images']
            assert len(images) == 1 and images[0]['url'].startswith('data:image/png;base64,')
            assert request('/chat/original/images', {'content':str(image)})[0] == 404
            replacement = f'QUESTION_NEW [Image 1]\n\nAttached files:\n[Image 1]\t{image}'
            identity = {'replace_last_user_index':2,'replace_last_user_created_at_ms':3,'replace_last_user_request_id':None}
            status, stream = request('/chat/original', {'message':replacement,'replace_last_user':original,**identity})
            assert status == 200 and 'EDIT_OK' in stream, stream
            assert 'user_accepted' in stream
            edited = json.loads((chats/'original.json').read_text())
            assert [message['content'] for message in edited if message['role']=='user'] == [history[0]['content'], replacement]
            assert all(message.get('content') != 'OLD_WORK' for message in edited)
            assert 'QUESTION_OLD' not in json.dumps(provider_requests[-1]) and 'OLD_WORK' not in json.dumps(provider_requests[-1])
            assert 'image_url' in json.dumps(provider_requests[-1]), provider_requests[-1]
            blocked = history + [{'role':'tool_use','name':'ReadFile','id':'tool','args':{}}, {'role':'tool_result','id':'tool','result':{'content':'read'}}]
            (chats/'blocked.json').write_text(json.dumps(blocked))
            before = len(provider_requests)
            status, stream = request('/chat/blocked', {'message':'forbidden edit','replace_last_user':original,**identity})
            assert 'Cannot edit' in stream, stream
            assert json.loads((chats/'blocked.json').read_text()) == blocked
            assert len(provider_requests) == before
            (chats/'race.json').write_text(json.dumps(history[:2]))
            tool_seen = threading.Event()
            accepted_user = {}
            def consume_race():
                req = urllib.request.Request(base+'/chat/race', data=json.dumps({'message':'RACE_TOOL'}).encode(), headers={'Authorization':'Bearer fork-edit-test','Content-Type':'application/json'})
                with urllib.request.urlopen(req, timeout=15) as response:
                    for line in response:
                        if line.startswith(b'data: {'):
                            event = json.loads(line[6:])
                            if event.get('type') == 'user_accepted': accepted_user.update(event)
                        if b'"tool_call"' in line: tool_seen.set()
            consumer = threading.Thread(target=consume_race)
            consumer.start()
            assert tool_seen.wait(5), 'fixture did not emit a tool-call event'
            status, stream = request('/chat/race', {'message':'RACE_REPLACED','replace_last_user':'RACE_TOOL',
                'replace_last_user_index':accepted_user['message_index'],
                'replace_last_user_created_at_ms':accepted_user['created_at_ms'],
                'replace_last_user_request_id':accepted_user['request_id']})
            assert 'Cannot edit' in stream, stream
            consumer.join(5)
            assert not consumer.is_alive()
            race_history = json.loads((chats/'race.json').read_text())
            assert any(message.get('role') == 'tool_use' for message in race_history)
            assert not any(message.get('content') == 'RACE_REPLACED' for message in race_history)
            assert not any('RACE_REPLACED' in json.dumps(payload) for payload in provider_requests)
            print('PASS: HTTP fork point, copied files/settings, image preview and edit/tool restriction')
        finally:
            runtime.terminate()
            try: runtime.wait(timeout=5)
            except subprocess.TimeoutExpired: runtime.kill(); runtime.wait()
provider.shutdown()
