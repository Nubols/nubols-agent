#!/usr/bin/env python3
"""Server mode: a run the provider fails (a used-up quota) saves why it stopped.
The chat's history keeps a display-only `run_error` entry, so every later view
shows the error, and the model's next request never contains it. An error the
user fixes by signing in names the provider, not a command: apps differ there."""
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.request
from pathlib import Path
from nubols_home import write_config

QUOTA = 'You exceeded your current quota, please check your plan and billing details.'
seen = []  # each model request's messages


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            event = {'type': 'text', 'content': 'Error Test'}
        else:
            seen.append(request['messages'])
            said = request['messages'][-1].get('content', '')
            event = {'type': 'error', 'message': QUOTA} if 'quota' in said else {'type': 'text', 'content': 'fine'}
        self.wfile.write(('data: ' + json.dumps(event) + '\n\ndata: [DONE]\n\n').encode()); self.wfile.flush()


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-run-error-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False,
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_CLAUDE_CODE=str(root / 'none'), NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='error-test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None):
        body = None if data is None else json.dumps(data).encode()
        return urllib.request.urlopen(urllib.request.Request(
            f'http://127.0.0.1:{port}{path}', data=body,
            headers={'Authorization': 'Bearer error-test', 'Content-Type': 'application/json'}), timeout=15)

    try:
        deadline = time.monotonic() + 10
        while True:
            try:
                request('/health').close(); break
            except OSError:
                if time.monotonic() > deadline: raise
                time.sleep(0.05)

        with request('/chat/errors', {'message': 'quota check'}) as response:
            stream = response.read().decode()
        assert '"status":"failed"' in stream, stream

        with request('/chat/errors') as response:
            history = json.load(response)['messages']
        errors = [m for m in history if m.get('role') == 'event' and m.get('event') == 'run_error']
        assert len(errors) == 1, history
        assert errors[0]['content'] == QUOTA and errors[0]['error_code'] == 'provider_error', errors

        # The next turn works, and the model never sees the saved error.
        with request('/chat/errors', {'message': 'try again'}) as response:
            response.read()
        assert QUOTA not in json.dumps(seen[-1]), seen[-1]
        assert not any(m.get('event') == 'run_error' for m in seen[-1]), seen[-1]
        assert 'provider_setup' not in errors[0] and 'provider_setup' not in stream, 'a used-up quota is not a sign-in problem'

        # A provider that needs signing in is named, live and in the history.
        with request('/chat/sign-in', {'message': 'hello', 'model': 'claude-agent/sonnet'}) as response:
            stream = response.read().decode()
        assert '"provider_setup":"claude-agent"' in stream and '/auth' not in stream, stream
        with request('/chat/sign-in') as response:
            last = json.load(response)['messages'][-1]
        assert last.get('content') == 'Claude Code is not installed.' and last.get('provider_setup') == 'claude-agent', last
        print('run_error_history_test: PASS')
    finally:
        process.terminate()
        try: process.wait(timeout=5)
        except subprocess.TimeoutExpired: process.kill()
        provider.shutdown()
