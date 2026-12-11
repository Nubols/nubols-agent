#!/usr/bin/env python3
"""Server mode: a step's text and its tool calls are both saved. The text the
model writes before calling a tool ("Let me read it.") is in the chat's
history page with those calls, and in the model's next request, instead of
showing only while it streams."""
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.request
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
            self.send({'type': 'text', 'content': 'Step Text'})
        else:
            asked.append(request['messages'])
            if request['messages'][-1].get('role') == 'user':
                self.send({'type': 'text', 'content': 'Let me read it.'})
                self.send({'type': 'tool', 'name': 'read_file', 'args': {'path': 'notes.txt'}})
            else:
                self.send({'type': 'text', 'content': 'It says hello.'})
        self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-step-text-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    (root / 'notes.txt').write_text('hello\n')
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False, 'security_mode': 'full',
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='step-text-test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None, timeout=10):
        body = None if data is None else json.dumps(data).encode()
        return urllib.request.urlopen(urllib.request.Request(
            f'http://127.0.0.1:{port}{path}', data=body,
            headers={'Authorization': 'Bearer step-text-test', 'Content-Type': 'application/json'}), timeout=timeout)

    try:
        for _ in range(200):
            try:
                with request('/health/ready'):
                    break
            except OSError:
                time.sleep(0.05)
        with request('/chat/default', {'message': 'read the notes'}, timeout=30) as response:
            response.read()

        with request('/chat/default?limit=50') as response:
            messages = json.load(response)['messages']
        replies = [m for m in messages if m['role'] == 'assistant']
        assert replies[0]['content'] == 'Let me read it.', replies
        assert [call['name'] for call in replies[0].get('tool_calls', [])] == ['read_file'], replies
        assert replies[-1]['content'] == 'It says hello.', replies

        second = asked[1]
        roles = [(m['role'], m.get('content') if m['role'] == 'assistant' else m.get('name')) for m in second if m['role'] in ('assistant', 'tool_use')]
        assert roles[:2] == [('assistant', 'Let me read it.'), ('tool_use', 'read_file')], roles
        print('PASS: a step\'s text is saved with its tool calls: in the history page and in the next model request')
    finally:
        process.terminate()
        process.wait(10)
        provider.shutdown()
