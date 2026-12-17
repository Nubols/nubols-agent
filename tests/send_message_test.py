#!/usr/bin/env python3
"""send_message: off by default and offered with its setting. A session sends
another a message by its visible title ("EC Math" for the session EC_Math);
the target, idle, starts a turn with the message and the sender's name. An
unknown name fails with close matches instead of guessing."""
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.request
from pathlib import Path
from nubols_home import write_config

requests = []  # (tool names, messages) of each model request, in order


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass

    def send(self, event):
        self.wfile.write(('data: ' + json.dumps(event) + '\n\n').encode()); self.wfile.flush()

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            self.send({'type': 'text', 'content': 'EC Math' if 'math hello' in json.dumps(request) else 'Sender'})
        else:
            names = {tool.get('name') or tool.get('function', {}).get('name') for tool in request.get('tools', [])}
            messages = request['messages']
            requests.append((names, messages))
            last = messages[-1]
            text = json.dumps(last.get('content', ''))
            if last.get('role') == 'user' and 'please send' in text:
                self.send({'type': 'tool', 'name': 'send_message', 'args': {'session': 'EC Math', 'message': 'Hi from the sender'}})
            elif last.get('role') == 'user' and 'list project' in text:
                self.send({'type': 'tool', 'name': 'list_sessions', 'args': {}})
            elif last.get('role') == 'user' and 'list all' in text:
                self.send({'type': 'tool', 'name': 'list_sessions', 'args': {'all': True}})
            elif last.get('role') == 'user' and 'send renamed' in text:
                self.send({'type': 'tool', 'name': 'send_message', 'args': {'session': 'calculus notes', 'message': 'Renamed hello'}})
            elif last.get('role') == 'user' and 'try unknown' in text:
                self.send({'type': 'tool', 'name': 'send_message', 'args': {'session': 'Math', 'message': 'Anyone?'}})
            else:
                self.send({'type': 'text', 'content': 'ok'})
        self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-send-message-') as directory:
    root = Path(directory); state = root / 'state'; (state / 'agents').mkdir(parents=True)
    (state / 'agents' / 'messenger.md').write_text('---\ntools:\n  read_file: allow\n  send_message: allow\n---\nMessage.\n')
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False,
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='send-message-test', NUBOLS_HTTP_PORT=str(port))
    fixture = Path(__file__).parent / 'fixtures/claude_cli_fixture.py'
    cli = root / 'claude-fixture'
    cli.write_text('#!/bin/sh\nexec python3 "' + str(fixture.resolve()) + '" "$@"\n')
    cli.chmod(0o755)
    env.update(NUBOLS_CLAUDE_CODE=str(cli), CLAUDE_NOTICE_FIXTURE='1')
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None, method=None):
        body = None if data is None else json.dumps(data).encode()
        with urllib.request.urlopen(urllib.request.Request(
                f'http://127.0.0.1:{port}{path}', data=body, method=method,
                headers={'Authorization': 'Bearer send-message-test', 'Content-Type': 'application/json'}), timeout=30) as response:
            return json.loads(response.read() or b'null') if 'json' in response.headers.get('Content-Type', '') else response.read()

    def wait_for(what, check, timeout=15):
        deadline = time.time() + timeout
        while time.time() < deadline:
            found = check()
            if found:
                return found
            time.sleep(0.05)
        raise AssertionError(what)

    def send(chat, message, agent=None):
        before = len(requests)
        request(f'/chat/{chat}', {'message': message, **({'agent': agent} if agent else {})})
        wait_for(f'no model request for {chat}', lambda: len(requests) > before)
        return requests[before]

    def requests_mentioning(text):
        return [messages for _, messages in requests if text in json.dumps(messages)]

    seen = []
    try:
        deadline = time.time() + 15
        while True:
            try:
                defaults = request('/configuration/defaults'); break
            except OSError:
                assert time.time() < deadline, 'server did not start'
                time.sleep(0.1)
        assert defaults['send_message'] is False, ('send_message is off by default', defaults)

        tools, _ = send('Sender', 'hello')
        assert tools and not tools & {'send_message', 'list_sessions'}, ('a default chat is offered neither tool', sorted(tools))
        tools, _ = send('Messenger', 'hello', agent='messenger')
        assert {'send_message', 'list_sessions'} <= tools, ('an agent that lists send_message gets list_sessions too', sorted(tools))

        assert request('/configuration/defaults', {'send_message': True}, method='PATCH')['send_message'] is True
        send('EC_Math', 'math hello')
        tools, _ = send('Sender', 'please send')
        assert {'send_message', 'list_sessions'} <= tools, ('the setting offers both tools', sorted(tools))

        # The sender's tool result names the session it resolved from the title.
        wait_for('the sender saw its tool result', lambda: requests_mentioning('"session": "EC_Math"') or requests_mentioning('"session":"EC_Math"'))
        # The idle target starts a turn with the message and who sent it.
        delivered = wait_for('the target got the message', lambda: requests_mentioning('Message from session'))
        text = json.dumps(delivered[-1])
        assert 'Hi from the sender' in text and 'Sent by session \\"Sender\\"' in text, text[-600:]

        send('Sender', 'try unknown')
        failed = wait_for('the unknown name failed', lambda: requests_mentioning('did_you_mean'))
        assert 'EC_Math' in json.dumps(failed[-1]), json.dumps(failed[-1])[-600:]
        # A rename changes only the title: the session keeps its name, and the
        # new title still finds it.
        request('/chat/EC_Math/title', {'title': 'Calculus Notes'}, method='PUT')
        send('Sender', 'send renamed')
        wait_for('the renamed session got the message', lambda: [m for m in requests_mentioning('Renamed hello') if 'Message from session' in json.dumps(m)])
        # list_sessions: names, not titles; never the caller itself.
        for prompt in ('list project', 'list all'):
            send('Sender', prompt)
            listed = wait_for(f'{prompt} returned', lambda: [m for _, m in requests if any(
                x.get('role') == 'tool_result' and x.get('name') == 'list_sessions' and x not in seen for x in m)])
            result = [x for x in listed[-1] if x.get('role') == 'tool_result' and x.get('name') == 'list_sessions' and x not in seen][-1]
            seen.append(result)
            sessions = result['result']['sessions']
            assert {'id': 'EC_Math', 'title': 'Calculus Notes'} in sessions and all(x['id'] != 'Sender' for x in sessions), (prompt, result)
        # A notice arriving while Claude awaits a tool result belongs in that
        # result. Queueing it as a new user turn can strand its continuation.
        request('/chat/EC_Math/model', {'model': 'claude-agent/sonnet'}, method='PUT')
        request('/chat/EC_Math/security-mode', {'mode': 'full'}, method='PUT')
        pending = []
        def claude_turn():
            try:
                pending.append(request('/chat/EC_Math', {'message': 'NOTICE_TEST', 'model': 'claude-agent/sonnet', 'security_mode': 'full'}))
            except Exception as error:
                pending.append(error)
        thread = threading.Thread(target=claude_turn)
        thread.start()
        time.sleep(.5)
        send('Sender', 'please send')
        thread.join(15)
        assert not thread.is_alive(), 'Claude continuation stalled after a session notice'
        assert pending and not isinstance(pending[0], Exception), pending
        history = request('/chat/EC_Math')
        assert 'notice-ok' in json.dumps(history), json.dumps(history)[-800:]
        print('PASS: send_message is off by default, resolves a visible or renamed title, lists sessions by name, wakes the target, and lists close matches')
    finally:
        process.terminate()
        try:
            process.wait(10)
        except subprocess.TimeoutExpired:
            process.kill()
