#!/usr/bin/env python3
"""Sign in to ChatGPT and Claude Code from the terminal."""
import fcntl, json, os, pty, re, select, struct, subprocess, sys, tempfile, termios, time
from pathlib import Path
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())
ANSI = re.compile(r'\x1b\[[0-?]*[ -/]*[@-~]')

with tempfile.TemporaryDirectory(prefix='nubols-tui-sign-in-') as directory:
    root = Path(directory)
    state, programs = root / 'state', root / 'bin'
    state.mkdir()
    programs.mkdir()
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock'}))
    signed_in, opened = root / 'signed-in', root / 'opened'
    claude = programs / 'claude'
    claude.write_text(f'''#!/usr/bin/env python3
import json, sys
from pathlib import Path
mark = Path({str(signed_in)!r})
if sys.argv[1:] == ['auth', 'login']:
    if input('code? ') == 'good':
        mark.write_text('yes')
        sys.exit(0)
    sys.exit(4)
if sys.argv[1:] == ['auth', 'status', '--json']:
    print(json.dumps({{'loggedIn': mark.exists(), 'authMethod': 'claude.ai' if mark.exists() else 'none'}}))
    sys.exit(0 if mark.exists() else 1)
''')
    browser = programs / 'xdg-open'
    browser.write_text(f'#!/bin/sh\nprintf %s "$1" > {opened}\n')
    for program in (claude, browser):
        program.chmod(0o755)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('NUBOLS_', 'ANTHROPIC_', 'CLAUDE'))}
    env.update(HOME=directory, PATH=f'{programs}:{os.environ["PATH"]}', TERM='xterm-256color', NUBOLS_MODELS_PREFETCH='0')
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 30, 120, 0, 0))
    process = subprocess.Popen([binary, '--workspace', directory, '--nubols-dir', str(state)],
                               stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
    os.close(slave)
    output = bytearray()
    begin = 0

    def wait(done):
        deadline = time.monotonic() + 15
        while not done():
            assert time.monotonic() < deadline, output[begin:].decode(errors='replace')[-2000:]
            if select.select([master], [], [], .05)[0]:
                output.extend(os.read(master, 65536))

    def text():
        return ANSI.sub('', output[begin:].decode(errors='replace'))

    def send(value):
        global begin
        begin = len(output)
        os.write(master, value.encode())

    def ready():
        return output.endswith(b'\x1b[2C')

    try:
        wait(ready)
        send('/auth claude\r')
        wait(lambda: 'code? ' in text())
        send('bad\r')
        wait(lambda: 'Claude Code is not signed in. Run /auth claude to try again.' in text() and ready())
        send('/auth claude\r')
        wait(lambda: 'code? ' in text())
        send('good\r')
        wait(lambda: 'Claude Code connected. Use /models to choose a Claude model.' in text() and ready())
        send('/auth claude\r')
        wait(lambda: 'Claude Code is already connected.' in text() and 'Sign in again?' in text())
        send('\x1b')
        wait(lambda: 'Kept the current sign-in.' in text() and ready())

        send('/auth chatgpt\r')
        # The sign-in waits on its own screen; Esc cancels it.
        wait(lambda: 'Waiting for sign-in' in text() and 'Esc to cancel' in text())
        wait(opened.exists)
        wait(lambda: opened.read_text().startswith('https://auth.openai.com/'))
        send('\x1b')
        wait(lambda: 'ChatGPT sign-in cancelled.' in text() and ready())
        send('/exit\r')
        wait(lambda: process.poll() is not None or 'Exiting...' in text())
        process.wait(timeout=10)
        print('PASS: Claude Code signs in on this terminal; ChatGPT opens the browser and Esc cancels it')
    finally:
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        os.close(master)
