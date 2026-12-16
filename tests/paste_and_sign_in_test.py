#!/usr/bin/env python3
"""Store pasted images, name a key's source, and sign in to Claude on a terminal, over HTTP."""
import base64
import http.client
import json
import os
from pathlib import Path
import socket
import stat
import subprocess
import sys
import tempfile
import time
from urllib.parse import quote

from nubols_home import write_config

PNG = b'\x89PNG\r\n\x1a\n' + b'image bytes'

with tempfile.TemporaryDirectory(prefix='paste-sign-in-') as home:
    root = Path(home)
    state, project, programs = root / 'state', root / 'project', root / 'it\'s bin'
    for folder in (state, project, programs):
        folder.mkdir()
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock'}))
    claude = programs / 'claude'
    claude.write_text(f'''#!/usr/bin/env python3
import json, sys
from pathlib import Path
mark = Path({str(root / 'signed-in')!r})
if sys.argv[1:] == ['auth', 'login']:
    if input('code? ') == 'good':
        mark.write_text('yes')
        sys.exit(0)
    sys.exit(4)
if sys.argv[1:] == ['auth', 'status', '--json']:
    print(json.dumps({{'loggedIn': mark.exists(), 'authMethod': 'claude.ai' if mark.exists() else 'none'}}))
    sys.exit(0 if mark.exists() else 1)
''')
    claude.chmod(0o755)
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    env = {k: v for k, v in os.environ.items() if not k.startswith(('NUBOLS_', 'ANTHROPIC_', 'CLAUDE'))}
    env.update(HOME=home, PATH=f'{programs}:{os.environ["PATH"]}', NUBOLS_HTTP_TOKEN='sign-in-test', NUBOLS_MODELS_FETCH='0',
               NUBOLS_HTTP_PORT=str(port), NUBOLS_FIRECRAWL_API_KEY='from-environment')

    def call(method, path, body=None, auth=True):
        connection = http.client.HTTPConnection('127.0.0.1', port, timeout=30)
        headers = {'Authorization': 'Bearer sign-in-test'} if auth else {}
        connection.request(method, path, body if isinstance(body, (bytes, type(None))) else json.dumps(body), headers)
        response = connection.getresponse()
        text = response.read().decode()
        return response.status, json.loads(text) if text.startswith('{') else text

    def sign_in(answer):
        status, login = call('POST', '/auth/claude', {'rows': 30, 'columns': 90})
        assert status == 201, login
        path = f'/chat/{login["chat"]}/terminals/{login["terminal"]}'
        assert call('POST', path + '/input', {'data': base64.b64encode(answer.encode() + b'\r').decode()})[0] == 200
        events = [json.loads(line[6:]) for line in call('GET', path + '/stream')[1].splitlines() if line.startswith('data: {')]
        shown = b''.join(base64.b64decode(e['data']) for e in events if e['type'] == 'terminal_output')
        assert b'code? ' in shown, shown
        return events[-1]

    process = subprocess.Popen([str(Path(sys.argv[1]).resolve()), '--serve', '--workspace', str(project), '--nubols-dir', str(state)],
                               env=env, cwd=project, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(200):
            try:
                if call('GET', '/health/ready')[0] == 200:
                    break
            except OSError:
                time.sleep(.05)
        # Pasted images
        assert call('POST', '/files/pasted-image', PNG, auth=False)[0] == 401
        assert call('POST', '/files/pasted-image', b'not a png')[0] == 400
        assert call('POST', '/files/pasted-image', PNG + b'x' * (10 * 1024 * 1024))[0] == 413
        status, stored = call('POST', '/files/pasted-image', PNG)
        image = Path(stored['path'])
        assert status == 201 and image.read_bytes() == PNG and image.parent == state / 'clipboard', stored
        assert stat.S_IMODE(image.stat().st_mode) == 0o600 and stat.S_IMODE(image.parent.stat().st_mode) == 0o700
        (image.parent / 'image-link.png').symlink_to(state / 'config.json')
        for other in (state / 'config.json', image.parent / '..' / 'config.json', image.parent / 'image-link.png'):
            assert call('DELETE', f'/files/pasted-image?path={quote(str(other))}')[0] == 404, other
        assert (state / 'config.json').exists()
        assert call('DELETE', f'/files/pasted-image?path={quote(str(image))}')[0] == 204 and not image.exists()

        # Where a key comes from
        assert call('GET', '/auth/firecrawl')[1]['source'] == 'from NUBOLS_FIRECRAWL_API_KEY'
        assert 'source' not in call('GET', '/auth/openrouter')[1]
        assert call('POST', '/auth/openrouter', {'api_key': 'saved'})[0] == 200
        assert call('GET', '/auth/openrouter')[1]['source'] == 'saved with /auth'

        # Claude Code signs in on a terminal
        assert call('POST', '/auth/claude', auth=False)[0] == 401
        assert call('POST', '/auth/claude', {'rows': 0})[0] == 400
        end = sign_in('wrong')
        assert end['exit_code'] == 4 and end['status'] == 'signed_out', end
        end = sign_in('good')
        assert end['exit_code'] == 0 and end['status'] == 'connected', end
        assert call('GET', '/auth/claude')[1]['authenticated']
        assert not list((state / 'chats').glob('*auth*')), 'signing in makes no chat'
    finally:
        process.terminate()
        process.wait(timeout=20)
print('PASS: pasted images stored and removed safely; key sources; Claude sign-in on a terminal')
