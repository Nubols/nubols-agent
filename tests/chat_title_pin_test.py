#!/usr/bin/env python3
"""Server mode: PUT /chat/:name/title sets the title lists show (the chat keeps
its key) and PUT /chat/:name/pin pins a chat; /chats reports both. A reply makes a chat
unread until PUT /chat/:name/read, or a terminal that shows it."""
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.error, urllib.request
from pathlib import Path
from nubols_home import write_config


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        text = 'Generated Title' if 'You generate descriptive conversation titles.' in request.get('system', '') else 'ok'
        self.wfile.write(('data: ' + json.dumps({'type': 'text', 'content': text}) + '\n\ndata: [DONE]\n\n').encode())


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-title-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False,
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='title-test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None, method=None):
        body = None if data is None else json.dumps(data).encode()
        return urllib.request.urlopen(urllib.request.Request(
            f'http://127.0.0.1:{port}{path}', data=body, method=method,
            headers={'Authorization': 'Bearer title-test', 'Content-Type': 'application/json'}), timeout=10)

    def status(path, data):
        try:
            with request(path, data, 'PUT') as response:
                return response.status
        except urllib.error.HTTPError as error:
            return error.code

    def listed(name):
        with request('/chats') as response:
            return next(chat for chat in json.load(response)['chats'] if chat['name'] == name)

    try:
        for _ in range(200):
            try:
                with request('/health/ready'):
                    break
            except OSError:
                time.sleep(0.05)
        for chat in ('first', 'second'):
            with request(f'/chat/{chat}', {'message': 'hello'}) as response:
                response.read()

        with request('/chat/first/title', {'title': '  My   renamed\nchat  '}, 'PUT') as response:
            assert json.load(response)['display_name'] == 'My renamed chat'
        time.sleep(0.5)  # a late generated title must not replace it
        entry = listed('first')
        assert entry['display_name'] == 'My renamed chat' and entry['name'] == 'first', entry
        assert (state / 'chats/first.json').exists(), 'the chat keeps its key'
        assert status('/chat/first/title', {'title': '   '}) == 400
        assert status('/chat/first/title', {}) == 400
        assert status('/chat/missing/title', {'title': 'x'}) == 404

        assert listed('second')['pinned_at_ms'] == 0
        with request('/chat/second/pin', {'pinned': True}, 'PUT') as response:
            pinned_at = json.load(response)['pinned_at_ms']
        assert pinned_at > 0 and listed('second')['pinned_at_ms'] == pinned_at
        with request('/chat/second/pin', {'pinned': False}, 'PUT'):
            pass
        assert listed('second')['pinned_at_ms'] == 0
        assert status('/chat/second/pin', {'pinned': 'yes'}) == 400
        assert status('/chat/missing/pin', {'pinned': True}) == 404

        # A reply nobody saw, read in one client; a terminal showing the chat reads it.
        def eventually(name, unread):
            for _ in range(100):  # The reply's stream ends just before its run.
                if listed(name)['unread'] == unread:
                    return
                time.sleep(0.05)
            raise AssertionError((name, 'unread should be', unread, listed(name)))

        eventually('first', True)
        eventually('second', True)
        with request('/chat/first/read', {}, 'PUT'):
            pass
        assert not listed('first')['unread'] and listed('second')['unread']
        assert status('/chat/missing/read', {}) == 404
        with request('/frontend/events?client=terminal') as feed:
            with request('/frontend/focus', {'chat': 'second', 'client': 'terminal'}, 'PUT'):
                pass
            assert not listed('second')['unread'], 'opening it in a terminal reads it'
            with request('/chat/second', {'message': 'seen'}) as response:
                response.read()
            with request('/chat/first', {'message': 'not seen'}) as response:
                response.read()
            eventually('first', True)
            assert not listed('second')['unread'], 'a terminal shows it'
            events = b''
            while b'"unread":true' not in events:
                events += feed.readline()
            assert b'"chat":"first"' in events.splitlines()[-1], events[-300:]

        # Paged history: the latest turn first, older pages through `before`.
        with request('/chat/second', {'message': 'again'}) as response:
            response.read()
        def get(path):
            try:
                with request(path) as response:
                    return response.status, json.load(response)
            except urllib.error.HTTPError as error:
                return error.code, None
        code, full = get('/chat/second')
        assert code == 200 and 'has_more' not in full and len(full['messages']) >= 4, full
        code, page = get('/chat/second?limit=1')
        assert code == 200 and page['has_more'] and page['messages'][0]['role'] == 'user', page
        assert page['messages'][0]['content'] == 'again' and page['messages'] == full['messages'][-len(page['messages']):], page
        code, older = get(f"/chat/second?limit=50&before={page['first_index']}")
        assert code == 200 and not older['has_more'] and older['first_index'] == 0, older
        assert older['messages'] + page['messages'] == full['messages'], (older, page)
        for bad in ('limit=0', 'limit=x', 'limit=1001', 'before=1', 'limit=5&before=-1'):
            assert get(f'/chat/second?{bad}')[0] == 400, bad
        print('PASS: chat titles set by the user keep the chat key; pin and unpin are listed; history pages')
    finally:
        process.terminate()
        process.wait(10)
        provider.shutdown()
