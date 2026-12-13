#!/usr/bin/env python3
"""The TUI works on a server it did not start, with its own folders, as it
would from another machine."""
import fcntl, http.server, json, os, pty, re, select, socket, struct, subprocess, sys, tempfile, termios, threading, time, urllib.request
from pathlib import Path
from nubols_home import write_config

binary, client = (str(Path(value).resolve()) for value in sys.argv[1:3])
ANSI = re.compile(r'\x1b\[[0-?]*[ -/]*[@-~]')


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        title = 'You generate descriptive conversation titles.' in request.get('system', '')
        text = 'Remote title' if title else 'REPLY_' + request['messages'][-1]['content'].upper()
        self.wfile.write(f'data: {json.dumps({"type": "text", "content": text})}\n\ndata: [DONE]\n\n'.encode())


with tempfile.TemporaryDirectory(prefix='nubols-external-') as directory:
    root = Path(directory)
    state, project, elsewhere = root / 'server-state', root / 'server-project', root / 'client-home'
    for folder in (state, project, elsewhere):
        folder.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'security_mode': 'full',
                                                    'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    clean = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    server = subprocess.Popen([binary, '--serve', '--workspace', str(project), '--nubols-dir', str(state)],
                              env={**clean, 'HOME': directory, 'NUBOLS_HTTP_TOKEN': 'external', 'NUBOLS_HTTP_PORT': str(port)},
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    master, slave = pty.openpty()
    tui = None
    output = bytearray()
    begin = 0

    def text():
        return ANSI.sub('', output[begin:].decode(errors='replace'))

    def wait(done, seconds=15):
        deadline = time.monotonic() + seconds
        while not done():
            assert time.monotonic() < deadline, text()[-2000:]
            if select.select([master], [], [], .05)[0]:
                try:
                    output.extend(os.read(master, 65536))
                except OSError:
                    time.sleep(.05)

    def send(value):
        global begin
        begin = len(output)
        os.write(master, value.encode())

    def ready():
        return output.endswith(b'\x1b[8C')

    try:
        for _ in range(200):
            try:
                urllib.request.urlopen(f'http://127.0.0.1:{port}/health/ready', timeout=1).close()
                break
            except OSError:
                time.sleep(.05)
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 30, 120, 0, 0))
        tui = subprocess.Popen([client, '127.0.0.1', str(port), 'external'], stdin=slave, stdout=slave, stderr=slave,
                               env={**clean, 'HOME': str(elsewhere), 'TERM': 'xterm-256color'}, cwd=elsewhere, start_new_session=True)
        os.close(slave)
        wait(ready)
        send('hello\r')
        wait(lambda: 'REPLY_HELLO' in text() and ready())
        send('!pwd\r')
        wait(lambda: str(project) in text() and ready())
        send('/cwd\r')
        wait(lambda: str(state) in text() and ready())
        send('/exit\r')
        wait(lambda: tui.poll() is not None)
        assert tui.returncode == 0, text()
        assert server.poll() is None, 'the server outlives a TUI that did not start it'
        assert not any(elsewhere.iterdir()), list(elsewhere.rglob('*'))
        saved = ''.join(f.read_text() for f in (state / 'chats').glob('*.json'))
        assert 'hello' in saved and 'REPLY_HELLO' in saved, saved
        print('PASS: the TUI chats and runs commands on a server it did not start, and keeps nothing on its own side')
    finally:
        for process in (tui, server):
            if process and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        os.close(master)
