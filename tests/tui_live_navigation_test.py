#!/usr/bin/env python3
"""Offline PTY regression: commands, background navigation, child approvals/steering/cancel."""
import fcntl
import re
import http.server
import json
import os
from pathlib import Path
import pty
import select
import struct
import subprocess
import sys
import termios
import tempfile
import threading
import time
from nubols_home import write_config

requests = []
waiting_reported = threading.Event()
parent_disconnected = threading.Event()
child_disconnected = threading.Event()
stop = threading.Event()

class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def event(self, value):
        self.wfile.write(('data: ' + json.dumps(value) + '\n\n').encode())
        self.wfile.flush()

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        requests.append(request)
        history = request['messages']
        user = next((m.get('content', '') for m in reversed(history) if m.get('role') == 'user'), '')
        results = [m for m in history if m.get('role') == 'tool_result']
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        stream = ''
        try:
            if user == 'PARENT_START' and not results:
                self.event({'type': 'tool', 'name': 'create_subagent', 'args': {
                    'name': 'viewer-child', 'task': 'CHILD_BUSY', 'start': True}})
            elif user == 'PARENT_START' and results[-1].get('name') == 'create_subagent':
                time.sleep(.2)
                self.event({'type': 'tool', 'name': 'list_subagents', 'args': {}})
            elif user == 'PARENT_START':
                result = next(m['result'] for m in reversed(results) if m.get('name') == 'list_subagents')
                if result['subagents'][0]['state'] == 'waiting_for_user_action':
                    waiting_reported.set()
                stream = 'parent'
                self.event({'type': 'text', 'content': 'PARENT_STREAMING\n'})
            elif 'Task:\nCHILD_BUSY' in user and not results:
                self.event({'type': 'tool', 'name': 'bash', 'args': {'cmd': "printf 'APPROVED_CHILD'"}})
            elif 'Task:\nCHILD_BUSY' in user:
                stream = 'child'
                self.event({'type': 'text', 'content': 'CHILD_STREAMING\n'})
            elif user.endswith('child steer'):
                self.event({'type': 'text', 'content': 'CHILD_STEERED\n'})
            else:
                self.event({'type': 'text', 'content': 'UNEXPECTED:' + user})
            if stream:
                deadline = time.monotonic() + 25
                while not stop.is_set() and time.monotonic() < deadline:
                    self.event({'type': 'text', 'content': '.'})
                    time.sleep(.04)
            self.wfile.write(b'data: [DONE]\n\n')
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            if stream == 'parent': parent_disconnected.set()
            if stream == 'child': child_disconnected.set()

server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
threading.Thread(target=server.serve_forever, daemon=True).start()
try:
    with tempfile.TemporaryDirectory(prefix='nubols-live-navigation-') as directory:
        root = Path(directory)
        state = root / 'state'
        (state / 'chats').mkdir(parents=True)
        (state / 'chats/parent.json').write_text('[]')
        (state / 'chats/parent.session').write_text(json.dumps({'cwd': directory, 'workspace_root': directory}))
        write_config(state / 'config.json', json.dumps({
            'provider': 'mock', 'model': 'mock-model', 'subagents_enabled': True,
            'url': f'http://127.0.0.1:{server.server_port}/agent'}))
        env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
        env.update(HOME=directory, TERM='xterm-256color', NUBOLS_OPENCODE_GO_BASE_URL='http://127.0.0.1:1')
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 30, 120, 0, 0))
        process = subprocess.Popen([str(Path(sys.argv[1]).resolve()), '--workspace', directory,
                                    '--nubols-dir', str(state)], stdin=slave, stdout=slave, stderr=slave, env=env)
        os.close(slave)
        output = bytearray()

        def pump():
            while select.select([master], [], [], 0)[0]:
                try: output.extend(os.read(master, 65536))
                except OSError: break

        def wait(predicate, timeout=10):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                pump()
                if predicate(): return
                assert process.poll() is None, output[-3000:]
                time.sleep(.01)
            raise AssertionError(output[-5000:])

        def send(text):
            os.write(master, text.encode() if isinstance(text, str) else text)

        def see(text):
            wait(lambda: text.encode() in output)

        try:
            see('> ')
            send('/chats parent\r')
            see('Ctrl+Q scope')
            send('\r')
            time.sleep(.1)
            send('PARENT_START\r')
            see('PARENT_STREAMING')
            wait(waiting_reported.is_set)
            send('/help\r')
            see('Commands:')
            see('[press any key to return]')
            send('x')
            send('/terminals\r')
            see('No terminals in this chat')
            send('x')
            send('/rename viewer-parent-renamed\r')
            see('Command deferred')
            send(b'\x13')  # Steering ignores queued slash commands.
            time.sleep(.15)
            assert not parent_disconnected.is_set(), 'a deferred command must not steer/cancel the run'
            send('/chats viewer-child\r')
            wait(lambda: b'sub viewer child' in output or b'sub-viewer-child' in output)
            send(b'\x1b[B\r')  # Family search shows parent first, then its child.
            see('Allow Bash?')
            send(b'\x1b')  # Leave approval pending while retaining the composer.
            see('Approval pending')
            mark = len(output)
            send('/chats viewer-child\r')
            wait(lambda: b'Ctrl+Q scope' in output[mark:])
            send(b'\x1b[B\r')
            # The approval picker focuses with its numbered options ("1 Yes").
            wait(lambda: re.search(rb'1 (?:\x1b\[[0-9;]*m)*Yes', output[mark:]))
            send('\r')
            see('CHILD_STREAMING')
            send('child steer\r')
            wait(lambda: re.search(rb'1 (?:\x1b\[[0-9;]*m)*child steer', output[mark:]))
            send(b'\x13')
            see('CHILD_STEERED')
            wait(child_disconnected.is_set)  # steering cuts the child's streaming answer
            assert not parent_disconnected.is_set(), 'steering the child must leave its parent running'
            send('/chats parent\r')
            time.sleep(.15)
            send('\r')
            time.sleep(.2)
            send(b'\x03')
            wait(parent_disconnected.is_set)
            wait(lambda: any(json.loads(path.read_text()).get('display_name') == 'viewer-parent-renamed'
                             for path in (state / 'chats').glob('*.session')))
            for request in requests:
                for message in request['messages']:
                    if message.get('role') == 'user':
                        assert not message.get('content', '').startswith(('/help', '/chats', '/rename')), 'commands entered model context'
            # Child completion can legitimately resume the parent after its
            # original stream was cancelled. Quiesce fixture streams for teardown
            # so /exit is not left waiting behind another 25-second mock response.
            stop.set()
            send('/exit\r')
            # Drain the PTY while shutdown finishes; a final redraw can otherwise
            # fill its output buffer and block the process this test is waiting on.
            wait(lambda: process.poll() is not None, timeout=5)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            os.close(master)
finally:
    stop.set()
    server.shutdown()
    server.server_close()
print('PASS: live commands, deferred commands, family navigation, child approval/steering, and per-chat cancellation')
