#!/usr/bin/env python3
"""Server mode: messages sent while a chat is busy and hooks that arrive for
it wait in one queue, in arrival order, visible on the chat's event stream;
the user can take back their own messages, never hooks, and steer with one:
the running turn takes it: the answer is cut, the turn goes on."""
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.request
from pathlib import Path
from nubols_home import write_config

block = threading.Event()
release = threading.Event()
asked = []  # what each turn was started by, in order


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            events = [{'type': 'text', 'content': 'Queue Test'}]
        else:
            last = request['messages'][-1]
            started_by = last.get('hook') or last.get('content', '')
            asked.append(started_by)
            if started_by == 'hold revision':
                block.set()
                release.wait(12)
            if started_by == 'slow turn':
                for _ in range(30):  # a long answer the steer cuts
                    time.sleep(0.1)
                    try:
                        self.wfile.write(('data: ' + json.dumps({'type': 'text', 'content': '.'}) + '\n\n').encode())
                        self.wfile.flush()
                    except OSError:
                        return
            events = [{'type': 'text', 'content': 'ok'}]
        for event in events:
            self.wfile.write(('data: ' + json.dumps(event) + '\n\n').encode())
        self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-queue-') as directory:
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
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='queue-test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None, method=None, timeout=10):
        body = None if data is None else json.dumps(data).encode()
        return urllib.request.urlopen(urllib.request.Request(
            f'http://127.0.0.1:{port}{path}', data=body, method=method,
            headers={'Authorization': 'Bearer queue-test', 'Content-Type': 'application/json'}), timeout=timeout)

    def wait(predicate, what, timeout=15):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if predicate():
                return
            time.sleep(0.05)
        raise AssertionError(what)

    try:
        for _ in range(200):
            try:
                with request('/health/ready'):
                    break
            except OSError:
                time.sleep(0.05)

        queues = []

        def watch_events():
            with request('/chat/default/events', timeout=60) as stream:
                for line in stream:
                    if line.startswith(b'data: {'):
                        event = json.loads(line[6:])
                        if event.get('type') == 'queue':
                            queues.append(event['items'])
        threading.Thread(target=watch_events, daemon=True).start()

        turn_events = []

        def slow_turn():
            with request('/chat/default', {'message': 'slow turn'}, timeout=60) as response:
                for line in response:
                    if line.startswith(b'data: {'):
                        turn_events.append(json.loads(line[6:]))
        turn = threading.Thread(target=slow_turn); turn.start()
        wait(lambda: 'slow turn' in asked, ('the slow turn starts', asked))

        # A read-only snapshot must be available while the active turn still
        # has the chat mutex. It must not start a second request or join the queue.
        with request('/chat/default/commands/inspect', {'message': '/context'}) as response:
            snapshot = json.load(response)
            assert snapshot['format'] == 'context' and snapshot['data']['messages'] > 0
            assert turn.is_alive() and asked == ['slow turn'], asked

        # Pending composer operations are synchronous even while this
        # provider holds the turn. No item joins the automatic work queue.
        with request('/chat/default/pending') as response:
            pending = json.load(response)
        with request('/chat/default/pending', {'revision': pending['revision'], 'action': 'append', 'message': 'draft'}) as response:
            pending = json.load(response)
        with request('/chat/default/pending', {'revision': pending['revision'], 'action': 'restore'}) as response:
            assert json.load(response)['message'] == 'draft'
        assert turn.is_alive() and asked == ['slow turn']

        def queue(text):
            with request('/chat/default/queue', {'message': text}) as response:
                return json.load(response)['id']
        first = queue('queued one')
        wait(lambda: queues and len(queues[-1]) == 1, 'a message sent while busy is queued')
        with request('/webhook/ping', {'x': 1}):
            pass
        wait(lambda: queues and len(queues[-1]) == 2, 'a hook joins the same queue')
        second = queue('queued two')
        wait(lambda: queues and len(queues[-1]) == 3, 'the second message queues after the hook')
        items = queues[-1]
        assert [(item['kind'], item['label']) for item in items] == [
            ('message', 'queued one'), ('hook', 'ping'), ('message', 'queued two')], items
        assert items[1]['source'].startswith('webhook') and items[0]['source'] == '', items
        with request('/chat/default/queue') as response:
            assert json.load(response)['items'] == items, 'the queue can be read on connect'

        # Hooks cannot be taken back; the user's own messages can.
        hook_id = items[1]['id']
        try:
            request(f'/chat/default/queue/{hook_id}', method='DELETE')
            raise AssertionError('a hook was removed')
        except urllib.error.HTTPError as error:
            assert error.code == 404
        with request(f'/chat/default/queue/{first}', method='DELETE'):
            pass
        wait(lambda: [item['label'] for item in queues[-1]] == ['ping', 'queued two'], 'take back a queued message')

        # Steering hands the message to the running turn: nothing is stopped,
        # the turn continues with it, and the hook still waits its turn.
        with request(f'/chat/default/queue/{second}/steer', {}):
            pass
        wait(lambda: len(asked) >= 3, 'the steered message and the hook run', timeout=20)
        turn.join(10)
        assert asked[0] == 'slow turn' and asked[2] == 'ping', asked
        assert asked[1].startswith('<system-reminder>') and asked[1].endswith('queued two'), asked
        assert 'nothing was stopped' in asked[1] and 'queued one' not in ''.join(asked), asked
        types = [event.get('type') for event in turn_events]
        assert 'steered' in types and not any(e.get('status') == 'stopped' for e in turn_events), types
        steered = next(e for e in turn_events if e.get('type') == 'steered')['message']
        assert steered['content'] == 'queued two' and steered['steered'] is True, steered
        with request('/chat/default') as response:
            saved = json.load(response)
        saved = saved['messages'] if isinstance(saved, dict) else saved
        users = [m for m in saved if m.get('role') == 'user']
        assert [m['content'] for m in users] == ['slow turn', 'queued two'], users
        assert users[1].get('steered') is True and 'nothing was stopped' in users[1].get('harness', ''), users[1]
        wait(lambda: queues and queues[-1] == [], 'the queue empties')
        # Pass admission while another request owns the lease. Once that
        # turn saves, the waiting command must fail before changing settings.
        with request('/chat/revision', {'message': 'seed'}) as response:
            response.read()

        def revision():
            with request('/chat/revision?view=transcript') as response:
                return json.load(response)['history_revision']

        def send_checked(message, expected, result):
            with request('/chat/revision', {'message': message, 'history_revision': expected}, timeout=20) as response:
                result.extend(json.loads(line[6:]) for line in response if line.startswith(b'data: {'))

        started, rejected = [], []
        owner = threading.Thread(target=send_checked, args=('hold revision', revision(), started))
        owner.start()
        assert block.wait(6)
        checkpoint = revision()
        contender = threading.Thread(target=send_checked, args=('/config hooks off', checkpoint, rejected))
        contender.start()

        def two_runs():
            with request('/runs') as response:
                return sum(r['chat'] == 'revision' for r in json.load(response)['runs']) == 2

        wait(two_runs, 'second send registered before the first turn finished', timeout=6)
        release.set()
        owner.join(8)
        contender.join(8)
        assert any(e['type'] == 'user_accepted' for e in started), started
        assert rejected[0]['type'] == 'error' and rejected[0]['error_code'] == 'history_conflict', rejected
        assert revision() != checkpoint
        with request('/chat/revision/commands/inspect', {'message': '/config'}) as response:
            assert json.load(response)['data']['hooks']
        with request('/chat/revision?view=transcript') as response:
            assert [m['content'] for m in json.load(response)['messages'] if m['role'] == 'user'] == ['seed', 'hold revision']
        print('PASS: checked sends revalidate under the lease before command execution')
        print('PASS: one queue for messages and hooks, arrival order, take back, steering joins the running turn')
    finally:
        release.set()
        process.terminate()
        process.wait(10)
        provider.shutdown()
