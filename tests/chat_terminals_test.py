#!/usr/bin/env python3
"""Server mode: the chat's background terminals are listed on
GET /chat/:name/terminals and streamed as {"type":"terminals"} on the chat's
event stream when one starts and when it exits; the user can stop one with
POST /chat/:name/terminals/:terminal/stop, and no notice turn follows."""
import base64, http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.error, urllib.request
from pathlib import Path
from nubols_home import write_config

asked = []


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass

    def send(self, event):
        self.wfile.write(('data: ' + json.dumps(event) + '\n\n').encode()); self.wfile.flush()

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            self.send({'type': 'text', 'content': 'Terminals Test'})
        else:
            last = request['messages'][-1]
            asked.append(last)
            if last.get('role') == 'user' and last.get('content') == 'start one':
                self.send({'type': 'tool', 'name': 'bash', 'args': {
                    'cmd': 'sleep 60', 'description': 'Wait a minute', 'background': True}})
            else:
                self.send({'type': 'text', 'content': 'ok'})
        self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-terminals-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False, 'security_mode': 'full',
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='terminals-test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None, method=None, timeout=10):
        body = None if data is None else json.dumps(data).encode()
        return urllib.request.urlopen(urllib.request.Request(
            f'http://127.0.0.1:{port}{path}', data=body, method=method,
            headers={'Authorization': 'Bearer terminals-test', 'Content-Type': 'application/json'}), timeout=timeout)

    def wait(predicate, what, timeout=15):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if predicate():
                return
            time.sleep(0.05)
        raise AssertionError(what)

    def listed():
        with request('/chat/default/terminals') as response:
            return json.load(response)['items']

    try:
        for _ in range(200):
            try:
                with request('/health/ready'):
                    break
            except OSError:
                time.sleep(0.05)

        streamed = []

        def watch_events():
            with request('/chat/default/events', timeout=90) as stream:
                for line in stream:
                    if line.startswith(b'data: {'):
                        event = json.loads(line[6:])
                        if event.get('type') == 'terminals':
                            streamed.append(event['items'])
        threading.Thread(target=watch_events, daemon=True).start()
        time.sleep(0.3)
        assert listed() == [], 'no terminals yet'

        before = time.time() * 1000
        with request('/chat/default', {'message': 'start one'}, timeout=30) as response:
            response.read()
        wait(lambda: streamed and streamed[-1] and streamed[-1][0]['running'], ('the start is streamed', streamed))
        [item] = listed()
        assert item['name'] == 'sleep' or item['name'].startswith('bash'), item
        assert item['command'] == 'sleep 60' and item['description'] == 'Wait a minute', item
        assert item['running'] is True and 'exit_code' not in item, item
        assert before - 5000 < item['started_at_ms'] <= time.time() * 1000, item
        assert streamed[-1] == [item], streamed

        try:
            request('/chat/default/terminals/nope/stop', {})
            raise AssertionError('stopped a missing terminal')
        except urllib.error.HTTPError as error:
            assert error.code == 404
        turns = len(asked)
        with request(f'/chat/default/terminals/{item["name"]}/stop', {}) as response:
            assert json.load(response)['ok'] is True
        wait(lambda: streamed[-1] and streamed[-1][0]['running'] is False, ('the exit is streamed', streamed))
        [stopped] = listed()
        assert stopped['running'] is False and 'exit_code' in stopped, stopped
        time.sleep(1)
        assert len(asked) == turns, ('a stop by the user starts no notice turn', asked[turns:])
        # The user's own shell: their pager, and it ends with the last reader.
        with request('/chats/transient', {}) as response:
            shell_chat = json.load(response)['chat']
        with request(f'/chat/{shell_chat}/terminals', {'name': 'shell-1', 'user_shell': True, 'rows': 24, 'columns': 80}) as response:
            assert json.load(response)['terminal'] == 'shell-1'

        def shells():
            with request(f'/chat/{shell_chat}/terminals') as response:
                return json.load(response)['items']
        typed = base64.b64encode(b'echo "pager=[$PAGER]"\n').decode()
        with request(f'/chat/{shell_chat}/terminals/shell-1/stream') as stream:
            request(f'/chat/{shell_chat}/terminals/shell-1/input', {'data': typed}).close()
            seen = b''
            while b'pager=[]' not in seen:
                line = stream.readline()
                if line.startswith(b'data: {'):
                    seen += base64.b64decode(json.loads(line[6:]).get('data', ''))
            assert shells()[0]['running'] is True
        wait(lambda: not any(item['running'] for item in shells()), 'the shell ends with its window')

        log = (state / 'logs' / 'server.log').read_text()
        assert '"http.received"' in log and '"tool.started"' in log and '"terminal.finished"' in log, log[-2000:]
        assert 'terminals-test' not in log, 'the API token never reaches the server log'
        print('PASS: terminals listed and streamed on start and exit; the user can stop one; the server keeps a log')
    finally:
        process.terminate()
        process.wait(10)
        provider.shutdown()
