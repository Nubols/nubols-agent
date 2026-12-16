#!/usr/bin/env python3
"""Exercise controlled live-screen rendering and final scrollback in a real PTY."""
import fcntl
import codecs
import http.server
import json
import os
from pathlib import Path
import pty
import re
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
from nubols_home import write_config

TEXT = 'RAPID_BEGIN ' + ' '.join(f'word{i:03}' for i in range(250)) + ' RAPID_END'


class Screen:
    def __init__(self, width, height=24):
        self.width, self.height, self.row, self.col = width, height, 0, 0
        self.rows, self.soft = [[' '] * width], [False]
        self.pending = ''
        self.main = None
        self.wrap = True

    def ensure(self):
        while len(self.rows) <= self.row:
            self.rows.append([' '] * self.width)
            self.soft.append(False)

    def feed(self, text):
        text = self.pending + text
        self.pending = ''
        trailing = re.search(r'\x1b(?:\[[0-?]*[ -/]*)?$', text)
        if trailing:
            self.pending, text = text[trailing.start():], text[:trailing.start()]
        for token in re.findall(r'\x1b\[[0-?]*[ -/]*[@-~]|\x1b.|[^\x1b]', text):
            self.ensure()
            if token.startswith('\x1b['):
                code, args = token[-1], token[2:-1]
                count = int(args or '1') if args.isdigit() or not args else 1
                if args == '?1049' and code == 'h':
                    self.main = (self.rows, self.soft, self.row, self.col)
                    self.rows, self.soft, self.row, self.col = [[' '] * self.width], [False], 0, 0
                elif args == '?1049' and code == 'l':
                    self.rows, self.soft, self.row, self.col = self.main
                    self.main = None
                elif args == '?7' and code in 'hl': self.wrap = code == 'h'
                elif code in 'Hf':
                    values = [int(x or '1') for x in args.split(';')]
                    self.row, self.col = values[0] - 1, (values[1] if len(values) > 1 else 1) - 1
                    # A real alternate screen has no rows below its bottom: a frame
                    # drawn for a taller terminal lands on its last row.
                    if self.main is not None: self.row = min(self.row, self.height - 1)
                elif code == 'A': self.row = max(0, self.row - count)
                elif code == 'B': self.row += count
                elif code == 'C': self.col = min(self.width - 1, self.col + count)
                elif code == 'D': self.col = max(0, self.col - count)
                elif code == 'G': self.col = min(self.width - 1, count - 1)
                elif code == 'K':
                    start, end = (0, self.width) if args == '2' else (0, self.col + 1) if args == '1' else (self.col, self.width)
                    self.rows[self.row][start:end] = [' '] * (end - start)
                    self.soft[self.row] = False
                elif code == 'J':
                    if args == '2':
                        self.rows = [[' '] * self.width for _ in self.rows]
                        self.soft = [False] * len(self.rows)
                        continue
                    self.rows[self.row][self.col:] = [' '] * (self.width - self.col)
                    self.soft[self.row] = False
                    del self.rows[self.row + 1:]
                    del self.soft[self.row + 1:]
                continue
            if token == '\r': self.col = 0
            elif token == '\n':
                self.soft[self.row] = False
                self.row += 1
            elif token == '\b': self.col = max(0, self.col - 1)
            elif ord(token) >= 32:
                if self.col >= self.width and not self.wrap: self.col = self.width - 1
                if self.col >= self.width:
                    self.soft[self.row] = True
                    self.row += 1
                    self.col = 0
                    self.ensure()
                self.rows[self.row][self.col] = token
                self.col += 1

    def resize(self, width, height):
        if self.main is not None:
            alternate = (self.rows, self.soft, self.row, self.col)
            self.rows, self.soft, self.row, self.col = self.main
            self.main = None
            self.resize(width, height)
            self.main = (self.rows, self.soft, self.row, self.col)
            self.rows, self.soft, self.row, self.col = alternate
            self.height = height
            # Like a real terminal, the alternate screen keeps only the rows that
            # still fit; nothing below its new height survives a shrink.
            self.rows = [row[:width] + [' '] * max(0, width - len(row)) for row in self.rows[:height]]
            self.soft = self.soft[:height]
            self.row, self.col = min(self.row, height - 1), min(self.col, width - 1)
            return
        self.ensure()
        old_rows, old_soft, old_width = self.rows, self.soft, self.width
        rows, soft, cursor = [], [], None
        start = 0
        while start < len(old_rows):
            end = start
            while end < len(old_rows) - 1 and old_soft[end]: end += 1
            content = ''.join(''.join(old_rows[i]) for i in range(start, end))
            tail = ''.join(old_rows[end]).rstrip()
            if self.row == end: tail = tail.ljust(self.col)
            content += tail
            count = max(1, (len(content) + width - 1) // width)
            if start <= self.row <= end:
                offset = (self.row - start) * old_width + self.col
                r, c = divmod(offset, width)
                if r >= count: r, c = count - 1, width
                cursor = (len(rows) + r, c)
            for i in range(count):
                rows.append(list(content[i * width:(i + 1) * width].ljust(width)))
                soft.append(i + 1 < count)
            start = end + 1
        self.rows, self.soft, self.width, self.height = rows, soft, width, height
        self.row, self.col = cursor
        self.ensure()

    def paragraphs(self):
        text = ''
        for row, soft in zip(self.rows, self.soft):
            text += ''.join(row) if soft else ''.join(row).rstrip() + '\n'
        return text


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        for offset in range(0, len(TEXT), 19):
            self.wfile.write(('data: ' + json.dumps({'type': 'text', 'content': TEXT[offset:offset + 19]}) + '\n\n').encode())
            self.wfile.flush()
            time.sleep(.035)
        self.wfile.write(b'data: [DONE]\n\n')
        self.wfile.flush()


def main():
    binary = str(Path(sys.argv[1]).resolve())
    record_path = Path(sys.argv[2]) if len(sys.argv) > 2 else None
    events = []
    with tempfile.TemporaryDirectory(prefix='nubols-rapid-resize-') as directory:
        root = Path(directory)
        state = root / 'state'
        (state / 'chats').mkdir(parents=True)
        history = state / 'chats/profile.json'
        history.write_text(json.dumps([{'role': 'user', 'content': 'seed'}, {'role': 'assistant', 'content': 'ack'}]))
        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        write_config(state / 'config.json', json.dumps({'provider': 'mock', 'model': 'mock-model',
            'url': f'http://127.0.0.1:{server.server_port}/agent'}))
        env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
        env.update(HOME=directory, TERM='xterm-256color')
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
        location_path = state / 'chats/profile.session'
        location = json.loads(location_path.read_text()) if location_path.exists() else {}
        location.update(cwd=directory, project_root=directory, workspace_root=directory)
        location_path.write_text(json.dumps(location))
        process = subprocess.Popen([binary, '--continue', '--workspace', directory, '--nubols-dir', str(state)],
            stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
        os.close(slave)
        screen = Screen(100)
        raw = bytearray()
        decoder = codecs.getincrementaldecoder('utf-8')(errors='replace')
        def pump():
            while select.select([master], [], [], 0)[0]:
                try: chunk = os.read(master, 65536)
                except OSError: break
                raw.extend(chunk)
                text = decoder.decode(chunk)
                events.append({'output': text})
                screen.feed(text)
        def wait(condition, timeout=20):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                pump()
                if condition(): return
                assert process.poll() is None, raw.decode(errors='replace')[-1000:]
                time.sleep(.01)
            raise AssertionError(screen.paragraphs()[-3000:])
        try:
            wait(lambda: b'Ctrl+Q scope' in raw)
            os.write(master, b'\r')
            wait(lambda: '> ' in raw.decode(errors='replace'))
            os.write(master, b'Rapid resize\r')
            wait(lambda: 'RAPID_BEGIN' in screen.paragraphs())
            # Abrupt wide/narrow changes at 12.5 Hz, including returning to the
            # same width after intervening changes; reflow belongs to the terminal.
            for i in range(65):
                pump()
                if i == 10: during_drag = bytes(raw)
                if i == 55:
                    assert bytes(raw) != during_drag, 'text keeps streaming during rapid resizing'
                width = (43, 137, 61, 100, 29, 113)[i % 6]
                height = (12, 35, 18, 24, 9, 30)[i % 6]
                screen.resize(width, height)
                events.append({'resize': [width, height]})
                fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', height, width, 0, 0))
                os.kill(process.pid, signal.SIGWINCH)
                time.sleep(.08)
                if i == 30:
                    os.write(master, b'\x1b[5~' * 20)
                    wait(lambda: '████' in screen.paragraphs(), timeout=3)
                    os.write(master, b'\x1b[6~' * 20)
                    wait(lambda: 'RAPID_BEGIN' not in screen.paragraphs(), timeout=3)
            wait(lambda: any(m.get('content') == TEXT for m in json.loads(history.read_text())))
            if record_path:
                deadline = time.monotonic() + 1.5
                while time.monotonic() < deadline: pump(); time.sleep(.01)
            else:
                wait(lambda: 'RAPID_END' in screen.paragraphs())
            wait(lambda: screen.main is None)
            actual = screen.paragraphs()
            if not record_path: assert actual.count(TEXT) == 1, actual[-3500:]
            saved = json.loads(history.read_text())
            assert any(m.get('content') == TEXT for m in saved), 'saved response is exact'
            os.write(master, b'/exit\r')
            wait(lambda: process.poll() is not None)
            assert process.returncode == 0
            actual = screen.paragraphs()
            if not record_path: assert actual.count(TEXT) == 1, actual[-3500:]
            if record_path:
                record_path.write_text(json.dumps({'text': TEXT, 'events': events}))
            print('PASS: 65 abrupt resizes at 12.5 Hz keep streaming and preserve ' +
                  ('the saved paragraph (display replay recorded)' if record_path else 'the displayed and saved paragraph exactly once'))
        finally:
            if process.poll() is None: process.kill(); process.wait(timeout=5)
            os.close(master)
            server.shutdown()
            server.server_close()


if __name__ == "__main__": main()
