#!/usr/bin/env python3
"""Local file hooks keep working in a TUI that has no HTTP listener."""
import fcntl
import http.server
import json
import os
from pathlib import Path
import pty
import select
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
from nubols_home import write_config


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        self.wfile.write(b'data: {"type":"text","content":"LOCAL_HOOK_OK"}\n\ndata: [DONE]\n\n')
        self.wfile.flush()


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-tui-http-mode-') as directory:
    root = Path(directory)
    state = root / 'state'
    (state / 'chats').mkdir(parents=True)
    watch = root / 'watch'
    watch.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    # Keep the configured runtime port occupied: TUI must neither need nor bind it.
    occupied = socket.socket()
    occupied.bind(('127.0.0.1', 0))
    occupied.listen()
    write_config(state / 'config.json', json.dumps({
        'port': occupied.getsockname()[1], 'provider': 'mock', 'model': 'mock-model',
        'http_allowed_origins': ['*'],
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    (state / 'chats/profile.json').write_text(json.dumps([
        {'role': 'user', 'content': 'seed'}, {'role': 'assistant', 'content': 'ack'}]))
    (state / 'hooks.json').write_text(json.dumps({'hooks': [
        {'event': 'file', 'path': str(watch), 'prompt': 'Local file changed'},
        {'event': 'webhook', 'name': 'inactive-webhook', 'path': '/event', 'prompt': 'Webhook'}]}))
    environment = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    environment.update(HOME=directory, TERM='xterm-256color')
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
    location_path = state / 'chats/profile.session'
    location = json.loads(location_path.read_text()) if location_path.exists() else {}
    location.update(cwd=directory, project_root=directory, workspace_root=directory)
    location_path.write_text(json.dumps(location))
    process = subprocess.Popen([binary, '--continue', '--workspace', directory, '--nubols-dir', str(state)],
        stdin=slave, stdout=slave, stderr=slave, env=environment, start_new_session=True)
    os.close(slave)
    output = bytearray()

    def wait_for(condition):
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            while select.select([master], [], [], 0)[0]:
                try:
                    output.extend(os.read(master, 65536))
                except OSError:
                    break
            if condition():
                return
            assert process.poll() is None, output.decode(errors='replace')
            time.sleep(.02)
        raise AssertionError(output.decode(errors='replace'))

    def watching():
        # The TUI's runtime, a child process, runs the hooks.
        children = Path(f'/proc/{process.pid}/task/{process.pid}/children').read_text().split()
        for path in (path for child in children for path in Path(f'/proc/{child}/fdinfo').glob('*')):
            try:
                if 'inotify wd:' in path.read_text():
                    return True
            except OSError:
                pass
        return False

    def hook_saved():
        try:
            history = json.loads((state / 'chats/profile.json').read_text())
            return any(m.get('role') == 'event' and m.get('source', '').startswith('file:') for m in history) and any(
                m.get('role') == 'assistant' and 'LOCAL_HOOK_OK' in m.get('content', '') for m in history)
        except (OSError, json.JSONDecodeError):
            return False

    try:
        wait_for(lambda: b'Ctrl+Q scope' in output)
        os.write(master, b'\r')
        wait_for(lambda: b'webhook hooks are inactive' in output and watching())
        assert b'[http]' not in output
        assert not (state / 'http-token').exists()
        (watch / 'change.txt').write_text('changed')
        wait_for(hook_saved)
        # The open chat runs it as its own turn, on this terminal's screen.
        wait_for(lambda: b'LOCAL_HOOK_OK' in output)
        os.write(master, b'/exit\r')
        wait_for(lambda: process.poll() is not None)
        assert process.returncode == 0
        print('PASS: TUI skips HTTP, credentials and invalid HTTP settings; local file hooks still execute')
    finally:
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        os.close(master)
        occupied.close()
        provider.shutdown()
        provider.server_close()
