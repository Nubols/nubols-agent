#!/usr/bin/env python3
"""Compare two real TUIs at fixed points in a scripted, offline model turn."""
import argparse
import codecs
import difflib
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
import tempfile
import termios
import threading
import time

from nubols_home import write_config


class Model(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()

        def emit(text):
            event = json.dumps({'type': 'text', 'content': text})
            self.wfile.write(f'data: {event}\n\n'.encode())
            self.wfile.flush()

        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            emit('Screen comparison')
        else:
            assert request['messages'][-1]['content'] == 'Compare'
            emit('Hello **world** π')
            if not self.server.finish.wait(90):
                return
            emit('\n\n- item one\n- item two\n\nAll done.')
        self.wfile.write(b'data: [DONE]\n\n')


def capture(binary, args):
    with tempfile.TemporaryDirectory() as directory, http.server.ThreadingHTTPServer(('127.0.0.1', 0), Model) as server:
        server.finish = threading.Event()
        threading.Thread(target=server.serve_forever, daemon=True).start()
        state = Path(directory) / 'state'
        state.mkdir()
        write_config(state / 'config.json', json.dumps({
            'provider': 'mock', 'model': 'mock-model', 'model_registry_fetch': False,
            'url': f'http://127.0.0.1:{server.server_port}/agent'}))
        env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_') and k != 'NO_COLOR'}
        env.update(HOME=directory, TERM='xterm-256color', NUBOLS_MODELS_FETCH='0', NUBOLS_MODELS_PREFETCH='0')
        screen = subprocess.Popen([args.runtime, str(Path(__file__).with_name('tui_resize_screen.mjs')),
                                   str(Path(args.xterm).resolve())], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        master, slave = pty.openpty()

        def size(cols):
            fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 30, cols, 0, 0))

        size(100)
        proc = subprocess.Popen([str(Path(binary).resolve()), '--workspace', directory, '--nubols-dir', str(state)],
                                stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
        os.close(slave)
        decoder = codecs.getincrementaldecoder('utf-8')()
        frames = {}

        def update(**cmd):
            screen.stdin.write(json.dumps(cmd) + '\n')
            screen.stdin.flush()
            return json.loads(screen.stdout.readline())

        def checkpoint(name, expected, alternate=False):
            deadline = time.monotonic() + 10
            rows = []
            received = False
            while time.monotonic() < deadline:
                if select.select([master], [], [], .08)[0]:
                    data = os.read(master, 65536)
                    assert data, (name, proc.poll())
                    update(text=decoder.decode(data))
                    received = True
                    continue
                if not received:
                    continue
                frame = update(styles=True)
                rows = [r['text'] for r in frame['lines']]
                if all(any(s in row for row in rows) for s in expected) and frame['alternate'] == alternate:
                    # Only the tip's text rotates. Keep its position, prefix and colors.
                    for row in frame['lines']:
                        if row['text'].startswith('   Tip: '):
                            end = len(row['text'])
                            assert end > 8 and row['styles'][-1][0] == end
                            row['styles'][-1][0] = 9
                            row['text'] = '   Tip: …'
                    frames[name] = frame
                    return
            raise AssertionError((name, rows))

        def send(text):
            os.write(master, text.encode())

        try:
            checkpoint('prompt', ['>', 'Tip: '])
            assert any(row['text'] == 'local > ' for row in frames['prompt']['lines']), [row['text'] for row in frames['prompt']['lines']]
            send('/help\r')
            checkpoint('help', ['Commands:', '/exit'])
            send('Compare\r')
            checkpoint('stream', ['Hello world π'], True)
            send('Later\r')
            checkpoint('queue', ['  1 Later'], True)
            send('\x19')
            checkpoint('restore', ['local > Later'], True)
            send('\x15\x1b[200~draft\nsecond row\x1b[201~')
            checkpoint('draft', ['local > draft', 'second row'], True)
            for cols in (72, 112):
                update(cols=cols, rows=30)
                size(cols)
                os.kill(proc.pid, signal.SIGWINCH)
                checkpoint(f'resize {cols}', ['Hello world π', 'second row'], True)
            server.finish.set()
            checkpoint('finished', ['item two', 'All done.', 'second row'])
            send('\x15/exit\r')
            proc.wait(timeout=5)
            assert proc.returncode == 0
            return frames
        finally:
            server.finish.set()
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            os.close(master)
            screen.terminate()
            screen.wait()
            server.shutdown()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('reference')
    parser.add_argument('candidate')
    parser.add_argument('--runtime', default='node')
    parser.add_argument('--xterm', required=True)
    args = parser.parse_args()
    for binary in (args.reference, args.candidate):
        if not os.access(Path(binary).resolve(), os.X_OK):
            parser.error(f'Cannot run {binary}')
    before = capture(args.reference, args)
    after = capture(args.candidate, args)
    for name in before:
        if before[name] != after[name]:
            lines = [json.dumps(f[name], ensure_ascii=False, indent=2).splitlines() for f in (before, after)]
            diff = list(difflib.unified_diff(*lines, fromfile='reference', tofile='candidate'))
            raise AssertionError(name + '\n' + '\n'.join(diff[:60]))
        print('PASS:', name)


if __name__ == '__main__':
    main()
