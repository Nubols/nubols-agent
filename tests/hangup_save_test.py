#!/usr/bin/env python3
"""Closing the terminal mid-reply keeps the streamed text and exits cleanly.
A SIGKILL skips cleanup, but the reply is saved while it streams, so only the
last few seconds of text can be lost."""
import fcntl, http.server, json, os, pty, select, socket, struct, subprocess, sys, tempfile, termios, threading, time
from pathlib import Path
from nubols_home import write_config

streaming = threading.Event()


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            self.wfile.write(b'data: {"type":"text","content":"Hangup"}\n\ndata: [DONE]\n\n')
            return
        try:
            self.wfile.write(b'data: {"type":"text","content":"PARTIAL_BEFORE_HANGUP "}\n\n')
            self.wfile.flush()
            time.sleep(3.5)  # Past the draft interval, so the next chunk is saved too.
            self.wfile.write(b'data: {"type":"text","content":"SECOND_CHUNK "}\n\n')
            self.wfile.flush()
            streaming.set()
            time.sleep(20)  # The terminal closes while this reply is unfinished.
            self.wfile.write(b'data: {"type":"text","content":"NEVER_SENT"}\n\ndata: [DONE]\n\n')
        except OSError:
            pass


binary = str(Path(sys.argv[1]).resolve())


def run(kill):
    streaming.clear()
    with tempfile.TemporaryDirectory(prefix='nubols-hangup-') as directory:
        root = Path(directory)
        state = root / 'state'
        state.mkdir()
        provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
        threading.Thread(target=provider.serve_forever, daemon=True).start()
        with socket.socket() as available:
            available.bind(('127.0.0.1', 0))
            port = available.getsockname()[1]
        write_config(state / 'config.json', json.dumps({'port': port, 'model': 'mock-model', 'provider': 'mock',
                                                        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
        env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
        env.update(HOME=directory, TERM='xterm-256color')
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
        # A new session makes the pty our controlling terminal, so closing it sends
        # SIGHUP exactly as closing a terminal window does.
        process = subprocess.Popen([binary, '--workspace', directory, '--nubols-dir', str(state)],
                                   stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
        os.close(slave)
        output = bytearray()

        def pump(timeout=0.05):
            while select.select([master], [], [], timeout)[0]:
                try:
                    output.extend(os.read(master, 65536))
                except OSError:
                    return

        try:
            deadline = time.monotonic() + 15
            while b'> ' not in output:
                assert time.monotonic() < deadline, output.decode(errors='replace')[-800:]
                pump()
            os.write(master, b'HANGUP_PROMPT\r')
            deadline = time.monotonic() + 15
            while not (streaming.is_set() and b'SECOND_CHUNK' in output):
                assert time.monotonic() < deadline, output.decode(errors='replace')[-800:]
                pump()
            if kill:
                time.sleep(1)  # The draft is written just after the text is shown.
                process.kill()
            os.close(master)
            master = -1
            process.wait(timeout=10)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            if master >= 0:
                os.close(master)
            provider.shutdown()
        saved = [json.loads(path.read_text()) for path in (state / 'chats').glob('*.json')]
        replies = [message for history in saved for message in history if message.get('role') == 'assistant']
        assert any(m.get('content') == 'HANGUP_PROMPT' for history in saved for m in history), saved
        partial = [m for m in replies if m.get('content', '').startswith('PARTIAL_BEFORE_HANGUP') and m.get('stopped')]
        assert len(partial) == 1 and 'SECOND_CHUNK' in partial[0]['content'], saved
        assert 'NEVER_SENT' not in json.dumps(saved), saved


run(kill=False)
run(kill=True)
print('PASS: terminal hangup and SIGKILL both keep the streamed reply')
