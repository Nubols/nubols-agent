#!/usr/bin/env python3
"""Real PTY: the agent opens a REPL terminal, the user takes it over with
/terminal, types into it, and Ctrl-Q returns to Nubols. Hooks and notices
for the open chat run as its turns: [hook] header, streaming, approvals."""
import re, fcntl, http.server, json, os, pty, select, struct, subprocess, sys, tempfile, termios, threading, time
from pathlib import Path
from nubols_home import write_config

REPL = "while printf 'calc> '; read line; do echo \"= $((line))\"; done"

asked = []  # what each turn was started by, in order


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        # The step's status line (a silent event) follows its tool results.
        history = [m for m in request['messages'] if m.get('event') != 'status']
        last = history[-1]
        # The turn's messages since the user's last one: a notice turn's event
        # stays in it however many messages a step saves (its text, its calls).
        history_after_user = max((i for i, m in enumerate(history) if m.get('role') == 'user'), default=-1) + 1
        user = next((m.get('content', '') for m in reversed(history) if m.get('role') == 'user'), '')
        if last.get('role') in ('user', 'event') and 'titles' not in request.get('system', ''):
            asked.append(last.get('hook') or last.get('content', '')[:40])
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            events = [{'type': 'text', 'content': 'Terminal Test'}]
        elif last.get('role') == 'event' and last.get('hook') == 'watch-trigger':
            events = [{'type': 'text', 'content': 'FILE_HOOK_OK\n'}]
        elif last.get('role') == 'event' or 'finished: exit' in str(last.get('content', '')):
            # The turn a finished background command starts behaves like any
            # turn: it streams, and its tool call asks for approval.
            events = [{'type': 'text', 'content': 'Checking the log.\n'},
                      {'type': 'tool', 'name': 'list_files', 'args': {'path': '.'}}]
        elif last.get('role') == 'tool_result' and any(m.get('role') == 'event' for m in history[history_after_user:]):
            events = [{'type': 'text', 'content': ''.join(f'NOTICE_LINE_{i}\n\n' for i in range(1, 8))}]
        elif user == 'steer bash' and last.get('role') == 'user':
            events = [{'type': 'tool', 'name': 'bash', 'args': {'cmd': 'sleep 4; echo LATE_DONE'}}]
        elif user.endswith('steer now') and last.get('role') == 'user':
            events = [{'type': 'text', 'content': 'STEER_TAKEN\n'}]
        elif user == 'slow turn' and last.get('role') == 'user':
            time.sleep(4)
            events = [{'type': 'text', 'content': 'SLOW_DONE\n'}]
        elif user == 'queued message' and last.get('role') == 'user':
            events = [{'type': 'text', 'content': 'QUEUED_OK\n'}]
        elif user == 'after hook':
            events = [{'type': 'text', 'content': 'AFTER_OK\n'}]
        elif last.get('role') == 'tool_result':
            events = [{'type': 'text', 'content': 'BG_STARTED\n' if user == 'run in background' else 'CALC_READY\n'}]
        elif user == 'run in background':
            events = [{'type': 'tool', 'name': 'bash', 'args': {'cmd': 'sleep 2; echo BG_DONE', 'background': True}}]
        else:
            events = [{'type': 'tool', 'name': 'terminal', 'args': {
                'action': 'start', 'name': 'calc', 'command': REPL, 'until': 'calc> $', 'notify': False}}]
        for event in events:
            self.wfile.write(('data: ' + json.dumps(event) + '\n\n').encode())
        self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()

binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-terminal-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock',
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    (state / 'agents').mkdir(exist_ok=True)
    (state / 'agents' / 'test.md').write_text('---\npermission:\n  terminal: allow\n  bash: allow\n  list_files: ask\nhooks:\n  - watch-trigger\n---\nUse tools.\n')
    # A regular hook that fires into the open chat when a file changes.
    trigger = root / 'trigger.txt'; trigger.write_text('0')
    (state / 'hooks.json').write_text(json.dumps({'hooks': [{'name': 'watch-trigger', 'event': 'file', 'path': str(trigger),
        'default': True, 'prompt': 'The file {{path}} changed. Look at it.'}]}))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, TERM='xterm-256color', NUBOLS_MODELS_FETCH='0')
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 30, 100, 0, 0))
    process = subprocess.Popen([binary, '--agent', 'test', '--workspace', directory, '--nubols-dir', str(state)],
        stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True, cwd=directory)
    os.close(slave)
    raw = bytearray()
    def pump():
        while select.select([master], [], [], 0)[0]:
            try: raw.extend(os.read(master, 65536))
            except OSError: break
    def wait(predicate, what):
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            pump()
            if predicate(): return
            assert process.poll() is None, (what, bytes(raw[-2000:]))
            time.sleep(.01)
        raise AssertionError((what, bytes(raw[-3000:])))
    def send(text): os.write(master, text.encode() if isinstance(text, str) else text)
    def plain(data):
        return re.sub(rb'\x1b\[[0-9;]*m', b'', data)
    idle = lambda: raw.endswith(b'\x1b[2C')
    try:
        wait(lambda: b'Tip:' in raw and idle(), 'startup')
        send('open a calculator\r')
        wait(lambda: b'CALC_READY' in raw and idle(), 'agent opened the terminal')

        begin = len(raw); send('/terminal\r')
        wait(lambda: b'calc' in raw[begin:] and b'running' in raw[begin:] and idle(), 'list shows the terminal')

        begin = len(raw); send('/terminal calc\r')
        wait(lambda: b'calc \xc2\xb7 Esc twice to return' in raw[begin:], 'takeover header')
        wait(lambda: b'calc> ' in raw[begin:], 'the terminal screen is replayed')
        send('6*7\r')
        wait(lambda: b'= 42' in raw[begin:], 'typing reaches the program')
        send(b'\x1b'); time.sleep(.04); send(b'\x1b')
        wait(lambda: idle() and raw.rfind(b'= 42') < len(raw), 'double Escape returns to Nubols')
        takeover = bytes(raw[begin:])
        assert takeover.find(b'\x1b[?1049h') < takeover.find(b'= 42') < takeover.rfind(b'\x1b[?1049l'), \
            'the takeover has its own screen, and returning restores the conversation'

        begin = len(raw); send('/terminal calc kill\r')
        wait(lambda: b"Stopped 'calc'" in raw[begin:] and idle(), 'kill stops it')
        begin = len(raw); send('/terminal\r')
        wait(lambda: b'exited' in raw[begin:] and idle(), 'the stopped terminal is listed as exited')

        begin = len(raw); send('/terminals mine new bash --norc --noprofile -i\r')
        wait(lambda: b'mine \xc2\xb7 Esc twice to return' in raw[begin:], 'new opens and takes over')
        send('echo MINE_$((1+1))\r')
        wait(lambda: b'MINE_2' in raw[begin:], 'the new terminal runs commands')
        # Wheel events must browse output, not inject shell-history arrows.
        send("for n in $(seq 1 90); do echo SCROLL_LINE_$n; done\r")
        wait(lambda: b'SCROLL_LINE_90' in raw[begin:], 'long terminal output arrives')
        scroll_begin = len(raw)
        send(b'\x1b[<64;5;5M')
        wait(lambda: b'scrollback' in raw[scroll_begin:], 'wheel up enters history')
        assert b'SCROLL_LINE_70' in raw[scroll_begin:] and b'SCROLL_LINE_90' not in raw[scroll_begin:], 'wheel shows older output rows'
        assert b'\x1b[?1000h' in raw[begin:] and b'\x1b[?1006h' in raw[begin:], 'SGR mouse reporting distinguishes wheel input'
        # Fragmented reports and repeated down events return to the live view.
        send(b'\x1b[<6'); time.sleep(.02); send(b'4;5;5M')
        send(b'\x1b[<65;5;5M' * 4)
        time.sleep(.15)
        check_begin = len(raw)
        send("printf 'WHEEL_%s\\n' \"$((7*6))\"\r")
        wait(lambda: b'WHEEL_42' in raw[check_begin:], 'typing restores the live view')
        assert b'5;5M' not in raw[check_begin:], 'mouse report fragments never reach the shell'
        # A real Up key still recalls the previous command exactly once.
        arrow_begin = len(raw)
        send(b'\x1b[A\r')
        wait(lambda: b'WHEEL_42' in raw[arrow_begin:], 'real arrows retain shell history behavior')
        send(b'\x1d')
        wait(idle, 'Ctrl-] still returns, from the new terminal')
        begin = len(raw); send('/terminal mine new\r')
        wait(lambda: b"'mine' is already running" in raw[begin:] and idle(), 'a running name is not reused')
        begin = len(raw); send('/terminals mine kill\r')
        wait(lambda: b"Stopped 'mine'" in raw[begin:] and idle(), 'kill stops the new terminal')

        begin = len(raw)
        send("/terminal escape new python3 -u -c 'import os,tty; tty.setraw(0); print(\"\\x1b[?1000h\\x1b[?1006hESC_PROBE_READY\",flush=True); [print(\"KEY_\"+os.read(0,1).hex(),flush=True) for _ in range(30)]'\r")
        wait(lambda: b'\x1b[?1000h\x1b[?1006hESC_PROBE_READY' in raw[begin:], 'raw-input probe starts')
        esc_begin = len(raw)
        send(b'\x1b')
        wait(lambda: b'KEY_1b' in raw[esc_begin:], 'a single Escape still reaches the program')
        mouse_begin = len(raw)
        send(b'\x1b[<64;5;5M')
        wait(lambda: b'KEY_3c' in raw[mouse_begin:], 'applications requesting mouse input still receive it')
        assert b'scrollback' not in raw[mouse_begin:], 'application mouse mode is preserved'
        send(b'\x11')
        wait(idle, 'Ctrl-Q remains a compatibility alias')
        begin = len(raw); send('/terminal escape kill\r')
        wait(lambda: b"Stopped 'escape'" in raw[begin:] and idle(), 'probe cleanup')

        begin = len(raw); send('/terminals\r')
        wait(lambda: b'calc' in raw[begin:] and b'Take one over' in raw[begin:] and idle(), '/terminals lists too')

        # A background command that finishes while the chat is idle starts a
        # turn: one notice line, then the reply in full, never a hook block.
        begin = len(raw); send('run in background\r')
        wait(lambda: b'BG_STARTED' in raw[begin:] and idle(), 'background start')
        # Idle chat: the notice arrives like a message, as a [hook] with its
        # input in gray, and the turn streams and asks for approval here.
        wait(lambda: b'Checking the log.' in raw[begin:], 'the hook turn streams')
        shown = bytes(raw[begin:])
        assert b'[hook]' in shown and b"finished: exit 0" in shown, shown[-1500:]
        assert b'BG_DONE' in shown, 'the hook shows what it told the agent (the last lines)'
        header = shown.find(b"Terminal 'bash-1' finished")
        # The idle composer already left a blank row: the header takes the
        # composer's row instead of opening a second blank one.
        assert shown.rfind(b'\x1b[2K', 0, header) > shown.rfind(b'\r\n', 0, header), ('one blank row above the hook', shown[header - 120:header])
        wait(lambda: b'Allow ListFiles?' in raw[begin:] and raw.endswith(b'\x1b[J'), 'the hook turn asks for approval in the TUI')
        send('\r')
        wait(lambda: b'NOTICE_LINE_7' in raw[begin:] and idle(), 'the reply to the hook is shown in full')
        # A regular hook (here a file change) arrives the same way.
        begin = len(raw); trigger.write_text('1')
        wait(lambda: b'FILE_HOOK_OK' in raw[begin:] and idle(), 'a file hook runs as a turn in the open chat')
        shown = bytes(raw[begin:])
        assert b'[hook]' in shown and b'watch-trigger' in shown and b'changed. Look at it.' in shown, shown[-1500:]
        assert asked.count('watch-trigger') == 1, ('one file change runs the hook once', asked)
        # Mid-turn, a hook waits in the same queue as the user's messages, in
        # arrival order: the user's queued message first, then the hook.
        begin = len(raw); send('slow turn\r')
        time.sleep(1); send('queued message\r')
        time.sleep(0.5); trigger.write_text('2')
        wait(lambda: b'2 [hook] watch-trigger' in plain(raw[begin:]), 'the queue shows the waiting hook')
        wait(lambda: b'FILE_HOOK_OK' in raw[raw.find(b'SLOW_DONE', begin) if b'SLOW_DONE' in raw[begin:] else len(raw):]
             and idle(), 'queued message and hook run after the turn')
        tail = asked[asked.index('slow turn'):]
        assert tail == ['slow turn', 'queued message', 'watch-trigger'], ('arrival order, and one hook per file change', tail)
        begin = len(raw); send('after hook\r')
        wait(lambda: b'AFTER_OK' in raw[begin:] and idle(), 'the user can keep writing after a hook turn')

        # Steering while a command runs moves it to a background terminal; the
        # tool row stays above the steered message.
        begin = len(raw); send('steer bash\r')
        wait(lambda: b'Running' in raw[begin:], 'the command runs')
        send('steer now\r'); wait(lambda: b'1 steer now' in plain(raw[begin:]), 'the message queues')
        mark = len(raw); send(b'\x13')
        wait(lambda: b'STEER_TAKEN' in raw[mark:] and idle(), 'the turn takes the steered message')
        # Until it shows in the transcript the message keeps its queue row, so
        # the screen does not drop and rise again around it.
        first = plain(raw[mark:]).split(b'\x1b[?2026h')[1]
        assert b'Running in terminal' in first or b'sending: steer now' in first, ('the queue row is held', first[-600:])
        after = plain(raw[mark:])
        assert b"Running in terminal" in after, after[-2000:]
        echoed = re.search(rb'(?<!sending: )steer now', after).start()
        assert after.find(b"Running in terminal") < echoed < after.find(b'STEER_TAKEN'), \
            ('the tool row stays above the steered message', after[-2000:])

        begin = len(raw); send('/terminal nope\r')
        wait(lambda: b"No terminal named 'nope'" in raw[begin:] and idle(), 'unknown names are reported')
        send('/exit\r')
        process.wait(10)
        print('PASS: /terminal(s) lists, takes over, new, kill, double Escape (or compatibility keys) returns; wheel scrollback preserves real arrows; notices start normal replies')
    finally:
        if process.poll() is None:
            process.kill()
        provider.shutdown()
