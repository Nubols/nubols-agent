#!/usr/bin/env python3
"""What an attached terminal does over the API: turns, steering, queue, commands, hooks for the open chat."""
import http.server, json, os, queue, socket, subprocess, sys, tempfile, threading, time
import urllib.error, urllib.request
from pathlib import Path
from nubols_home import write_config

waiting = threading.Event()
release = threading.Event()
requests = []


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        requests.append(request)
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()

        def emit(kind, **fields):
            self.wfile.write(('data: ' + json.dumps(dict(type=kind, **fields)) + '\n\n').encode())
            self.wfile.flush()

        users = [m.get('content', '') for m in request['messages'] if m.get('role') == 'user']
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            emit('text', content='Attached terminal')
        elif users and users[-1].startswith('hold'):
            emit('text', content='partial')
            waiting.set()
            release.wait(15)
        else:
            emit('text', content='reply')
        try:
            self.wfile.write(b'data: [DONE]\n\n')
        except OSError:
            pass


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-frontend-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({
        'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False, 'security_mode': 'full',
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    (state / 'commands').mkdir()
    (state / 'commands' / 'ask.md').write_text('---\ndescription: Ask it\n---\nPlease $ARGUMENTS')
    (state / 'history').write_text('\x1ffirst\\nline\nolder format\n')
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def open_request(method, path, data=None, token='test', timeout=20):
        return urllib.request.urlopen(urllib.request.Request(
            f'http://127.0.0.1:{port}{path}', data=None if data is None else json.dumps(data).encode(), method=method,
            headers={'Authorization': 'Bearer ' + token, 'Content-Type': 'application/json'}), timeout=timeout)

    def call(method, path, data=None, token='test'):
        try:
            with open_request(method, path, data, token) as response:
                return response.status, json.loads(response.read() or 'null')
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read() or 'null') if token == 'test' else None

    def events(response):
        for line in response:
            if line == b'data: [DONE]\n':
                return
            if line.startswith(b'data: {'):
                yield json.loads(line[6:])

    def turn(chat, body):
        with open_request('POST', f'/frontend/chats/{chat}/turns', body) as response:
            return list(events(response))

    def history(chat):
        return call('GET', f'/frontend/chats/{chat}/history')[1]

    try:
        for _ in range(200):
            try:
                with open_request('GET', '/health/ready'):
                    break
            except OSError:
                time.sleep(.05)
        capabilities = call('GET', '/runtime/capabilities')[1]
        assert capabilities['features']['terminal_frontend'] is True
        # A host that passes no metadata (the desktop) still learns the folder new chats start in.
        assert os.path.realpath(capabilities['workspace_root']) == os.path.realpath(directory)
        for method, path in (('GET', '/frontend/events'), ('GET', '/frontend/recall'), ('POST', '/frontend/chats/x/turns'),
                             ('PUT', '/frontend/focus')):
            assert call(method, path, None if method == 'GET' else {}, token='wrong')[0] == 401, path

        # The prompts typed before.
        assert call('GET', '/frontend/recall') == (200, {'entries': ['first\nline', 'older format']})
        assert call('POST', '/frontend/recall', {'entry': ''})[0] == 400
        for _ in range(2):
            assert call('POST', '/frontend/recall', {'entry': 'back\\slash\nnext'})[0] == 200
        assert call('GET', '/frontend/recall')[1]['entries'] == ['first\nline', 'older format', 'back\\slash\nnext']
        assert (state / 'history').stat().st_mode & 0o777 == 0o600

        # An unsaved chat: a command that changes nothing, then its first turn.
        draft = call('POST', '/chats/transient')[1]['chat']
        info = call('GET', f'/frontend/chats/{draft}')[1]
        assert not info['saved'] and info['agent'] is None and info['model'] == 'mock-model' and info['security_mode'] == 'full', info
        assert call('GET', '/frontend/chats/absent')[0] == 404 and call('GET', f'/frontend/chats/{draft}?agent=x')[0] == 400
        assert call('GET', f'/frontend/chats/{draft}/commands')[1] == {'commands': [{'name': 'ask', 'description': 'Ask it'}]}
        ran = call('POST', f'/frontend/chats/{draft}/commands', {'id': 'c1', 'message': '/cwd'})[1]
        assert ran['output'][0]['label'] == 'Directory' and not ran['run_agent'], ran
        assert history(draft)['messages'] == []
        asked = call('POST', f'/frontend/chats/{draft}/commands', {'id': 'c2', 'message': '/ask be brief'})[1]
        assert asked['run_agent'] and asked['message'] == 'Please be brief', asked
        assert call('POST', f'/frontend/chats/{draft}/turns', {})[0] == 400, 'nothing to answer'
        ran = turn(draft, {'message': asked['message']})
        first, chat = ran[0], ran[0]['chat']
        assert first['type'] == 'turn_started' and first['published'] and first['title_pending'] and chat == 'Please_be_brief', first
        assert [e['type'] for e in ran[1:3]] == ['live_run_start', 'request_start'] and ran[-1]['type'] == 'live_run_end', ran
        assert ran[-1]['status'] == 'done' and ran[-1]['run_id'] == first['run_id']
        assert call('GET', f'/frontend/chats/{draft}')[0] == 404, 'the draft became the saved chat'
        saved = history(chat)
        assert [m['role'] for m in saved['messages']] == ['user', 'assistant'], 'commands leave no rows'
        deadline = time.monotonic() + 10
        while (answer := call('POST', f'/chat/{chat}/title/apply', {'request_id': first['run_id']}))[0] == 202:
            assert time.monotonic() < deadline
            time.sleep(.05)
        assert answer == (200, {'chat': 'Attached_terminal', 'pending': False}), answer
        chat = 'Attached_terminal'

        # Turns need the history the user saw.
        saved = history(chat)
        assert call('POST', f'/frontend/chats/{chat}/turns', {'message': 'x', 'history_revision': 'stale'})[0] == 409
        for body in ({'message': ''}, {'message': 'a', 'event': {}}, {'event': {'role': 'user'}}, []):
            assert call('POST', f'/frontend/chats/{chat}/turns', body)[0] == 400, body
        assert history(chat)['history_revision'] == saved['history_revision']

        # The event feed: hooks for the open chat come here instead of running.
        feed = queue.Queue()
        stream = open_request('GET', '/frontend/events')
        threading.Thread(target=lambda: [feed.put(e) for e in events(stream)], daemon=True).start()

        def wait_for(kind, **fields):
            while True:
                event = feed.get(timeout=10)
                if event['type'] == kind and all(event.get(k) == v for k, v in fields.items()):
                    return event

        assert wait_for('runs')['runs'] == []
        assert call('PUT', '/frontend/focus', {'chat': 'absent'})[0] == 404
        assert call('PUT', '/frontend/focus', {'chat': chat})[0] == 200
        assert json.loads((state / 'state.json').read_text())['active_chat'] == chat

        # A turn that is steered, and one message it ends before taking.
        result = []
        thread = threading.Thread(target=lambda: result.extend(
            turn(chat, {'message': 'hold on', 'history_revision': saved['history_revision']})))
        thread.start()
        assert waiting.wait(10)
        started = wait_for('run_status', action='started')['run']
        assert started['chat'] == chat and started['source'] == 'tui' and started['cancellable'], started
        assert call('POST', f'/frontend/chats/{chat}/steer', {'message': ''})[0] == 400
        assert call('POST', f'/frontend/chats/{chat}/steer', {'message': 'steered words'})[0] == 202
        release.set()
        thread.join(15)
        assert any(e['type'] == 'steered' and e['message']['content'] == 'steered words' for e in result), result
        assert result[-1]['status'] == 'done'
        assert wait_for('run_status', action='finished')['run']['id'] == started['id']
        call('POST', f'/frontend/chats/{chat}/steer', {'message': 'too late'})
        assert call('DELETE', f'/frontend/chats/{chat}/steer') == (200, {'messages': ['too late']})
        assert call('DELETE', f'/frontend/chats/{chat}/steer') == (200, {'messages': []})

        # Cancelling ends the turn and keeps what was said.
        waiting.clear(); release.clear(); result.clear()
        revision = history(chat)['history_revision']
        thread = threading.Thread(target=lambda: result.extend(turn(chat, {'message': 'hold again', 'history_revision': revision})))
        thread.start()
        assert waiting.wait(10)
        run = wait_for('run_status', action='started')['run']['id']
        # Meanwhile a command may read the saved chat, or wait and be cancelled.
        live = call('POST', f'/frontend/chats/{chat}/commands', {'id': 'c3', 'message': '/context', 'snapshot': True})[1]
        assert live['output'][0]['kind'] == 'context', live
        blocked = []
        waiter = threading.Thread(target=lambda: blocked.append(
            call('POST', f'/frontend/chats/{chat}/commands', {'id': 'c4', 'message': '/cwd'})))
        waiter.start()
        deadline = time.monotonic() + 5
        while call('DELETE', '/frontend/commands/c4')[0] == 404:
            assert time.monotonic() < deadline
            time.sleep(.02)
        waiter.join(10)
        assert blocked == [(200, {'cancelled': True})], blocked
        assert call('DELETE', '/frontend/commands/c4')[0] == 404
        assert call('POST', f'/runs/{run}/cancel', {})[0] == 200
        release.set()
        thread.join(15)
        assert result[-1]['type'] == 'live_run_end' and result[-1]['status'] == 'cancelled', result[-1]

        # An event the terminal was given becomes a turn like a message.
        saved = history(chat)
        event = {'role': 'event', 'hook': 'ping', 'source': 'cron', 'content': 'ping arrived', 'created_at_ms': 1}
        ran = turn(chat, {'event': event, 'history_revision': saved['history_revision']})
        assert ran[-1]['status'] == 'done'
        row = history(chat)['messages'][len(saved['messages'])]
        assert row['role'] == 'event' and row['hook'] == 'ping' and row['content'] == 'ping arrived', row

        # What waits for the chat, exactly as the terminal left it.
        entries = ['next', '/compact', '!ls', {'event': event}]
        assert call('PUT', f'/frontend/chats/{chat}/pending', {'entries': entries})[0] == 200
        assert call('GET', f'/frontend/chats/{chat}/pending') == (200, {'entries': entries})
        for bad in ([1], [{'text': 'x'}], 'x'):
            assert call('PUT', f'/frontend/chats/{chat}/pending', {'entries': bad})[0] == 400
        assert call('PUT', '/frontend/chats/absent/pending', {'entries': []})[0] == 404

        # A subagent the terminal runs itself.
        child = call('POST', f'/chat/{chat}/subagents', {'task': 'check it', 'start': False})
        assert child[0] == 201 and call('GET', '/runs')[1]['runs'] == [], child
        child = child[1]['chat']
        ran = turn(child, {'history_revision': history(child)['history_revision']})
        assert ran[-1]['status'] == 'done' and history(child)['messages'][-1]['content'] == 'reply'

        # Opening a chat with an agent and mode, and what it may use.
        (state / 'agents' / 'helper.md').write_text('---\nname: helper\n---\nHelp.\n')
        status, opened = call('POST', f'/frontend/chats/{chat}/open', {'agent': 'helper', 'security_mode': 'sandbox'})
        assert status == 200 and opened['agent_found'] and opened['agent'] == 'helper', opened
        assert opened['security_mode'] == 'sandbox', opened
        assert call('POST', f'/frontend/chats/{chat}/open', {'agent': 'absent'})[1]['agent_found'] is False
        assert call('POST', f'/frontend/chats/{chat}/open', {'security_mode': 'wild'})[0] == 400
        assert call('POST', '/frontend/chats/absent/open', {})[0] == 404
        choice = call('GET', f'/frontend/chats/{chat}/capabilities')[1]
        assert choice == {'skills': {'names': [], 'selected': None}, 'mcps': {'names': [], 'selected': None}}, choice

        # Models: the chat's own, then the default again; a new default is saved.
        assert call('GET', f'/frontend/models?chat={chat}') == (200, {'models': [], 'warnings': []})  # no provider set up
        url = f'http://127.0.0.1:{provider.server_port}/agent'
        other = {'provider': 'mock', 'url': url, 'model': 'other-model'}
        assert call('PUT', f'/frontend/chats/{chat}/model', other)[0] == 200
        assert call('GET', f'/frontend/chats/{chat}?agent=session')[1]['model'] == 'other-model'
        assert call('PUT', f'/frontend/chats/{chat}/model', {'provider': '', 'url': '', 'model': ''})[0] == 200
        assert call('GET', f'/frontend/chats/{chat}?agent=session')[1]['model'] == 'mock-model'
        for bad in ({}, {'provider': 'mock', 'url': url}, {**other, 'effort': 1}):
            assert call('PUT', f'/frontend/chats/{chat}/model', bad)[0] == 400, bad
        assert call('PUT', '/frontend/chats/absent/model', other)[0] == 404
        assert call('PUT', '/frontend/models/default', {**other, 'model': ''})[0] == 400
        saved = call('PUT', '/frontend/models/default', other)
        assert saved[0] == 200 and saved[1]['applies'] is True, saved
        assert 'other-model' in (state / 'agents' / 'default.md').read_text()
        print('PASS: attached terminal turns, steering, cancel, commands, events, pending input, recall, capabilities and models')
    finally:
        release.set()
        process.terminate()
        process.wait(timeout=10)
