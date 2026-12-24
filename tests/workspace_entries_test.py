#!/usr/bin/env python3
"""File bytes (images, downloads) and renaming inside the workspace, never outside it."""
import json, os, socket, subprocess, sys, time, urllib.error, urllib.parse, urllib.request
from pathlib import Path
from nubols_home import temporary_home, write_config

binary = str(Path(sys.argv[1]).resolve())
with temporary_home('nubols-entries-') as directory:
    root, state = Path(directory) / 'work', Path(directory) / 'state'
    (root / 'art').mkdir(parents=True)
    state.mkdir()
    write_config(state / 'config.json', json.dumps({'provider': 'mock', 'model': 'mock-model'}))
    big = bytes(range(256)) * 12000  # 3 MB: over the text preview's limit
    (root / 'art' / 'Logo ñ.PNG').write_bytes(big)
    (root / 'page.svg').write_text('<svg xmlns="http://www.w3.org/2000/svg"/>')
    (root / 'empty.txt').write_text('')
    (root / 'run.html').write_text('<script>1</script>')
    links = os.name != 'nt'
    if links:
        (root / 'link.png').symlink_to(state / 'config.json')
        (root / 'out').symlink_to(state, target_is_directory=True)
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='t', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', str(root), '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)

    def call(path, body=None, token='t'):
        request = urllib.request.Request(f'http://127.0.0.1:{port}{path}', data=None if body is None else json.dumps(body).encode(),
                                         headers={'Authorization': f'Bearer {token}', 'Content-Type': 'application/json'})
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                return response.status, response.headers, response.read()
        except urllib.error.HTTPError as error:
            return error.code, error.headers, error.read()

    def raw(path, **options):
        return call('/workspace/raw?path=' + urllib.parse.quote(path), **options)

    def rename(path, name):
        status, _, body = call('/workspace/rename', {'path': path, 'name': name})
        return status, json.loads(body)

    try:
        for _ in range(200):
            try:
                if call('/health/ready')[0] == 200:
                    break
            except OSError:
                time.sleep(.05)
        status, headers, body = raw('art/Logo ñ.PNG')
        assert status == 200 and body == big and headers['Content-Type'] == 'image/png'
        # A browser never runs these as pages.
        for name, kind in (('page.svg', 'image/svg+xml'), ('run.html', 'application/octet-stream')):
            status, headers, _ = raw(name)
            assert headers['Content-Type'] == kind and headers['Content-Disposition'] == 'attachment'
            assert 'sandbox' in headers['Content-Security-Policy'] and headers['X-Content-Type-Options'] == 'nosniff'
        assert raw('empty.txt')[0] == 200 and raw('empty.txt')[2] == b''
        assert raw('page.svg', token='wrong')[0] == 401
        assert raw('missing.png')[0] == 404 and raw('art')[0] == 400
        for path in ('', '.', '../state/config.json', '/etc/passwd', 'art/../../state/config.json'):
            assert raw(path)[0] == 400, path
        if links:
            assert raw('link.png')[0] == 404 and raw('out/config.json')[0] == 404
            assert rename('link.png', 'a.png')[0] == 404 and rename('out/config.json', 'x')[0] == 404

        assert rename('art/Logo ñ.PNG', 'logo.png') == (200, {'path': 'art/logo.png'})
        assert (root / 'art' / 'logo.png').read_bytes() == big and not (root / 'art' / 'Logo ñ.PNG').exists()
        # Folders too, but never over something else, elsewhere, or with an unusable name.
        assert rename('art', 'design') == (200, {'path': 'design'}) and (root / 'design' / 'logo.png').exists()
        status, answer = rename('empty.txt', 'page.svg')
        assert status == 409 and 'already exists' in answer['error'] and (root / 'page.svg').read_text().startswith('<svg')
        for name in ('', '.', '..', 'a/b', '../x', 'a\\b', 'a\nb', 'x' * 256):
            assert rename('empty.txt', name)[0] == 400, name
        assert rename('.', 'x')[0] == 400 and rename('gone', 'x')[0] == 404
        assert (root / 'empty.txt').exists()
        features = json.loads(call('/runtime/capabilities')[2]).get('features', {})
        assert features.get('workspace_raw') and features.get('workspace_rename'), features
    finally:
        process.terminate()
        process.wait(10)
print('workspace entries: ok')
