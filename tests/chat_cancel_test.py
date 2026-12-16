#!/usr/bin/env python3
"""Server mode: POST /chat/:name/cancel stops the chat's running turn whatever
started it, as Ctrl+C does in the TUI: the user's send, a queued message and a
hook's run. The queue stays: the next queued item runs after the stopped one."""
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.error, urllib.request
from pathlib import Path
from nubols_home import write_config

asked = []  # what each turn was started by, in order


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            self.wfile.write(('data: ' + json.dumps({'type': 'text', 'content': 'Cancel Test'}) + '\n\n').encode())
        else:
            last = request['messages'][-1]
            started_by = last.get('hook') or last.get('content', '')
            asked.append(started_by)
            # Every answer is long (20s): a turn that ends sooner was stopped.
            for _ in range(200):
                time.sleep(0.1)
                try:
                    self.wfile.write(('data: ' + json.dumps({'type': 'text', 'content': '.'}) + '\n\n').encode())
                    self.wfile.flush()
                except OSError:
                    return
        try:
            self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()
        except OSError:
            pass


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-cancel-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False,
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    (state / 'hooks.json').write_text(json.dumps({'hooks': [
        {'name': 'ping', 'event': 'webhook', 'path': '/webhook/ping', 'default': True, 'prompt': 'ping arrived'}]}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='cancel-test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None, method=None, timeout=10):
        body = None if data is None else json.dumps(data).encode()
        return urllib.request.urlopen(urllib.request.Request(
            f'http://127.0.0.1:{port}{path}', data=body, method=method,
            headers={'Authorization': 'Bearer cancel-test', 'Content-Type': 'application/json'}), timeout=timeout)

    def wait(predicate, what, timeout=15):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if predicate():
                return
            time.sleep(0.05)
        raise AssertionError(what)

    def runs():
        with request('/runs') as response:
            return [run for run in json.load(response)['runs'] if run['chat'] == 'default']

    def cancel():
        with request('/chat/default/cancel', {}, method='POST') as response:
            assert response.status == 202, response.status

    def stopped_within(what, seconds=6):
        wait(lambda: not runs(), what, timeout=seconds)

    try:
        for _ in range(200):
            try:
                with request('/health/ready'):
                    break
            except OSError:
                time.sleep(0.05)

        # Nothing running: nothing to stop.
        try:
            request('/chat/default/cancel', {}, method='POST')
            raise AssertionError('cancel with no turn')
        except urllib.error.HTTPError as error:
            assert error.code == 404, error.code

        # A hook's run.
        with request('/webhook/ping', {'x': 1}):
            pass
        wait(lambda: asked == ['ping'], ('the hook run starts', asked))
        assert [run['source'] for run in runs()] != ['http'], runs()
        cancel()
        stopped_within('the hook run stops')

        # The user's send, with a message queued behind it.
        def send():
            try:
                with request('/chat/default', {'message': 'slow turn'}, timeout=60) as response:
                    for _ in response:
                        pass
            except OSError:
                pass
        turn = threading.Thread(target=send); turn.start()
        wait(lambda: asked[-1:] == ['slow turn'], ('the send starts', asked))
        with request('/chat/default/queue', {'message': 'queued turn'}):
            pass
        cancel()
        # The queue stays: the queued message runs next, and it stops too.
        wait(lambda: asked[-1:] == ['queued turn'], ('the queued message runs after the stopped send', asked))
        turn.join(10)
        assert runs() and runs()[0]['source'] != 'http', runs()
        cancel()
        stopped_within('the queued message stops')
        assert asked == ['ping', 'slow turn', 'queued turn'], asked
        print('PASS: chat cancel stops a hook run, a send and a queued message; the queue stays')
    finally:
        process.terminate()
        process.wait(10)
        provider.shutdown()
