#!/usr/bin/env python3
"""The composer's '> ' is light green in sandbox mode, light red in full mode
and unchanged in default mode."""
import fcntl, json, os, pty, select, struct, subprocess, sys, tempfile, termios, time
from pathlib import Path
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())


def prompt_bytes(mode):
    with tempfile.TemporaryDirectory(prefix='nubols-prompt-') as directory:
        state = Path(directory) / 'state'
        state.mkdir()
        write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock',
                                                        'url': 'http://127.0.0.1:1/agent'}))
        env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
        env.update(HOME=directory, TERM='xterm-256color', NUBOLS_MODELS_FETCH='0', NUBOLS_MODELS_PREFETCH='0')
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
        args = [binary, '--workspace', directory, '--nubols-dir', str(state)]
        if mode:
            args += ['--security', mode]
        process = subprocess.Popen(args, stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
        os.close(slave)
        output = bytearray()
        try:
            deadline = time.monotonic() + 15
            while b'> ' not in output and time.monotonic() < deadline:
                if select.select([master], [], [], 0.05)[0]:
                    output.extend(os.read(master, 65536))
            time.sleep(0.2)
            while select.select([master], [], [], 0.05)[0]:
                output.extend(os.read(master, 65536))
        finally:
            process.kill()
            process.wait()
            os.close(master)
        return bytes(output)


green, red = b'\x1b[38;5;120m> ', b'\x1b[38;5;210m> '
sandbox = prompt_bytes('sandbox')
assert b'\x1b[0K' + green in sandbox and red not in sandbox, sandbox[-400:]
full = prompt_bytes('full')
assert b'\x1b[0K' + red in full and green not in full, full[-400:]
default = prompt_bytes(None)
assert b'\x1b[0K> ' in default and green not in default and red not in default, default[-400:]
print('PASS: prompt marker shows the security mode')
