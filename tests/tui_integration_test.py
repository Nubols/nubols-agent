#!/usr/bin/env python3
"""Real PTY + offline provider: responsive input, approvals, streams and recovery."""
import fcntl
import http.server
import json
import os
from pathlib import Path
import pty
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from nubols_home import write_config

requests = []
started = threading.Event()
stop_started = threading.Event()
crash_ready = threading.Event()
stream_finish = threading.Event()
burst_done = threading.Event()
queue_view_started = threading.Event()
queue_view_finish = threading.Event()
steer_started = threading.Event()
steer_finish = threading.Event()
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            self.respond([{'type': 'text', 'content': 'Integration Test'}]); return
        requests.append(request)
        history = request['messages']
        user = next((m['content'] for m in reversed(history) if m.get('role') == 'user'), '')
        # The step's status line (a silent event) follows its tool results.
        result = [m for m in history if m.get('event') != 'status'][-1].get('role') == 'tool_result'
        if user == 'RETRY_RUN' and sum(r['messages'][-1].get('content') == 'RETRY_RUN' for r in requests) == 1:
            self.send_error(503, 'temporary failure'); return
        if user == 'FAIL_RUN':
            self.send_error(400, 'deliberate test failure'); return
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        try:
            if user == 'RETRY_RUN':
                time.sleep(1); self.event({'type': 'text', 'content': 'RETRY_DONE'})
            elif user == 'SHORT':
                time.sleep(.9)
                self.event({'type': 'text', 'content': 'Visible '}); stream_finish.wait(5)
                self.event({'type': 'text', 'content': 'answer without newline'})
            elif user == 'BURST':
                self.event({'type': 'text', 'content': 'Catch-up animation preserves π and catches up.'})
            elif user == 'WRAP':
                for text in ['a' * 95, 'π' * 10, ' END']:
                    self.event({'type': 'text', 'content': text}); time.sleep(.2)
            elif user == 'STEER_RUN':
                self.event({'type': 'text', 'content': 'First answer keeps going'})
                steer_started.set(); steer_finish.wait(15)
                self.event({'type': 'text', 'content': ' to the end\n'})
            elif user.startswith('<system-reminder>') and user.endswith('</system-reminder>\n\nSTEERED'):
                self.event({'type': 'text', 'content': 'STEER_DONE\n'})
            elif user == 'LIST_RUN' and not result:
                self.event({'type': 'tool', 'name': 'list_files', 'args': {'path': '.'}})
            elif user == 'LIST_RUN':
                self.event({'type': 'text', 'content': 'LIST_DONE\n'})
            elif user == 'LONG' and not result:
                self.event({'type': 'text', 'content': 'Working\n'})
                self.event({'type':'tool_start','name':'bash'})
                started.set(); time.sleep(1.5)
                self.event({'type': 'tool', 'name': 'bash', 'args': {'cmd': "printf 'LIVE_START\\n'; sleep .3; printf 'ROW1\\nROW2\\nROW3\\nROW4\\nROW5\\nROW6\\n'; sleep 1.2; python3 -c 'print(\"π\"*10001)'"}})
            elif user == 'LONG':
                self.event({'type': 'text', 'content': 'TURN_DONE\n'})
            elif user == 'QUEUE_VIEW':
                queue_view_started.set(); queue_view_finish.wait(15)
                self.event({'type': 'text', 'content': 'QUEUE_VIEW_DONE\n'})
            elif user.startswith('VIEW_'):
                self.event({'type': 'text', 'content': user.split('\n')[0] + '_DONE\n'})
            elif user == 'STOP_RUN':
                self.event({'type': 'text', 'content': 'STOP_STARTED\n'}); stop_started.set(); time.sleep(3)
                self.event({'type': 'text', 'content': 'should not complete'})
            elif user in ('DECLINE_RUN', 'CANCEL_APPROVAL') and not result:
                self.event({'type': 'tool', 'name': 'bash', 'args': {'cmd': 'printf forbidden > declined.txt'}})
            elif user == 'CRASH_RUN' and not result:
                self.event({'type': 'tool', 'name': 'edit_file', 'args': {'path': 'crash.txt', 'new_text': 'checkpoint survives'}})
            elif user == 'CRASH_RUN':
                crash_ready.set(); time.sleep(3)
                self.event({'type': 'text', 'content': 'CRASH_FINISHED\n'})
            else:
                text = {'STEERED': 'TURN_DONE', 'QUEUED': 'QUEUE_DONE'}.get(user, 'DONE:' + user)
                self.event({'type': 'text', 'content': text + '\n'})
            self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()
            if user == 'BURST': burst_done.set()
        except (BrokenPipeError, ConnectionResetError): pass
    def event(self, value):
        self.wfile.write(('data: ' + json.dumps(value) + '\n\n').encode()); self.wfile.flush()
    def respond(self, events):
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        for event in events: self.event(event)
        self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()

def until(predicate, pump, timeout=10):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        pump()
        if predicate(): return
        time.sleep(.01)
    raise AssertionError('timed out waiting for ' + str(predicate))

def terminal_lines(raw, columns=100, normal=False):
    """Replay cursor movement and erasure, rather than checking deleted bytes."""
    lines = [[' '] * columns]
    row = col = 0
    main = None
    wrap = True
    for token in re.findall(r'\x1b\[[0-?]*[ -/]*[@-~]|\x1b.|[^\x1b]', raw):
        if token.startswith('\x1b['):
            code = token[-1]; args = token[2:-1]
            if args == '?1049' and code == 'h':
                main = (lines, row, col)
                lines, row, col = [[' '] * columns], 0, 0
            elif args == '?1049' and code == 'l':
                lines, row, col = main
                main = None
            elif args == '?7' and code in 'hl': wrap = code == 'h'
            if args.startswith('?'): continue
            count = int(args or '1') if args.isdigit() or not args else 1
            if code in 'Hf':
                values = [int(x or '1') for x in args.split(';')]
                row, col = values[0] - 1, (values[1] if len(values) > 1 else 1) - 1
            elif code == 'J' and args == '2': lines = [[' '] * columns for _ in lines]
            elif code == 'J' and args in ('', '0'):
                # Erase from the cursor to the end of the screen.
                if row < len(lines): lines[row][col:] = [' '] * (columns - col)
                del lines[row + 1:]
            elif code == 'A': row = max(0, row - count)
            elif code == 'B': row += count
            elif code == 'C': col = min(columns - 1, col + count)
            elif code == 'D': col = max(0, col - count)
            elif code == 'G': col = min(columns - 1, count - 1)
            elif code == 'K':
                while len(lines) <= row: lines.append([' '] * columns)
                start, end = (0, columns) if args == '2' else (0, col + 1) if args == '1' else (col, columns)
                lines[row][start:end] = [' '] * (end - start)
        elif token == '\r': col = 0
        elif token == '\n': row += 1
        elif token == '\b': col = max(0, col - 1)
        elif token >= ' ' and not token.startswith('\x1b'):
            if col >= columns and not wrap: col = columns - 1
            if col >= columns: row += 1; col = 0
            while len(lines) <= row: lines.append([' '] * columns)
            lines[row][col] = token; col += 1
    if normal and main is not None: lines = main[0]
    return [''.join(line).rstrip() for line in lines]

binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-tui-') as directory:
    root = Path(directory); state = root / 'state'; state.mkdir()
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as available:
        available.bind(('127.0.0.1', 0)); port = available.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'port': port, 'http_bind': '0.0.0.0', 'http_allowed_origins': ['*'], 'model': 'mock-model', 'provider': 'mock',
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    (state / 'agents').mkdir(exist_ok=True)
    (state / 'agents' / 'test.md').write_text('---\npermission:\n  list_files: allow\n  bash: ask\n  edit_file: ask\n---\nUse tools carefully.\n')
    editor = root / 'editor.sh'; editor.write_text('#!/bin/sh\nprintf EDITED_DRAFT > "$1"\n'); editor.chmod(0o700)
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    # Full command logs are opt-in; this test covers retained logs.
    # This test runs long enough to reach the daily models.dev refresh; keep it offline.
    env.update(HOME=directory, TERM='xterm-256color', EDITOR=str(editor), NUBOLS_COMMAND_LOGS='1', NUBOLS_MODELS_FETCH='0')
    transcript = bytearray()
    master, slave = pty.openpty()
    fcntl.ioctl(slave, __import__('termios').TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
    process = subprocess.Popen([binary, '--agent', 'test', '--workspace', directory, '--nubols-dir', str(state)],
        stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
    os.close(slave)
    def pump():
        while select.select([master], [], [], 0)[0]:
            try: transcript.extend(os.read(master, 65536))
            except OSError: break
    def thread_count():
        try:
            return next(int(line.split()[1]) for line in Path(f'/proc/{process.pid}/status').read_text().splitlines()
                        if line.startswith('Threads:'))
        except (OSError, StopIteration): return None
    idle_threads = None
    idle_since = None
    idle_checked = None
    def idle():
        # Provider/turn threads can finish before the UI drains its animation.
        # Require a stable idle interval before sending an idle slash command.
        global idle_since, idle_checked
        now = time.monotonic()
        if idle_checked is None or now - idle_checked > .1:
            idle_since = None
        idle_checked = now
        if thread_count() != idle_threads:
            idle_since = None
            return False
        if idle_since is None:
            idle_since = now
        return now - idle_since >= .25
    def output(): return transcript.decode(errors='replace')
    def visible(text): return text in '\n'.join(terminal_lines(output()))
    def send(text): os.write(master, text.encode() if isinstance(text, str) else text)
    try:
        until(lambda: '> ' in output(), pump)
        # The launch-time /models prefetch finishes and its thread exits.
        deadline = time.monotonic() + 15
        while thread_count() != 2 and time.monotonic() < deadline:
            pump()
        idle_threads = thread_count()
        assert idle_threads == 2, 'TUI has no HTTP worker pool (main and hook worker only)'
        assert '[http]' not in output(), 'TUI does not announce an HTTP listener'
        with socket.socket() as available:
            available.bind(('127.0.0.1', port))
        assert not (state / 'http-token').exists(), 'TUI does not initialize HTTP credentials'
        no_terminal = subprocess.run([binary, '--workspace', directory, '--nubols-dir', str(state)],
                                     input=b'', capture_output=True, env=env, timeout=5)
        assert no_terminal.returncode == 2 and b'use --serve' in no_terminal.stderr, 'redirected stdin cannot enable HTTP implicitly'
        assert '\x1b[0K> ' in output(), 'idle composer uses the normal terminal prompt'
        assert '\x1b[38;5;244mTip: \x1b[97m' in output(), 'startup tip has a gray label and white text'
        assert 'During runs: Enter queues' not in output(), 'startup uses the rotating tip'
        send('SHORT\r')
        until(lambda: output().count('Thinking') >= 2, pump)
        thinking_lines = terminal_lines(output())
        assert 'Thinking' in thinking_lines[thinking_lines.index('> SHORT') + 1], 'thinking appears directly below the submitted prompt'
        assert thinking_lines[23] == '>', 'empty active composer stays on the bottom row'
        until(lambda: any(line == 'Visible' for line in terminal_lines(output())), pump)
        assert not idle(), 'partial tokens appear before the provider finishes'
        lines = terminal_lines(output())
        prompt_row = next(i for i in range(len(lines) - 1, -1, -1) if lines[i] == '>' or lines[i].startswith('> '))
        assert prompt_row == 23, 'active composer remains attached to the bottom during partial output'
        assert 'Mock-Model · Medium' in lines[prompt_row - 1], 'prompt header sits directly above the active composer'
        assert lines[prompt_row - 2] == '', 'one blank row above the prompt header'
        user_row = lines.index('> SHORT')
        assert lines[user_row + 1].startswith('Visible'), 'the streamed answer follows the user message directly'
        send('\x1b[200~kept-draft\nsecond-draft\x1b[201~')
        until(lambda: '> kept-draft' in terminal_lines(output()) and 'second-draft' in terminal_lines(output()), pump)
        assert '\x1b[38;5;153mkept-draft' in output(), 'active draft has the same light-blue color as user messages'
        draft_start = len(output())
        stream_finish.set()
        until(lambda: visible('Visible answer without newline'), pump)
        until(idle, pump)
        lines = terminal_lines(output())
        assert '> kept-draft' in lines and 'second-draft' in lines, 'multiline draft remains visible after completion'
        frame_output = output()[:draft_start]
        for frame in output()[draft_start:].split('\x1b[?2026l')[:-1]:
            frame_output += frame + '\x1b[?2026l'
            assert '> kept-draft' in terminal_lines(frame_output) and 'second-draft' in terminal_lines(frame_output), 'every completed redraw retains the composer'
        send(b'\x15\x15\x15')
        assert 'Visible answer without newline' in lines, 'composer must not erase a streamed answer'
        assert not any(line.startswith('  During runs:') for line in lines), 'help begins at the left margin'
        # Reflow a preceding line while editing below explicit newlines.
        # At 100 columns, the prompt plus 98 characters lands on the margin.
        for first_length in (97, 98, 99, 198):
            send('\x1b[200~' + 'x' * first_length + '\nsecond\nthird\x1b[201~')
            until(lambda: visible('third'), pump)
            edit_start = len(transcript)
            send('\x1b[D' * len('\nsecond\nthird') + 'z')
            until(lambda: 'z' in transcript[edit_start:].decode(errors='replace'), pump)
            draft_lines = terminal_lines(output())
            assert 'Visible answer without newline' in draft_lines, 'wrapped draft must preserve preceding response'
            assert 'second' in draft_lines and 'third' in draft_lines, 'wrapped draft keeps following logical lines'
            send(b'\x15\x0b')
            until(lambda: not visible('third'), pump)
        send('BURST\r'); until(burst_done.is_set, pump)
        until(lambda: any(line.startswith('Catch-up') for line in terminal_lines(output())), pump)
        burst = 'Catch-up animation preserves π and catches up.'
        assert not visible(burst), 'one provider chunk is revealed progressively after it arrives'
        assert not any('Thinking' in line for line in terminal_lines(output())[-2:]), 'available text is not hidden by the spinner'
        until(lambda: visible(burst), pump); until(idle, pump)
        lines = terminal_lines(output())
        assert lines[lines.index('> BURST') - 1] == '', ('sent input keeps the blank row above the user message', lines[lines.index('> BURST') - 3:lines.index('> BURST') + 2])
        send('WRAP\r')
        until(lambda: visible(' END'), pump); until(idle, pump)
        assert 'a' * 95 + 'π' * 10 + ' END' in ''.join(terminal_lines(output())), 'streaming preserves Unicode through terminal wrapping'
        send('STEER_RUN\r'); until(steer_started.is_set, pump)
        until(lambda: visible('First answer keeps going'), pump)
        send('STEERED\r'); until(lambda: visible('[Ctrl + S] to steer'), pump)
        lines = terminal_lines(output())
        queue_row = next(i for i, line in enumerate(lines) if '[Ctrl + S] to steer' in line)
        assert lines[queue_row - 1] == '', 'blank row sits above the entire queue pane'
        send('steering-draft')
        stopped = output().count('[Stopped')
        send(b'\x13')
        # The message shows at once, while the model is still typing.
        until(lambda: not visible('[Ctrl + S] to steer') and visible('> STEERED'), pump, timeout=2)
        until(lambda: visible('STEER_DONE') and visible('> steering-draft'), pump, timeout=8)
        steer_finish.set()
        assert output().count('[Stopped') == stopped, 'steering never stops the turn'
        steered = next(r for r in requests if r['messages'][-1].get('content', '').endswith('</system-reminder>\n\nSTEERED'))
        assert 'nothing was stopped' in steered['messages'][-1]['content'], 'steering frames user intent as a system reminder'
        assert any(m.get('role') == 'assistant' and m.get('content') == 'First answer keeps going'
                   for m in steered['messages']), 'the same turn continues after the cut answer, its text kept'
        assert terminal_lines(output()).count('> STEERED') == 1, 'the steered event does not echo the message twice'
        assert '\x1b[38;5;153mSTEERED' in output() and visible('> STEERED'), 'steered message echoes with user styling'
        assert visible('> steering-draft'), 'steering preserves unfinished typing'
        lines = terminal_lines(output())
        user_row = lines.index('> STEERED')
        assert lines[user_row - 1] == '' and lines[user_row + 1] == 'STEER_DONE', ('steered user spacing leaves the answer adjacent', lines[user_row - 4:user_row + 3])
        until(idle, pump); send(b'\x15')
        send('LONG\r'); until(started.is_set, pump)
        until(lambda: visible('[tool] Bash(') and visible('Thinking'), pump)
        send('QUEUED\r')
        until(lambda: visible('1 QUEUED'), pump)
        pending_files = list((state / 'pending').glob('*.json'))
        assert any('QUEUED' in json.loads(f.read_text()) for f in pending_files), 'queued input is durable during execution'
        assert not any(any(m.get('content') == 'QUEUED' for m in r['messages']) for r in requests), 'queue does not steer'
        # Typing while the tool arrives delays focus; Enter cannot approve it.
        time.sleep(1.6); send('\rapproval-draft'); pump()
        time.sleep(1); pump()
        assert 'Yes, and auto-accept for this turn' not in output(), 'approval waits for two seconds without typing'
        until(lambda: 'Yes, and auto-accept for this turn' in output(), pump)
        assert 'Directory:' in output(), 'approval explains working directory'
        approval_view = terminal_lines(output())
        assert next(i for i, line in enumerate(approval_view) if '[tool] Bash(' in line) < approval_view.index('Allow Bash?'), 'tool header anchors the approval block'
        assert sum(line.strip() == 'Allow Bash?' for line in terminal_lines(output())) == 1, 'approval title is printed once'
        assert 'Allow tool: Bash' not in output(), 'legacy approval title stays hidden'
        send(b'\x1b[B\x1b[B'); pump()
        until(lambda: '\x1b[38;5;117m3 ' in output(), pump)
        assert '\x1b[38;5;117mNo' in output(), 'selected approval number and label are blue'
        assert not visible('> approval-draft'), 'composer is hidden while the picker owns focus'
        assert 'Use /approve' not in output(), 'approval has no slash command tip'
        send(b'\x1b[<0;1;1M\x1b[<65;2;1M')
        time.sleep(.15); pump()
        assert visible('3 No'), 'in-flight mouse coordinates cannot approve a tool'
        send('2')
        until(lambda: visible('> approval-draft'), pump)
        assert "printf *" not in json.loads((state / 'config.json').read_text()).get('safe_commands', []), 'turn approval does not persist safe rules'
        send(b'\x15')
        until(lambda: 'Running ' in output() and visible('  LIVE_START'), pump)
        assert 'Awaiting permission' in output(), 'tool status distinguishes approval from execution'
        until(lambda: visible('  ROW6'), pump)
        assert not visible('  ROW1') and visible('  ROW3'), 'live Bash preview retains only the latest four rows'
        until(lambda: visible('Running 1s'), pump)
        assert 'TURN_DONE' not in output(), 'shell output streams before command completion'
        send('draft-π')
        until(lambda: visible('QUEUE_DONE'), pump); until(idle, pump)
        logs = list((state / 'logs').rglob('command-*'))
        assert any(f.stat().st_size > 20000 for f in logs), ('full command log is retained beyond the preview', [(f.stat().st_size, f.read_text(errors='replace')[-300:]) for f in logs])
        assert '\x1b[38;5;244m[Full log:' in output(), 'full log references use gray styling'
        final_view = terminal_lines(output(), normal=True)
        assert sum('[tool]' in line for line in final_view) == 1, 'live tool header is printed once'
        assert next(i for i, line in enumerate(final_view) if '[tool] Bash(' in line) < final_view.index('Allow Bash?'), 'completion preserves approval order'
        assert '\n'.join(terminal_lines(output(), normal=True)).count('  LIVE_START') == 1, 'streamed output is not repeated at completion'
        assert '\x1b[38;5;153mQUEUED' in output() and visible('> QUEUED'), 'queued messages echo with user styling'
        lines = terminal_lines(output())
        user_row = lines.index('> QUEUED')
        assert lines[user_row - 1] == '' and lines[user_row + 1] == 'QUEUE_DONE', 'queued user spacing leaves the answer adjacent'
        send('\r'); until(lambda: visible('DONE:draft-π'), pump)
        before = len(requests)
        send('\x1b[200~line one\nline two π\x1b[201~')
        time.sleep(.15); pump(); assert len(requests) == before, 'paste newlines do not submit'
        send('\r'); until(lambda: any(r['messages'][-1].get('content') == 'line one\nline two π' for r in requests), pump)
        until(lambda: visible('DONE:line one'), pump)
        send('\x07'); until(lambda: 'EDITED_DRAFT' in output(), pump)
        send('\r'); until(lambda: visible('DONE:EDITED_DRAFT'), pump)
        send('STOP_RUN\r'); until(stop_started.is_set, pump)
        send('/stop\r'); until(lambda: '[Stopped' in output(), pump); until(idle, pump)
        until(idle, pump)
        stopped_lines = terminal_lines(output())
        marker = max(i for i, line in enumerate(stopped_lines) if line == '[Stopped - partial response saved]')
        assert stopped_lines[marker - 1] == 'STOP_STARTED', 'stopped marker directly follows the partial response'
        send('AFTER_STOP\r'); until(lambda: visible('DONE:AFTER_STOP'), pump)
        stop_started.clear()
        send('STOP_RUN\r'); until(stop_started.is_set, pump)
        stopped = output().count('[Stopped')
        # The provider sends no more bytes for three seconds. Cancellation
        # must not wait for another chunk or curl's idle progress callback.
        cancelled_at = time.monotonic()
        send(b'\x03'); until(lambda: output().count('[Stopped') > stopped, pump)
        assert time.monotonic() - cancelled_at < .6, 'slow partial-save acknowledgement'
        until(idle, pump)
        stopped_lines = terminal_lines(output())
        marker = max(i for i, line in enumerate(stopped_lines) if line == '[Stopped - partial response saved]')
        assert stopped_lines[marker - 1] == 'STOP_STARTED', 'Ctrl+C commits no temporary prompt or blank before the marker'
        send('AFTER_CTRL_C\r'); until(lambda: visible('DONE:AFTER_CTRL_C'), pump)
        until(idle, pump)
        stop_started.clear()
        send('STOP_RUN\r'); until(stop_started.is_set, pump)
        send('AFTER_QUEUED_STOP\r'); until(lambda: visible('1 AFTER_QUEUED_STOP'), pump)
        send(b'\x03'); until(lambda: visible('DONE:AFTER_QUEUED_STOP'), pump); until(idle, pump)
        lines = terminal_lines(output())
        row = lines.index('> AFTER_QUEUED_STOP')
        assert lines[row - 1] == '' and lines[row - 2] == '[Stopped - partial response saved]' and lines[row - 3] == 'STOP_STARTED', 'queued cancellation has one clean stopped boundary'
        send('RETRY_RUN\r'); until(lambda: visible('Retrying request (2/4)'), pump)
        until(lambda: visible('RETRY_DONE'), pump); until(idle, pump)
        # Queued and steered shortcuts use the same dispatcher as idle input.
        stop_started.clear(); send('STOP_RUN\r'); until(stop_started.is_set, pump)
        calls = len(requests); begin = len(transcript)
        send('/cwd\r'); until(lambda: visible('1 /cwd'), pump)
        send(b'\x13'); until(idle, pump)
        # Alternate-screen exit can precede completion of the local command.
        until(lambda: f'Directory {directory}' in '\n'.join(terminal_lines(output(), normal=True)), pump)
        assert f'Directory {directory}' in '\n'.join(terminal_lines(output(), normal=True))
        assert len(requests) == calls, 'steered slash commands execute locally without another LLM call'
        assert not any(m.get('role') == 'user' and m.get('content') == '/cwd' for f in (state / 'chats').glob('*.json') for m in json.loads(f.read_text())), 'commands are not conversation messages'
        stop_started.clear(); send('STOP_RUN\r'); until(stop_started.is_set, pump)
        calls = len(requests); begin = len(transcript)
        send('/help\r')
        until(lambda: 'Commands:' in transcript[begin:].decode(errors='replace'), pump)
        assert 'Commands:' in transcript[begin:].decode(errors='replace')
        assert '1 /help' not in transcript[begin:].decode(errors='replace'), 'live help is not queued as steering input'
        assert len(requests) == calls, 'live help executes locally without another LLM call'
        until(lambda: '[press any key to return]' in transcript[begin:].decode(errors='replace'), pump)
        send(' ')
        until(idle, pump, timeout=12)
        stop_started.clear(); send('STOP_RUN\r'); until(stop_started.is_set, pump)
        calls = len(requests); begin = len(transcript)
        send('!printf QUEUED_SHELL\r'); until(lambda: visible('1 !printf'), pump)
        send(b'\x13'); time.sleep(.3)
        assert visible('1 !printf'), 'Ctrl+S never hands shell input to the model; it runs after the turn'
        until(idle, pump, timeout=12)
        until(lambda: 'QUEUED_SHELL' in terminal_lines(output(), normal=True), pump)
        assert 'QUEUED_SHELL' in transcript[begin:].decode(errors='replace')
        assert len(requests) == calls, 'steered shell shortcuts execute locally'
        header_count = '\n'.join(terminal_lines(output(), normal=True)).count('ListFiles(')
        send('LIST_RUN\r'); until(lambda: visible('LIST_DONE'), pump); until(idle, pump)
        assert '\n'.join(terminal_lines(output(), normal=True)).count('ListFiles(') == header_count + 1, 'file listing header is printed once'
        send('DECLINE_RUN\r'); until(lambda: visible('3 No'), pump)
        send('3'); until(lambda: 'What should Nubols do instead?' in output(), pump); until(idle, pump)
        assert not (root / 'declined.txt').exists(), 'No does not execute the shell command'
        send('CANCEL_APPROVAL\r'); until(lambda: visible('3. No'), pump)
        stopped = output().count('[Stopped')
        send(b'\x03'); until(lambda: output().count('[Stopped') > stopped, pump)
        assert not (root / 'declined.txt').exists(), 'Ctrl+C cancels a focused approval'
        send('FAIL_RUN\r'); until(lambda: 'deliberate test failure' in output(), pump)
        assert '\x1b[38;5;217m[error]\x1b[0m' in output()[output().rfind('FAIL_RUN'):], 'only the error label uses pastel red'
        send('AFTER_FAILURE\r'); until(lambda: visible('DONE:AFTER_FAILURE'), pump)
        send('QUEUE_VIEW\r'); until(queue_view_started.is_set, pump)
        queued_multiline = 'VIEW_1\n' + 'π' * 70 + '末'
        send('\x1b[200~' + queued_multiline + '\x1b[201~\rVIEW_2\rVIEW_3\rVIEW_4\r')
        until(lambda: visible('4 VIEW_4'), pump)
        assert any(queued_multiline in json.loads(f.read_text()) for f in (state / 'pending').glob('*.json')), 'preview retains the complete multiline message'
        pending_file = next(f for f in (state / 'pending').glob('*.json') if queued_multiline in json.loads(f.read_text()))
        original_queue = json.loads(pending_file.read_text())
        send('blocked-draft\x19')
        until(lambda: visible('Send or clear your draft before unqueuing.'), pump)
        assert any(line.startswith('> blocked-draft  Send or clear') for line in terminal_lines(output())), 'blocked unqueue hint is beside the text'
        assert json.loads(pending_file.read_text()) == original_queue, 'blocked unqueue preserves queue and draft'
        until(lambda: not visible('Send or clear your draft before unqueuing.'), pump, timeout=4)
        send(b'\x15\x19')
        until(lambda: visible('> VIEW_4') and len(json.loads(pending_file.read_text())) == 3, pump)
        assert json.loads(pending_file.read_text()) == original_queue[:3], 'Ctrl+Y removes the newest message, retaining FIFO order'
        assert not any(r['messages'][-1].get('content') == 'VIEW_4' for r in requests), 'unqueuing does not send or steer'
        send(b'\x19')
        until(lambda: visible('Send or clear your draft before unqueuing.'), pump)
        assert len(json.loads(pending_file.read_text())) == 3
        for expected in ('VIEW_3', 'VIEW_2', queued_multiline):
            send(b'\x15\x19')
            until(lambda: expected not in json.loads(pending_file.read_text()) and visible('> ' + expected.split('\n')[0]), pump)
            assert visible('> ' + expected.split('\n')[0]), 'unqueue restores complete messages to the composer'
        assert json.loads(pending_file.read_text()) == [], 'last unqueue hides the queue'
        send(b'\x19')
        time.sleep(.1); pump()
        assert visible('> VIEW_1') and not visible('Send or clear your draft before unqueuing.'), 'empty queue unqueue is a no-op'
        send('\rVIEW_2\rVIEW_3\rVIEW_4\r')
        until(lambda: json.loads(pending_file.read_text()) == original_queue, pump)
        send('resize-draft')
        fcntl.ioctl(master, __import__('termios').TIOCSWINSZ, struct.pack('HHHH', 8, 40, 0, 0))
        os.kill(process.pid, signal.SIGWINCH)
        until(lambda: '↓ 3 more' in output(), pump)
        fcntl.ioctl(master, __import__('termios').TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
        os.kill(process.pid, signal.SIGWINCH)
        until(lambda: visible('4 VIEW_4') and visible('> resize-draft'), pump)
        queue_view_finish.set()
        until(lambda: visible('VIEW_4_DONE'), pump); until(idle, pump)
        assert not any('[Ctrl + S] to steer' in line or '1 VIEW_1' in line for line in terminal_lines(output())), 'completed queue rows are erased'
        assert visible('> resize-draft'), 'queue resize and completion preserve the draft'
        send(b'\x15')
        fcntl.ioctl(master, __import__('termios').TIOCSWINSZ, struct.pack('HHHH', 12, 60, 0, 0))
        os.kill(process.pid, signal.SIGWINCH)
        send('CRASH_RUN\r'); until(lambda: 'Change preview:' in output(), pump)
        assert visible('+ checkpoint survives'), 'edit approval exposes the proposed change'
        assert '\x1b[32m+ checkpoint survives' in output(), 'added edit markers and text are green'
        assert sum(line.strip() == 'Allow EditFile?' for line in terminal_lines(output())) == 1, 'edit approval title appears once'
        send('1'); until(crash_ready.is_set, pump)
        assert (root / 'crash.txt').read_text() == 'checkpoint survives'
        saved = [json.loads(f.read_text()) for f in (state / 'chats').glob('*.json')]
        assert any([m for m in h if m.get('event') != 'status'][-1].get('role') == 'tool_result' for h in saved), 'completed edit is saved before the blocked provider request'
        send('RECOVERED_FOLLOWUP\r')
        until(lambda: any('RECOVERED_FOLLOWUP' in json.loads(f.read_text()) for f in (state / 'pending').glob('*.json')), pump)
        (state / 'chats' / 'another.json').write_text(json.dumps([{'role': 'user', 'content': 'UniqueTopicXY'}, {'role': 'assistant', 'content': 'Other resume summary'}]))
        process.kill(); process.wait(timeout=5); os.close(master)
        master, slave = pty.openpty()
        fcntl.ioctl(slave, __import__('termios').TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
        transcript.clear()
        process = subprocess.Popen([binary, '--continue', '--workspace', directory, '--nubols-dir', str(state)],
            stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
        os.close(slave)
        until(lambda: 'Ctrl+Q scope' in output(), pump)
        send('\r')
        until(lambda: 'Where we left off' in output(), pump)
        until(lambda: visible('DONE:RECOVERED_FOLLOWUP'), pump)
        until(idle, pump)
        send('/chats UniqueTopicXY\r'); until(lambda: visible('Sessions All chats · Runtime Local'), pump)
        send('\r'); until(lambda: 'Other resume summary' in output(), pump)
        send('/exit\r'); until(lambda: process.poll() is not None, pump)
        assert process.returncode == 0
        print('PASS: PTY streaming, atomic drafts, queue overflow/resize, Ctrl+S steering, Ctrl+Y restore/inline hints, clean stopped boundaries, idle approval focus, safe rules, refusal/cancel, live logs, paste, editor, failure and crash resume')
    except Exception:
        pump(); print(output()[-5000:], file=sys.stderr); print('users:', [next((m.get('content', '')[:80] for m in reversed(r['messages']) if m.get('role') == 'user'), '') for r in requests], file=sys.stderr); raise
    finally:
        if process.poll() is None: process.kill(); process.wait(timeout=5)
        os.close(master); provider.shutdown(); provider.server_close()
