#!/usr/bin/env python3
"""Real PTY: wheel reports, complete history, anchored reading and mouse cleanup."""
import codecs
import fcntl
import http.server
import json
import os
from pathlib import Path
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
from rapid_resize_test import Screen
from nubols_home import write_config

finish = threading.Event()
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        if 'generate short chat names' in request.get('system', ''):
            self.send_error(400); return
        user = next(m['content'] for m in reversed(request['messages']) if m['role'] == 'user')
        if user.startswith('ERROR_'):
            self.send_response(401); self.end_headers()
            self.wfile.write(b'Missing API key.'); return
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        finish.wait(10)
        self.wfile.write(b'data: {"type":"text","content":"POSITION_DONE"}\n\ndata: [DONE]\n\n')
        self.wfile.flush()

binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-position-') as directory:
    state = Path(directory) / 'state'
    (state / 'chats').mkdir(parents=True)
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    write_config(state / 'config.json', json.dumps({'provider': 'mock', 'model': 'mock-model',
        'url': f'http://127.0.0.1:{server.server_port}/agent'}))
    env = {k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, TERM='xterm-256color')
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 100, 0, 0))
    process = subprocess.Popen([binary, '--workspace', directory, '--nubols-dir', str(state)],
        stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
    os.close(slave)
    screen = Screen(100, 40)
    raw = bytearray()
    cursor_report = None
    queries_seen = 0
    decoder = codecs.getincrementaldecoder('utf-8')(errors='replace')
    def pump():
        global queries_seen
        while select.select([master], [], [], 0)[0]:
            try: chunk = os.read(master, 65536)
            except OSError: break
            raw.extend(chunk); screen.feed(decoder.decode(chunk))
            query_count = raw.count(b'\x1b[6n')
            if cursor_report is not None and query_count > queries_seen:
                # Model a terminal viewport whose origin differs from the
                # recorder (e.g. after resizing). Typing can race the report.
                os.write(master, b'carry-draft' + f'\x1b[{cursor_report};1R'.encode())
            queries_seen = query_count
    def wait(predicate, timeout=15):
        deadline = time.monotonic()+timeout
        while time.monotonic()<deadline:
            pump()
            if predicate(): return
            assert process.poll() is None, raw[-2000:]
            time.sleep(.01)
        raise AssertionError(screen.paragraphs()[-2000:])
    def send(data): os.write(master, data)
    try:
        wait(lambda: b'> ' in raw)
        for number in range(4):
            before = raw.count(b'\x1b[?1049l')
            send(f'ERROR_{number}\r'.encode())
            wait(lambda: raw.count(b'\x1b[?1049l') > before and screen.main is None)
            wait(lambda: screen.paragraphs().count('[error] HTTP 401: Missing API key.') == number + 1)
        send(b'/cwd\r')
        wait(lambda: directory in screen.paragraphs() and screen.main is None)
        send(b'POSITION_TEST')
        wait(lambda: 'local > POSITION_TEST' in screen.paragraphs())
        baseline = [''.join(row).rstrip() for row in screen.rows]
        user_row = baseline.index('local > POSITION_TEST')
        # Submitting removes the live header and puts the message on its row.
        assert 'Mock-Model' in baseline[user_row - 1]
        baseline.pop(user_row - 1)
        user_row -= 1
        send(b'\r')
        wait(lambda: screen.main is not None and 'Thinking' in screen.paragraphs())
        active = [''.join(row).rstrip() for row in screen.rows]
        assert active[:user_row + 1] == baseline[:user_row + 1], (baseline, active)
        assert active[user_row] == 'local > POSITION_TEST', 'submitted input follows transcript, with a blank row'
        assert active[39] == 'local >', 'composer stays at bottom independently of the transcript'
        error_lines = [line for line in raw.decode(errors='replace').split('\x1b[?1049h')[-1].split('\x1b[0m') if '[error]' in line]
        assert error_lines and all('\x1b[38;5;217m[error]' in line for line in error_lines), 'only the error label retains pastel red'
        finish.set()
        wait(lambda: screen.main is None and 'POSITION_DONE' in screen.paragraphs())
        completed = [''.join(row).rstrip() for row in screen.rows]
        assert completed[:user_row + 1] == baseline[:user_row + 1], 'returning to idle keeps previous rows'
        finish.clear()
        send(b'VIEWPORT_TEST')
        wait(lambda: 'local > VIEWPORT_TEST' in screen.paragraphs())
        baseline = [''.join(row).rstrip() for row in screen.rows]
        user_row = baseline.index('local > VIEWPORT_TEST')
        cursor_report = 18  # next answer row is 17; submitted user row is 16
        assert 'Mock-Model' in baseline[user_row - 1]
        expected = baseline[user_row - 17:user_row - 1] + [baseline[user_row]]
        send(b'\r')
        wait(lambda: screen.main is not None and 'Thinking' in screen.paragraphs()
             and 'local > carry-draft' in screen.paragraphs())
        active = [''.join(row).rstrip() for row in screen.rows]
        assert active[:17] == expected, 'cursor report preserves the native viewport origin'
        assert active[16] == 'local > VIEWPORT_TEST', 'submitted prompt keeps its visible row'
        assert active[39] == 'local > carry-draft', 'typing during cursor query is preserved'
        entry = raw.rfind(b'\x1b[?1049h')
        assert raw[entry-8:entry] == b'\x1b[?2026h', 'entry begins synchronized drawing before switching buffers'
        finish.set()
        wait(lambda: screen.main is None and 'local > carry-draft' in screen.paragraphs())
        assert raw.rstrip().endswith(b'\x1b[?2026l') or b'\x1b[?2026l' in raw[entry:], 'completed transition releases synchronized drawing'
        send(b'\x15/exit\r')
        wait(lambda: process.poll() is not None)
        assert process.returncode == 0
        print('PASS: repeated errors preserve exact rows across idle, thinking and completion')
    finally:
        finish.set()
        if process.poll() is None: process.kill(); process.wait(timeout=5)
        os.close(master); server.shutdown(); server.server_close()
