#!/usr/bin/env python3
"""Compare default and detailed active replay, terminal states and hook replay."""
import concurrent.futures
import urllib.error
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.request
from pathlib import Path
from nubols_home import write_config


waiting = threading.Event()
release = threading.Event()
allow_title = threading.Event()
allow_title.set()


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
            allow_title.wait(12)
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
        def draft():
            with request('/chats/transient', {}) as response:
                assert response.status == 201
                value = json.load(response)
            assert value['transient'] and value['history_revision'] == 'transient'
            key = value['chat']
            assert not (state / 'chats' / (key + '.json')).exists()
            return key

        def rejected(path, status, data=None, method=None):
            try:
                with request(path, data, method):
                    raise AssertionError(('unexpected success', path))
            except urllib.error.HTTPError as error:
                assert error.code == status, (path, error.code)

        unused = draft()
        with request('/chat/' + unused + '/transient', method='DELETE') as response:
            assert response.status == 204
        rejected('/chat/default/transient', 400, method='DELETE')
        rejected('/chat/' + unused, 404, {'publish_transient': True, 'message': 'expired'})

        named = draft()
        with request('/chat/' + named + '/title', {'publish_transient': True, 'title': 'First message'}, 'PUT') as response:
            result = json.load(response)
            assert result['chat'] == 'First_message' and result['display_name'] == 'First message', result
        assert json.loads((state / 'chats/First_message.json').read_text()) == []

        key = draft()
        with request('/chats?view=selection&current=' + key) as response:
            selected = json.load(response)['chats'][0]
            assert selected['chat'] == key and selected['active'] and not selected['saved'], selected
        folder = root / 'nested'
        folder.mkdir()
        with request('/chat/' + key + '/cwd', {'path': str(folder)}, 'PUT'):
            pass
        assert not any((state / 'chats').glob(key + '.*'))
        rejected('/chat/' + key, 400, {'publish_transient': True, 'message': 'reject', 'replace_last_user': 'old'})
        ready = threading.Barrier(2)

        def publish():
            ready.wait(timeout=5)
            try:
                with request('/chat/' + key + '?detail=live',
                             {'publish_transient': True, 'message': 'First message'}) as response:
                    events = frames(response)
            except urllib.error.HTTPError as error:
                assert error.code == 404, error
                return None
            if events[0]['type'] == 'error':
                assert events[0]['error_code'] == 'history_conflict', events
                return None
            assert events[0]['type'] == 'chat_published', events
            check_run(events, 'done')
            return events[0]['chat']

        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            jobs = [pool.submit(publish) for _ in range(2)]
            results = [job.result() for job in jobs]
        assert results.count(None) == 1 and 'First_message_2' in results, results
        saved = json.loads((state / 'chats/First_message_2.json').read_text())
        assert [m['content'] for m in saved if m['role'] == 'user'] == ['First message'], saved
        assert json.loads((state / 'chats/First_message_2.session').read_text())['cwd'] == str(folder)
        rejected('/chat/' + key, 404, {'publish_transient': True, 'message': 'expired'})
        assert not (state / 'chats/First_message_3.json').exists()
        def with_title(prompt):
            allow_title.clear()
            with request('/chat/' + draft() + '?title=filename',
                         {'publish_transient': True, 'message': prompt}) as response:
                stream = frames(response)
            name = stream[0]['chat']
            request_id = next(e['request_id'] for e in stream if e['type'] == 'user_accepted')
            path = '/chat/' + name + '/title/apply'
            with request(path, {'request_id': request_id}) as response:
                assert response.status == 202 and json.load(response)['pending']
            assert (state / 'chats' / (name + '.json')).exists()
            return name, request_id

        def resolve(name, request_id):
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                with request('/chat/' + name + '/title/apply', {'request_id': request_id}) as response:
                    if response.status == 200:
                        return json.load(response)['chat']
                    assert response.status == 202
                time.sleep(.02)
            raise AssertionError('title not ready')

        name, identity = with_title('Generate a title')
        allow_title.set()
        try:
            resolve(name, 'wrong request')
            raise AssertionError('applied another request’s title')
        except urllib.error.HTTPError as error:
            assert error.code == 409
        renamed = resolve(name, identity)
        assert renamed == 'Live_test', renamed
        assert not (state / 'chats' / (name + '.json')).exists()
        history = json.loads((state / 'chats/Live_test.json').read_text())
        assert history[0]['request_id'] == identity and history[-1]['content'] == 'reply', history
        settings = json.loads((state / 'chats/Live_test.session').read_text())
        assert 'llm_request_log' not in settings and settings['request_totals']['ledger']['requests'] >= 2, settings
        with request('/chat/Live_test/session') as response:
            full = json.loads(response.read())
        with request('/chat/Live_test/session?view=settings') as response:
            light = json.loads(response.read())
        log = full.pop('llm_request_log')
        assert [e['purpose'] for e in log].count('title') == 1 and all(e['event_id'] for e in log), log
        assert light == full, light
        # A chat's latest page and outline are kept until its history changes.
        def view(query):
            with request('/chat/Live_test?' + query) as response:
                return json.loads(response.read())
        for _ in range(2):
            page, outline = view('limit=20'), view('view=outline&limit=1')
            assert page['messages'][-1]['content'] == 'reply' and len(outline['outline']) == 1, (page, outline)
        saved = state / 'chats/Live_test.json'
        original = saved.read_text()
        saved.write_text(json.dumps(history + [{'role': 'user', 'content': 'one more'}]))
        page, outline = view('limit=20'), view('view=outline&limit=1')
        assert page['messages'][-1]['content'] == 'one more' and len(outline['outline']) == 2, (page, outline)
        assert page['history_revision'] == outline['history_revision'] != 'missing'
        saved.write_text(original)
        rejected('/chat/Live_test/title/apply', 409, {'request_id': identity})
        name, identity = with_title('Keep my choice')
        with request('/chat/' + name + '/title', {'title': 'Chosen title'}, 'PUT'):
            pass
        allow_title.set()
        assert resolve(name, identity) == name
        assert json.loads((state / 'chats' / (name + '.session')).read_text())['display_name'] == 'Chosen title'
        print('PASS: delayed filename generation, request binding, usage and explicit title precedence')
        print('PASS: transient release, rename, first message, settings, name collision and concurrent publication')
        print('PASS: live turn details, independent replay, hooks, failure and cancellation')
    finally:
        allow_title.set()
        release.set()
        process.terminate()
        process.wait(10)
        provider.shutdown()
