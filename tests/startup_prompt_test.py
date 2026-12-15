#!/usr/bin/env python3
"""The initial composer renders without keyboard input or terminal replies."""
import fcntl
import json
import os
from pathlib import Path
import pty
import select
import struct
import subprocess
import sys
import tempfile
import termios
import time
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-startup-') as directory:
    state = Path(directory) / 'state'
    state.mkdir()
    write_config(state / 'config.json', json.dumps({
        'provider': 'mock', 'model': 'mock-model', 'url': 'http://127.0.0.1:1/agent'}))
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(('NUBOLS_', 'LINENOISE_'))}
    env.update(HOME=directory, TERM='xterm-256color')
    missing = str(Path(directory) / 'missing-hook-file')
    hooks = [{'event': 'file', 'path': missing, 'prompt': 'Missing file'},
             {'event': 'webhook', 'name': 'inactive', 'path': '/event', 'prompt': 'Webhook'}]
    (state / 'hooks.json').write_text(json.dumps({'hooks': hooks}))
    for columns in (100, 0):
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 24, columns, 0, 0))
        process = subprocess.Popen([binary, '--workspace', directory, '--nubols-dir', str(state)],
            stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
        os.close(slave)
        output = bytearray()
        def wait(predicate):
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                if select.select([master], [], [], .05)[0]:
                    output.extend(os.read(master, 65536))
                if predicate(): return
                assert process.poll() is None, output[-1000:]
            raise AssertionError(output[-1000:])
        try:
            # Do not answer terminal queries or send a key before this assertion.
            wait(lambda: b'\x1b[0K> ' in output)
            assert b'\x1b[6n' not in output
            header = '\x1b[38;5;244m · \x1b[38;5;244mMock-Model\x1b[38;5;244m · \x1b[38;5;244mMedium\x1b[0m'
            assert header.encode() in output, output[:1500]
            wait(lambda: b'cannot watch' in output and b'webhook hooks are inactive' in output)
            wait(lambda: output.endswith(b'\x1b[2C'))
            assert b'\x1b[0K> ' in output[output.rfind(b'cannot watch'):], 'startup diagnostics restore the composer'
            os.write(master, b'draft\x1b\rsecond')
            wait(lambda: b'second' in output)
            changed = str(Path(directory) / ('missing-after-draft-' + str(columns)))
            begin = len(output)
            (state / 'hooks.json').write_text(json.dumps({'hooks': hooks + [
                {'event': 'file', 'path': changed, 'prompt': 'Missing file'}]}))
            wait(lambda: changed.encode() in output[begin:])
            wait(lambda: b'draft\nsecond' in output[output.rfind(changed.encode()):].replace(b'\r', b''))
            # Ctrl-U deletes one line, then the newline before it: three clear 'draft\nsecond'.
            os.write(master, b'\x15\x15\x15')

            # Recover the real size and check that the first input is preserved.
            fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
            os.write(master, b'/exit\r')
            wait(lambda: b'Exiting...' in output)
            assert process.wait(timeout=5) == 0
        finally:
            if process.poll() is None:
                process.kill(); process.wait()
            os.close(master)
print('Startup prompt renders before input, including an initially unknown terminal size')
