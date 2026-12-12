#!/usr/bin/env python3
"""Compare default and detailed active replay, terminal states and hook replay."""
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.request
from pathlib import Path
from nubols_home import write_config


waiting = threading.Event()
release = threading.Event()


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()

        def emit(kind, **fields):
            self.wfile.write(('data: ' + json.dumps(dict(type=kind, **fields)) + '\n\n').encode())
            self.wfile.flush()

        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            emit('text', content='Live test')
        else:
            last = request['messages'][-1].get('content', '')
            if last == 'tool':
                emit('text', content='Running')
                emit('tool_start', name='bash')
                emit('tool', name='bash', args={'cmd': 'printf sample'})
            elif last == 'failure':
                waiting.set()
                release.wait(10)
                emit('error', message='insufficient_quota')
            elif last == 'cancel':
                emit('text', content='partial')
                waiting.set()
                release.wait(10)
            elif any(m.get('role') == 'tool_result' for m in request['messages']) and not release.is_set():
                emit('text', content='Finished')
                waiting.set()
                release.wait(10)
            else:
                emit('text', content='reply')
        self.wfile.write(b'data: [DONE]\n\n')


def frames(response, until=None):
    events = []
    for line in response:
        if line == b'data: [DONE]\n':
            assert not until, events
            return events
        if line.startswith(b'data: {'):
            event = json.loads(line[6:])
            events.append(event)
            if event['type'] == until:
                return events
    raise AssertionError(('unexpected EOF', events))


def check_run(events, status):
    starts = [e for e in events if e['type'] == 'live_run_start']
    ends = [e for e in events if e['type'] == 'live_run_end']
    assert len(starts) == len(ends) == 1, events
    assert starts[0]['history_size'] > 0 and starts[0]['run_id'] == ends[0]['run_id'], events
    assert ends[0]['status'] == status, events
    return starts[0]['run_id']


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-live-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False, 'security_mode': 'full',
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    (state / 'hooks.json').write_text(json.dumps({'hooks': [
        {'name': 'ping', 'event': 'webhook', 'path': '/webhook/ping', 'default': True, 'prompt': 'ping arrived'}]}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='live-test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None, method=None, timeout=10):
        body = None if data is None else json.dumps(data).encode()
        return urllib.request.urlopen(urllib.request.Request(
            f'http://127.0.0.1:{port}{path}', data=body, method=method,
            headers={'Authorization': 'Bearer live-test', 'Content-Type': 'application/json'}), timeout=timeout)

    try:
        for _ in range(200):
            try:
                with request('/health/ready'):
                    break
            except OSError:
                time.sleep(0.05)

        with request('/runtime/capabilities') as response:
            assert json.load(response)['features']['live_turn_events'] is True

        # The POST is deliberately plain. A late live subscriber must still
        # replay the completed first step while the second request is blocked.
        with request('/chat/default', {'message': 'tool'}) as plain:
            assert waiting.wait(8), 'second request did not start'
            with request('/chat/default/stream?detail=live') as replay:
                assert replay.status == 200
                release.set()
                detailed = frames(replay)
            ordinary = frames(plain)
        run_id = check_run(detailed, 'done')
        assert ordinary[0]['request_id'] == run_id
        extra = {'live_run_start', 'live_run_end', 'request_start', 'request_end',
                 'tool_start', 'tool_output', 'retry'}
        assert [e for e in detailed if e['type'] not in extra] == ordinary, (detailed, ordinary)
        assert [e['type'] for e in detailed].count('request_start') == 2, detailed
        ends = [e for e in detailed if e['type'] == 'request_end']
        assert [(e['has_pending_tools'], e['content']) for e in ends] == [(True, 'Running'), (False, 'Finished')], ends
        assert any(e['type'] == 'tool_start' and e['name'] == 'bash' for e in detailed), detailed
        tool = next(e for e in ordinary if e['type'] == 'tool_call')
        chunks = [e for e in detailed if e['type'] == 'tool_output']
        assert ''.join(e['content'] for e in chunks) == 'sample', detailed
        assert all(e['id'] == tool['id'] and e['name'] == tool['name'] for e in chunks)

        with request('/webhook/ping', {'x': 1}):
            pass
        with request('/chat/default/events?replay=tail&detail=live') as stream:
            hook = frames(stream, 'hook_end')
        check_run(hook, 'done')
        with request('/chat/default/events?replay=tail') as stream:
            assert frames(stream, 'hook_end') == [e for e in hook if e['type'] not in extra]

        release.clear()
        waiting.clear()
        with request('/chat/default?detail=live', {'message': 'failure'}) as stream:
            assert waiting.wait(8)
            with request('/chat/default/stream') as replay:
                release.set()
                legacy = frames(replay)
            failure = frames(stream)
        assert [e['type'] for e in legacy] == ['user_accepted', 'text', 'status'], legacy
        assert legacy[1]['content'] == '[error] insufficient_quota\n', legacy
        check_run(failure, 'failed')
        assert any(e['type'] == 'error' and e['content'] == 'insufficient_quota' for e in failure), failure
        assert all(e['type'] != 'text' for e in failure), failure

        waiting.clear()
        release.clear()
        with request('/chat/default?detail=live', {'message': 'cancel'}) as stream:
            assert waiting.wait(8)
            with request('/chat/default/cancel', {}) as response:
                assert json.load(response)['ok']
            release.set()
            cancelled = frames(stream)
        check_run(cancelled, 'cancelled')
        assert any(e['type'] == 'status' and e['status'] == 'stopped' for e in cancelled), cancelled
        print('PASS: live turn details, independent replay, hooks, failure and cancellation')
    finally:
        release.set()
        process.terminate()
        process.wait(10)
        provider.shutdown()
