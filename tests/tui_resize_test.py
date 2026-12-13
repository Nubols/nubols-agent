#!/usr/bin/env python3
"""PTY resize regression with xterm's real reflow implementation.

Usage: python3 tests/tui_resize_test.py ./nubols --runtime node --xterm /path/to/@xterm/headless/lib-headless/xterm-headless.js
The optional JS dependencies are needed only for this regression test.
"""
import argparse
import os, pty, subprocess, json, http.server, threading, tempfile, fcntl, termios, struct, select, time, signal
from pathlib import Path
from nubols_home import write_config
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('binary')
parser.add_argument('--simple', action='store_true', help='Exercise an empty composer without queued input')
parser.add_argument('--rows', type=int, default=30, help='Terminal height, including the composer')
parser.add_argument('--runtime', default='node', help='Node.js or Bun executable')
parser.add_argument('--xterm', required=True, help='Absolute path to the @xterm/headless entry point')
args = parser.parse_args()
parts = ['The recognition of animal suffering has strengthened this broader ethical perspective. Animals are not objects but sentient beings capable of pain, fear, pleasure, and social attachment. ', 'The way humans treat animals therefore raises serious moral questions, especially in industrial farming, scientific experimentation, entertainment, and habitat protection. ', 'Unicode π and 日本語 remain intact as the terminal changes width, with a user draft and queued message below the answer. ', 'The final paragraph ends without an extra hard line break.']
phase = threading.Semaphore(0)
started = threading.Event()

class Handler(http.server.BaseHTTPRequestHandler):

    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        if body['messages'][-1].get('content') != 'RESIZE':
            self.wfile.write(b'data: {"type":"text","content":"FOLLOW_UP_DONE"}\n\ndata: [DONE]\n\n')
            self.wfile.flush()
            return
        started.set()
        for part in parts:
            phase.acquire()
            self.wfile.write(('data: ' + json.dumps({'type': 'text', 'content': part}) + '\n\n').encode())
            self.wfile.flush()
        self.wfile.write(b'data: [DONE]\n\n')
        self.wfile.flush()
server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
screen = subprocess.Popen([args.runtime, str(Path(__file__).with_name('tui_resize_screen.mjs')), str(Path(args.xterm).resolve())], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

def update(**cmd):
    screen.stdin.write(json.dumps(cmd) + '\n')
    screen.stdin.flush()
    return json.loads(screen.stdout.readline())

def logical(snapshot):
    lines = []
    for row in snapshot['lines']:
        if row['wrapped'] and lines:
            lines[-1] += row['text']
        else:
            lines.append(row['text'])
    return lines
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    state = root / 'state'
    state.mkdir()
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'url': f'http://127.0.0.1:{server.server_port}/agent'}))
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', args.rows, 100, 0, 0))
    env = dict(os.environ, HOME=directory, TERM='xterm-256color')
    env = {k: v for k, v in env.items() if not k.startswith('NUBOLS_')}
    proc = subprocess.Popen([str(Path(args.binary).resolve()), '--workspace', directory, '--nubols-dir', str(state)], stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
    os.close(slave)
    snapshot = update(cols=100, rows=args.rows)

    def pump():
        global snapshot
        while select.select([master], [], [], 0)[0]:
            snapshot = update(text=os.read(master, 65536).decode(errors='replace'))

    def wait(predicate, timeout=10):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            pump()
            if predicate():
                return
            time.sleep(0.02)
        raise AssertionError(logical(snapshot))

    def resize(cols):
        global snapshot
        pump()
        snapshot = update(cols=cols, rows=args.rows)
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', args.rows, cols, 0, 0))
        os.kill(proc.pid, signal.SIGWINCH)
        time.sleep(0.12)
        pump()
    try:
        wait(lambda: any((row['text'] == 'local > ' or row['text'] == 'local >' for row in snapshot['lines'])))
        os.write(master, b'RESIZE\r')
        wait(started.is_set)
        phase.release()
        wait(lambda: parts[0] in '\n'.join(logical(snapshot)))
        if not args.simple:
            os.write(master, ('QUEUED\r\x1b[200~draft-' + 'x' * 55 + '\nsecond draft π日本語\x1b[201~').encode())
            time.sleep(0.15)
            pump()
        received = parts[0]
        for cols, part in zip([187, 137, 31], parts[1:]):
            resize(cols)
            phase.release()
            received += part
            wait(lambda: received in '\n'.join(logical(snapshot)))
            assert '\n'.join(logical(snapshot)).count(parts[0][:60]) == 1, logical(snapshot)
        resize(160)
        if not args.simple:
            wait(lambda: 'FOLLOW_UP_DONE' in '\n'.join(logical(snapshot)))
        assert ''.join(parts) in logical(snapshot), logical(snapshot)
        if not args.simple:
            assert any(('draft-' in line for line in logical(snapshot))), logical(snapshot)
        print('PASS: xterm resize retains one logical paragraph without duplicate openings; Unicode and composer preserved')
    finally:
        proc.kill()
        proc.wait()
        os.close(master)
        screen.terminate()
        server.shutdown()
