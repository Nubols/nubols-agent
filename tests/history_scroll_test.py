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
        self.rfile.read(int(self.headers['Content-Length']))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        try:
            for number in range(1000):
                self.event(f'LIVE_ROW_{number:03}\n')
                if finish.wait(.025): break
            self.event('FINISHED_SCROLL_TEST\n')
            self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError): pass
    def event(self, content):
        self.wfile.write(('data: '+json.dumps({'type': 'text', 'content': content})+'\n\n').encode())
        self.wfile.flush()

binary = str(Path(sys.argv[1]).resolve())
scroll_on_end = len(sys.argv)>2 and sys.argv[2]=='scroll'
with tempfile.TemporaryDirectory(prefix='nubols-wheel-') as directory:
    state = Path(directory) / 'state'
    (state / 'chats').mkdir(parents=True)
    messages = [{'role': 'user', 'content': 'u'*260 + '\nFULL_USER_SECOND_LINE'},
                {'role': 'assistant', 'content': 'OLD_HISTORY_START ' + 'z'*5000}]
    for number in range(20):
        messages += [{'role': 'user', 'content': f'OLD_USER_{number}'},
                     {'role': 'assistant', 'content': f'OLD_REPLY_{number}'}]
    history = state / 'chats/profile.json'; history.write_text(json.dumps(messages))
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    write_config(state / 'config.json', json.dumps({'scroll_chat_on_turn_end': scroll_on_end, 'provider': 'mock', 'model': 'mock-model',
        'url': f'http://127.0.0.1:{server.server_port}/agent'}))
    env = {k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, TERM='xterm-256color')
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 12, 80, 0, 0))
    location_path = state / 'chats/profile.session'
    location = json.loads(location_path.read_text()) if location_path.exists() else {}
    location.update(cwd=directory, project_root=directory, workspace_root=directory)
    location_path.write_text(json.dumps(location))
    process = subprocess.Popen([binary, '--continue', '--workspace', directory, '--nubols-dir', str(state)],
        stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
    os.close(slave)
    screen = Screen(80, 12)
    raw = bytearray()
    decoder = codecs.getincrementaldecoder('utf-8')(errors='replace')
    def pump():
        while select.select([master], [], [], 0)[0]:
            try: chunk = os.read(master, 65536)
            except OSError: break
            raw.extend(chunk); screen.feed(decoder.decode(chunk))
    def wait(predicate, timeout=15):
        deadline = time.monotonic()+timeout
        while time.monotonic()<deadline:
            pump()
            if predicate(): return
            assert process.poll() is None, raw[-2000:]
            time.sleep(.01)
        raise AssertionError(screen.paragraphs()[-2000:])
    def send(data): os.write(master, data)
    def at_top():
        # The whole burst of wheel-up reports applied: the first message,
        # under the blank top row, opens the view.
        return ''.join(screen.rows[1]).startswith('> uuu')
    def settled(interval=.05, timeout=15):
        # The screen once two reads `interval` apart agree: a frame the TUI
        # is still drawing never counts as the view.
        deadline = time.monotonic()+timeout
        pump(); last = screen.paragraphs()
        while time.monotonic()<deadline:
            time.sleep(interval); pump()
            current = screen.paragraphs()
            if current == last: return current
            last = current
        raise AssertionError(last[-2000:])
    try:
        wait(lambda: b'Ctrl+Q scope' in raw)
        send(b'\r')
        wait(lambda: b'> ' in raw)
        send(b'SCROLL_TEST\r')
        wait(lambda: 'LIVE_ROW_040' in screen.paragraphs())
        assert b'\x1b[?1000h\x1b[?1002h\x1b[?1006h' in raw
        send(b'draft-wheel')
        wait(lambda: 'local > draft-wheel' in screen.paragraphs())
        assert ''.join(screen.rows[11]).rstrip() == 'local > draft-wheel', 'typed composer stays on the bottom row'
        assert b'\x1b[38;5;153mdraft-wheel' in raw
        # SGR wheel up reaches the first conversation, including user text
        # beyond the ordinary 220-byte preview and assistant text beyond 4 KiB.
        send(b'\x1b[<64;15;4M'*100)
        wait(at_top)
        assert 'FULL_USER_SECOND_LINE' in screen.paragraphs()
        assert 'OLD_HISTORY_START' in screen.paragraphs()
        held = settled()
        size = len(raw)
        time.sleep(.3); pump()
        assert len(raw)>size, 'provider keeps streaming while reviewing history'
        assert screen.paragraphs() == held, 'incoming rows hold the reader position'
        # Click/release/motion and modifier-wheel reports are consumed, never
        # inserted into the draft. Fragmented reports are also accepted.
        send(b'\x1b[<0;5;5M\x1b[<0;5;5m\x1b[<32;6;5M')
        send(b'\x1b[<'); time.sleep(.01); send(b'68;15;4M')
        pump()
        assert 'local > draft-wheel' not in screen.paragraphs(), 'composer scrolls out of view with history'
        send(b'x')
        wait(lambda: '> draft-wheelx' in screen.paragraphs())
        send(b'\x7f')
        wait(lambda: 'local > draft-wheel' in screen.paragraphs())
        # Legacy X10 wheel-down returns to the stream. The same draft survives.
        send((b'\x1b[M' + bytes([97, 47, 36]))*100)
        wait(lambda: 'LIVE_ROW_' in screen.paragraphs() and 'FULL_USER_SECOND_LINE' not in screen.paragraphs())
        assert 'local > draft-wheel' in screen.paragraphs()
        # One notch scrolls three rows without jumping through input history.
        # Wait for it to land (the composer leaves the bottom row) rather than
        # for a fixed time: under load the TUI may not have read it yet, and a
        # view taken before then still follows the stream.
        send(b'\x1b[<64;15;4M')
        wait(lambda: 'local > draft-wheel' not in screen.paragraphs())
        held = settled()
        time.sleep(.2); pump()
        assert screen.paragraphs() == held, 'one wheel notch anchors the viewport'
        send(b'\x1b[<65;15;4M'*100)
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 18, 43, 0, 0))
        screen.resize(43, 18); os.kill(process.pid, signal.SIGWINCH)
        wait(lambda: 'local > draft-wheel' in screen.paragraphs())
        send(b'\x1b[<64;15;4M'*100)
        wait(at_top)
        assert 'FULL_USER_SECOND_LINE' in screen.paragraphs()
        held = settled()
        finish.set()
        if not scroll_on_end:
            wait(lambda: 'FINISHED_SCROLL_TEST' in history.read_text())
            time.sleep(1); pump()
            assert screen.main is not None, 'completion preserves the live review view by default'
            assert screen.paragraphs() == held, 'completion holds the same visible history and draft'
            send(b'\x1b[<65;15;4M'*100)
        wait(lambda: b'\x1b[?1000l\x1b[?1006l' in raw and screen.main is None)
        wait(lambda: 'FINISHED_SCROLL_TEST' in screen.paragraphs())
        assert 'local > draft-wheel' in screen.paragraphs()
        send(b'\x15/exit\r')
        wait(lambda: process.poll() is not None)
        assert process.returncode == 0
        print('PASS: SGR/X10 wheel, full history, anchored streaming, drafts, resize and mouse cleanup')
    finally:
        finish.set()
        if process.poll() is None: process.kill(); process.wait(timeout=5)
        os.close(master); server.shutdown(); server.server_close()
