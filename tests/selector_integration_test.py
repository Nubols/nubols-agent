#!/usr/bin/env python3
"""Exercise every picker through a small real terminal, without provider access."""
import fcntl, os, pty, select, signal, struct, subprocess, sys, time, termios
binary = os.path.abspath(sys.argv[1])
for mode, cancel in [('single', False), ('live', False), ('multi', None), ('multi', True)]:
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 8, 40, 0, 0))
    process = subprocess.Popen([binary, mode], stdin=slave, stdout=slave, stderr=slave)
    os.close(slave)
    output = bytearray()
    def pump():
        while select.select([master], [], [], 0)[0]:
            try: output.extend(os.read(master, 65536))
            except OSError: break
    def wait(text):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            pump()
            if text in output.decode(errors='replace'): return
            time.sleep(.01)
        raise AssertionError((mode, text, output.decode(errors='replace')[-1000:]))
    try:
        wait('↓ 35 more')
        assert '…' in output.decode(), 'long rows truncate instead of wrapping'
        if mode == 'multi':
            assert '[ ]' in output.decode(), 'unchecked bracket marker'
            os.write(master, b' ')
            wait('[×]')
        os.write(master, b'\x1b[B' * 25)
        wait('↑ 22 more')
        assert '↓ 14 more' in output.decode(), 'all picker types share viewport accounting'
        if mode == 'live':
            for key, text in ((b's', 'Paused Option 25'), (b'x', 'Stopped Option 25')):
                begin = len(output)
                os.write(master,key); wait(text)
                frame = bytes(output[begin:])
                assert b'\x1b[?25h' not in frame and b'\x1b[?7h' not in frame, 'actions keep picker mounted'
                assert b'A\x1b[J' not in frame, 'actions paint before clearing unused tail'
                assert '↑ 22 more' in frame.decode(), 'actions preserve viewport'
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 4, 24, 0, 0))
        os.kill(process.pid, signal.SIGWINCH)
        wait('↑ 25 more')
        if mode == 'multi': os.write(master, b'\r')
        os.write(master, b'\x03' if cancel else b'\x1b' if cancel is None else b'\r')
        wait('RESULT:')
        process.wait(timeout=5); pump()
        text = output.decode(errors='replace')
        expected = 'RESULT:\r' if cancel else 'RESULT:0,25,' if mode == 'multi' else 'RESULT:25'
        assert expected in text, (expected, text[-500:])
        assert '\x1b[?7h' in text and '\x1b[?25h' in text, 'terminal wrap and cursor restore'
        assert process.returncode == 0
    finally:
        if process.poll() is None: process.kill(); process.wait()
        os.close(master)
for keys, expected in ((b' ' + b'\x1b[D'*30, 'RESULT:1:50000:100000'),
                       (b' ' + b'\x1b[C', 'RESULT:1:1050000:100000'),
                       (b' ' + b'\x1b[C'*30, 'RESULT:1:2500000:100000'),
                       (b' ' + b'\x1b[C'*100, 'RESULT:1:5000000:100000'),
                       (b'\x1b[C'*3 + b'\x1b[B' + b'\x1b[C'*60, 'RESULT:0:1000000:700000')):
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 8, 80, 0, 0))
    process = subprocess.Popen([binary, 'numeric'], stdin=slave, stdout=slave, stderr=slave)
    os.close(slave); output = bytearray()
    try:
        wait('100k tokens')
        assert b'1M tokens' not in output, 'unchecked numeric rows hide their value'
        assert b'\x1b[38;5;244m    100k tokens >' in output, 'checked but unhovered values use gray'
        begin = len(output)
        os.write(master, b'\x1b[B')
        wait('\x1b[97m    100k tokens >')
        assert b'\x1b[97m    100k tokens >' in output[begin:], 'hovered checked values use white'
        os.write(master, b'\x1b[A')
        deadline = time.monotonic() + 5
        while b'\x1b[38;5;244m    100k tokens >' not in output[begin:]:
            pump(); assert time.monotonic() < deadline; time.sleep(.01)
        assert b'OFF' not in output and b'ON' not in output, 'checkbox is the only enabled-state indicator'
        os.write(master, keys + b'\x1b')
        wait('RESULT:'); process.wait(timeout=5); pump()
        assert expected in output.decode(), (expected, output[-400:])
        if ':1050000:' in expected: assert '1,05M tokens' in output.decode()
        if ':2500000:' in expected: assert '2,5M tokens' in output.decode()
    finally:
        if process.poll() is None: process.kill(); process.wait()
        os.close(master)
# Searchable live pickers keep letters for the query and act with Ctrl keys.
master, slave = pty.openpty()
fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 12, 60, 0, 0))
process = subprocess.Popen([binary, 'search'], stdin=slave, stdout=slave, stderr=slave)
os.close(slave)
output = bytearray()
def pump():
    while select.select([master], [], [], 0)[0]:
        try: output.extend(os.read(master, 65536))
        except OSError: break
def wait(text, start=0):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        pump()
        if text in output[start:].decode(errors='replace'): return
        time.sleep(.01)
    raise AssertionError(('search', text, output.decode(errors='replace')[-1000:]))
try:
    wait('type to filter')
    begin = len(output); os.write(master, b'option 3')
    wait('(13/40)', begin)
    begin = len(output); os.write(master, b'xs')
    wait('(0/40)', begin); wait('No matches', begin)
    assert 'Paused' not in output[begin:].decode(errors='replace') and 'Stopped' not in output[begin:].decode(errors='replace')
    os.write(master, b'\x7f\x7f'); wait('(13/40)', begin)
    begin = len(output); os.write(master, b'\x1b[B\x13')
    wait('Paused Option 13', begin)
    begin = len(output); os.write(master, b'\x18')
    wait('Stopped Option 13', begin)
    begin = len(output); os.write(master, b'\x1b')
    wait('type to filter', begin)
    assert process.poll() is None, 'Esc clears the query before cancelling'
    os.write(master, b'stopped\r')
    wait('RESULT:')
    process.wait(timeout=5); pump()
    assert 'RESULT:13' in output.decode(errors='replace'), output.decode(errors='replace')[-300:]
finally:
    if process.poll() is None: process.kill(); process.wait()
    os.close(master)
print('PASS: shared single/live/checkbox picker overflow, resize, toggles and cancellation')
