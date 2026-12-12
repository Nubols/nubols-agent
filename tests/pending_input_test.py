#!/usr/bin/env python3
"""Exercise durable composer input across connections and runtime restarts."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request

binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='pending-input-') as home:
    state = Path(home) / 'state'
    chats = state / 'chats'
    chats.mkdir(parents=True)
    history = [{'role': 'user', 'content': 'saved'}, {'role': 'assistant', 'content': 'reply'}]
    (chats / 'saved.json').write_text(json.dumps(history))
    pending = state / 'pending/saved.json'
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=home, NUBOLS_HTTP_TOKEN='pending-test', NUBOLS_MODELS_FETCH='0')

    def request(data=None, path='/chat/saved/pending', auth=True, method=None):
        headers = {'Content-Type': 'application/json'}
        if auth:
            headers['Authorization'] = 'Bearer pending-test'
        body = None if data is None else json.dumps(data).encode()
        req = urllib.request.Request(base + path, data=body, headers=headers, method=method)
        try:
            with urllib.request.urlopen(req, timeout=5) as response:
                return response.status, None if response.status == 204 else json.load(response)
        except urllib.error.HTTPError as error:
            return error.code, error.read().decode()

    text = 'first line\nπ末'
    for attempt in range(2):
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        base = f'http://127.0.0.1:{port}'
        env['NUBOLS_HTTP_PORT'] = str(port)
        process = subprocess.Popen([binary, '--serve', '--workspace', home, '--nubols-dir', str(state)],
                                   env=env, cwd=home, stdout=subprocess.DEVNULL)
        try:
            for _ in range(100):
                try:
                    if request(path='/health/ready')[0] == 200:
                        break
                except OSError:
                    time.sleep(.05)
            assert request(auth=False)[0] == 401
            assert request(path='/chat/missing/pending')[0] == 404
            status, current = request()
            assert status == 200, current
            if attempt == 0:
                assert current['items'] == [] and not pending.exists()
                append = {'revision': current['revision'], 'action': 'append', 'message': text}
                for invalid in ['', None, '!echo', '/exit', {'event': {}}]:
                    assert request(dict(append, message=invalid))[0] == 400
                with ThreadPoolExecutor(2) as pool:
                    responses = list(pool.map(request, [append, append]))
                assert sorted(code for code, _ in responses) == [200, 409], responses
                assert json.loads(pending.read_text()) == [text]
                continue
            assert current['items'] == [{'kind': 'message', 'text': text}]
            assert request(path='/chat/saved/queue')[1]['items'] == []
            assert json.loads((chats / 'saved.json').read_text()) == history
            status, fork = request({'through_message': 1}, '/chat/saved/fork')
            assert status == 201, fork
            name = urllib.parse.quote(fork['chat'])
            assert request(path=f'/chat/{name}/pending')[1]['items'] == []
            # Existing files can contain old text objects and runtime events.
            event = {'event': {'role': 'event', 'hook': 'ping', 'content': 'private body'}}
            pending.write_text(json.dumps([text, {'text': 'newest'}, event]))
            view = request()[1]
            assert view['items'][-1] == {'kind': 'hook', 'text': '[hook] ping'}
            status, restored = request({'revision': view['revision'], 'action': 'restore'})
            assert status == 200 and restored['message'] == 'newest', restored
            assert json.loads(pending.read_text()) == [text, event]
            status, taken = request({'revision': restored['revision'], 'action': 'take'})
            assert status == 200 and taken['message'] == text, taken
            for action in ['take', 'restore']:
                assert request({'revision': taken['revision'], 'action': action})[0] == 409
            assert json.loads(pending.read_text()) == [event]
            backup = pending.with_suffix('.json.bak')
            assert backup.exists()
            pending.write_text('broken')
            assert request()[0] == 500, 'do not replay a consumed entry from backup'
            assert request(path='/chat/saved', method='DELETE')[0] == 204
            assert not pending.exists() and not backup.exists()
        finally:
            process.terminate()
            process.wait(timeout=10)
print('PASS: durable pending input, conflict, restore, hook order, restart, fork and deletion')
