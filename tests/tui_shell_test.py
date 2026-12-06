#!/usr/bin/env python3
"""Offline shell color/TTY passthrough, interactive input and nested Nubols."""
import fcntl, json, os, pty, re, select, struct, subprocess, sys, tempfile, termios, time
from pathlib import Path
from nubols_home import write_config
binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-shell-') as temp:
    root = Path(temp)
    for state in (root/'state', root/'.nubols'):
        state.mkdir()
        write_config(state / 'config.json', json.dumps({'provider':'mock', 'model':'mock-model', 'url':'http://127.0.0.1:1'}))
    (root/'nubols').symlink_to(binary)
    env = {k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=temp, TERM='xterm-256color', NUBOLS_OPENCODE_GO_BASE_URL='http://127.0.0.1:1')
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 30, 100, 0, 0))
    process = subprocess.Popen([binary,'--workspace',temp,'--nubols-dir',str(root/'state')],
        stdin=slave,stdout=slave,stderr=slave,env=env,start_new_session=True)
    os.close(slave); raw = bytearray()
    def pump():
        while select.select([master],[],[],0)[0]:
            try:raw.extend(os.read(master,65536))
            except OSError:break
    def wait(predicate):
        deadline=time.monotonic()+15
        while time.monotonic()<deadline:
            pump()
            if predicate():return
            assert process.poll() is None, raw[-2000:]
            time.sleep(.01)
        raise AssertionError(raw[-3000:])
    def send(text):os.write(master,text.encode() if isinstance(text,str) else text)
    def command(text, expected):
        begin=len(raw);send(text+'\r')
        wait(lambda: expected in raw[begin:] and raw.endswith(b'\x1b[2C'))
        return bytes(raw[begin:])
    try:
        wait(lambda: b'Tip:' in raw and raw.endswith(b'\x1b[2C'))
        for binding in ('\x1b\r', '\x1b[13;2u', '\x1b[27;2;13~', '\x1b[13;2:1u'):
            begin=len(raw); send("!printf MODIFIED_ENTER_A" + binding + "printf MODIFIED_ENTER_B\r")
            wait(lambda: b'MODIFIED_ENTER_AMODIFIED_ENTER_B' in raw[begin:] and raw.endswith(b'\x1b[2C'))
        command('!printf KEY_RELEASE_\x1b[13;2:3uOK', b'KEY_RELEASE_OK')
        out=command("![ -t 0 ] && [ -t 1 ] && [ -t 2 ] && printf '\\033[31mAUTO_RED\\033[0m\\n'", b'\x1b[31mAUTO_RED')
        assert out.count(b'\x1b[31mAUTO_RED') == 1, 'terminal output is streamed once'
        begin=len(raw);send("!printf 'INPUT_READY: '; read -r value; printf 'READ:%s\\n' \"$value\"\r")
        wait(lambda:b'INPUT_READY: ' in raw[begin:] and not raw.endswith(b'\x1b[2C'))
        send('interactive value\r')
        wait(lambda:b'READ:interactive value' in raw[begin:] and raw.endswith(b'\x1b[2C'))
        tips=raw.count(b'Tip:');send('!./nubols\r')
        wait(lambda:raw.count(b'Tip:')>tips and raw.endswith(b'\x1b[2C'))
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 18, 70, 0, 0))
        time.sleep(.15)
        begin=len(raw);send('/exit\r')
        wait(lambda:b'\x1b[?1006l' in raw[begin:] and raw.endswith(b'\x1b[2C'))
        command('/cwd', temp.encode())
        # Wait for output from the child before testing Ctrl+C passthrough.
        # A fixed delay can expire before the child PTY is active on a busy CI
        # runner. Split the marker so echoed input cannot satisfy readiness.
        begin=len(raw);send("!printf '%s%s\\n' SHELL_ CANCEL_READY; sleep 30\r")
        wait(lambda:b'SHELL_CANCEL_READY' in raw[begin:])
        send(b'\x03')
        wait(lambda:b'\x1b[?1006l' in raw[begin:] and raw.endswith(b'\x1b[2C'))
        command('/cwd', temp.encode())
        send('/exit\r');process.wait(timeout=5)
        assert process.returncode==0
    finally:
        if process.poll() is None:process.terminate()
        try:process.wait(timeout=3)
        except subprocess.TimeoutExpired:process.kill();process.wait()
        os.close(master)
print('PASS: shell TTY/color passthrough, interactive input, nested ./nubols, resize, Ctrl+C and parent terminal restoration')
