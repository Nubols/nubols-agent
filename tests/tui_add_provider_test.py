#!/usr/bin/env python3
"""/auth add in the terminal: pick a type, fill the prompts, test, save, edit, remove."""
import fcntl, http.server, json, os, pty, re, select, struct, subprocess, sys, termios, threading, time
from pathlib import Path
from nubols_home import temporary_home, write_config


class Server(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def answer(self, status, body):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        self.answer(200, {'data': [{'id': 'local-one'}, {'id': 'local-two'}]})

    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        if self.headers.get('Authorization') != 'Bearer right':
            return self.answer(401, {'error': {'message': 'wrong key'}})
        self.answer(200, {'choices': [{'message': {'content': 'OK'}}]})


server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Server)
threading.Thread(target=server.serve_forever, daemon=True).start()
binary = str(Path(sys.argv[1]).resolve())
ANSI = re.compile(r'\x1b\[[0-?]*[ -/]*[@-~]')

with temporary_home('nubols-tui-provider-') as directory:
    state = Path(directory) / 'state'
    state.mkdir()
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock'}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, TERM='xterm-256color', NUBOLS_MODELS_PREFETCH='0', NUBOLS_MODELS_FETCH='0')
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 120, 0, 0))
    process = subprocess.Popen([binary, '--workspace', directory, '--nubols-dir', str(state)],
                               stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
    os.close(slave)
    output, begin = bytearray(), 0

    def text():
        return ANSI.sub('', output[begin:].decode(errors='replace'))

    def wait(*words):
        deadline = time.monotonic() + 15
        while not all(word in text() for word in words):
            assert time.monotonic() < deadline, (words, text()[-2500:])
            if select.select([master], [], [], .05)[0]:
                output.extend(os.read(master, 65536))

    def send(value, *words):
        global begin
        begin = len(output)
        os.write(master, value.encode())
        wait(*words)

    def saved():
        return json.loads((state / 'providers.json').read_text())['providers']

    try:
        deadline = time.monotonic() + 15
        while not output.endswith(b'\x1b[2C'):
            assert time.monotonic() < deadline, text()
            if select.select([master], [], [], .05)[0]:
                output.extend(os.read(master, 65536))
        send('/auth add\r', 'Add provider', 'Local or custom server', 'Azure OpenAI', 'Amazon Bedrock')
        send('\r', 'Name (Local or custom server): ')
        send('Lab\r', 'Address (http://localhost:1234/v1): ')
        send(f'127.0.0.1:{server.server_port}\r', 'API key (')
        send('wrong\r', 'API format', 'OpenAI Chat Completions')
        assert 'wrong' not in text(), 'the key is masked'
        send('\r', 'Models (')
        send('\r', 'Context size in tokens (')
        # The provider's own error, then back to the details with what was typed.
        send('\r', 'local-one did not answer. HTTP 401: wrong key', 'Change the details')
        assert not (state / 'providers.json').exists(), 'nothing is saved before it works'
        send('\r', 'Name (Lab): ')
        send('\r', f'Address (127.0.0.1:{server.server_port}): ')
        send('\r', 'Enter keeps the saved key')
        send('right\r', 'API format')
        send('\r', 'Models (')
        send('\r', 'Context size in tokens (')
        send('32768\r', 'saved · 2 models')
        assert saved()[0]['id'] == 'lab' and saved()[0]['context_window'] == 32768, saved()

        # The list shows it beside the sign-ins, with the row to add another.
        send('/auth\r', 'Lab', 'Added', '+ Add provider')
        send('\x1b', 'unchanged')
        send('/auth lab\r', 'Edit', 'Test connection', 'Remove')
        send('\x1b[B\r', 'local-one answered')
        send('/auth lab\r', 'Edit', 'Remove')
        send('\r', 'Name (Lab): ')
        send('Lab two\r', 'Address (http://127.0.0.1')
        send('\r', 'Enter keeps the saved key')
        send('\r', 'API format')
        send('\r', 'Models (')
        send('\r', 'Context size in tokens (32768): ')
        send('-\r', 'saved · 2 models')
        assert saved()[0]['name'] == 'Lab two' and 'context_window' not in saved()[0], saved()
        send('/auth lab\r', 'Edit', 'Remove')
        send('\x1b[B\x1b[B\r', 'Remove Lab two?')
        send('\x1b[B\r', 'removed')
        assert saved() == []
        print('PASS: a provider is added, corrected, tested, edited and removed from /auth')
    finally:
        process.kill()
        process.wait(timeout=5)
        os.close(master)
