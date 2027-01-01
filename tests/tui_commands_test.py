#!/usr/bin/env python3
"""Exercise command discovery and masked API-key entry in an isolated PTY."""
import fcntl
import http.server
import json
import os
from pathlib import Path
import pty
import re
import select
import stat
import struct
import subprocess
import sys
import termios
import threading
import time
from nubols_home import temporary_home, write_config

ORDER = 'auth chats new context usage compact models effort security config cwd terminal skills mcps commands rules agent subagent report rename delete safe unsafe connect exit'.split()
ANSI = re.compile(r'\x1b\[[0-?]*[ -/]*[@-~]')
binary = str(Path(sys.argv[1]).resolve())
class ModelCatalog(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        assert self.path == '/models'
        data = json.dumps({'data': [
            {'id': 'kimi-first', 'name': 'First Test Model'},
            {'id': 'kimi-second', 'name': 'Second Test Model'},
        ]}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *_):
        pass


with temporary_home('nubols-command-ui-') as directory:
    root = Path(directory); state = root / 'state'
    (state / 'chats').mkdir(parents=True)
    (state / 'chats' / 'profile.json').write_text('[]')
    write_config(state / 'config.json', json.dumps({'provider': 'mock', 'model': 'mock-model', 'url': 'http://127.0.0.1:1/agent', 'context_limit': 272000}))
    (state / 'chats' / 'profile.session').write_text(json.dumps({'context_usage': {
        'usage': {'input_tokens': 160000, 'output_tokens': 3200, 'total_tokens': 163200}, 'message_count': 0},
        'cumulative_usage': {'requests': 2, 'prompt_tokens': 6416, 'completion_tokens': 516,
                             'total_tokens': 6932, 'cached_tokens': 2560},
        'llm_request_log': [{'status': 'success', 'has_usage': True},
                            {'status': 'success', 'has_usage': True},
                            {'status': 'cancelled', 'has_usage': False}]}))
    (root / '.codex').mkdir()
    (root / '.codex' / 'models_cache.json').write_text(json.dumps({'models': [
        {'slug': 'gpt-5.6-luna', 'display_name': 'GPT-5.6-Luna', 'description': 'Hidden test description'},
        {'slug': 'second-model', 'display_name': 'Second Model', 'description': 'Hidden second description'}]}))
    (state / 'agents').mkdir(exist_ok=True)
    (state / 'agents' / 'list-test.md').write_text('A test agent.\n')
    noisy_mcp = root / 'noisy-mcp.py'
    noisy_mcp.write_text("import sys\nprint('MCP_CURSOR_NOISE\\033[9B', file=sys.stderr, flush=True)\n" +
                         (Path(__file__).parent / 'mcp_fixture.py').read_text())
    (state / 'mcp.json').write_text(json.dumps({'excluded':['noisy'], 'servers':[
        {'name':'noisy','command':['python3',str(noisy_mcp),'v1']}]}))
    (state / 'commands').mkdir()
    for name in ('zebra', 'alpha'):
        (state / 'commands' / f'{name}.md').write_text(f'---\ndescription: The {name} command\n---\nDo {name} with $ARGUMENTS\n')
    env = {k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}
    catalog = http.server.ThreadingHTTPServer(('127.0.0.1', 0), ModelCatalog)
    threading.Thread(target=catalog.serve_forever, daemon=True).start()
    env.update(HOME=directory, TERM='xterm-256color', NUBOLS_CLAUDE_CODE=str(root / 'missing-claude'),
               NUBOLS_OPENCODE_GO_BASE_URL=f'http://127.0.0.1:{catalog.server_port}')
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 130, 0, 0))
    location_path = state / 'chats/profile.session'
    location = json.loads(location_path.read_text()) if location_path.exists() else {}
    location.update(cwd=directory, project_root=directory, workspace_root=directory)
    location_path.write_text(json.dumps(location))
    process = subprocess.Popen([binary, '--continue', '--workspace', directory, '--nubols-dir', str(state)],
        stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
    os.close(slave)
    output = bytearray()
    def pump():
        while select.select([master], [], [], 0)[0]:
            try: output.extend(os.read(master, 65536))
            except OSError: break
    def wait(predicate):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            pump()
            if predicate(): return
            assert process.poll() is None, output[-1000:]
            time.sleep(.01)
        raise AssertionError(output[-2000:])
    def send(text): os.write(master, text.encode() if isinstance(text, str) else text)
    def command(line):
        begin = len(output); send(line + '\r')
        wait(lambda: output[begin:].endswith(b'\x1b[2C'))
        return ANSI.sub('', output[begin:].decode()).replace('\r', '')
    try:
        wait(lambda: b'Ctrl+Q scope' in output)
        send('\r')
        wait(lambda: output.endswith(b'\x1b[2C'))
        (state / 'chats' / 'usage-demo.json').write_text('[]')
        usage_record = {'started_at': int(time.time()) - 1, 'status': 'success',
            'tokens': {'measured': True, 'input': 1000, 'output': 200, 'cached': 400, 'total': 1200},
            'price_estimate': {'status': 'estimated_api_cost', 'amount': .0013}}
        (state / 'chats' / 'usage-demo.session').write_text(json.dumps({'llm_request_log': [usage_record]}))
        start = len(output); send('/config\r')
        wait(lambda: b'Auto-compact' in output[start:] and b'Hooks' in output[start:])
        assert b'Scroll chat on turn end' in output[start:]
        menu_text = re.sub(r'\x1b\[[0-9;?]*[A-Za-z]', '', output[start:].decode(errors='replace'))
        assert 'Auto-compact:' not in menu_text and 'Token budget:' not in menu_text
        assert not re.search(r'\b(?:ON|OFF)\b', menu_text)
        assert b'Esc to exit' in output[start:] and b'Enter to exit' not in output[start:]
        # /config edits global defaults, shared by every chat.
        global_config = lambda: json.loads((state / 'config.json').read_text())
        send(' '); send('\x1b[B'); send(' '); send('\x1b')
        wait(lambda: global_config().get('auto_summarize') is False and
                         global_config().get('hooks_enabled') is False)
        command('/context')
        assert b'Auto-compact disabled' in output
        start = len(output); send('/config\r'); wait(lambda: b'Auto-compact' in output[start:])
        send(' '); send('\x03')
        command('/cwd')
        assert global_config()['auto_summarize'] is False
        start = len(output); send('/config\r'); wait(lambda: b'Auto-compact' in output[start:])
        send('\r'); send('\x1b[B'); send('\r'); send('\x1b')
        wait(lambda: global_config().get('auto_summarize') is True and
                         global_config().get('hooks_enabled') is True)
        start = len(output); send('/config\r')
        wait(lambda: b'Token budget' in output[start:])
        send('\x1b[B\x1b[B '); send('\x1b[C'); send('\x1b')
        wait(lambda: global_config().get('run_token_budget_enabled') is True and
                         global_config().get('run_max_total_tokens') == 1050000)
        start = len(output); send('/config\r'); wait(lambda: b'Token budget' in output[start:])
        send('\x1b[B\x1b[B '); send('\x1b')
        wait(lambda: global_config().get('run_token_budget_enabled') is False)
        start = len(output); send('/mcps\r')
        wait(lambda: b'MCP servers' in output[start:] and b'noisy' in output[start:])
        send('\x1b')
        wait(lambda: 'noisy' in json.loads(location_path.read_text()).get('loaded_mcps', []))
        command('/cwd')
        assert b'MCP_CURSOR_NOISE' not in output, 'MCP stderr must not repaint the TUI'
        help_text = command('/help')
        rows = re.findall(r'^  /(\w+)\s+', help_text, re.M)
        assert rows == ORDER, rows
        assert '/terminals' not in help_text and 'Esc twice returns' in help_text
        assert '<effort-level> (no args = list available)' in help_text
        assert '<name|default> (no args shows current agent)' in help_text
        assert '/alpha' not in help_text and '/zebra' not in help_text and '/agents' not in help_text
        usage_text = command('/usage')
        assert 'Measured tokens · last 7 days · all sessions' in usage_text
        assert '1,200 tokens' in usage_text and '40% of input' in usage_text
        assert len([line for line in usage_text.splitlines() if re.match(r'^[A-Z][a-z]{2} \d{2}\s+', line)]) == 7
        assert '\n\nDaily estimated API cost' in command('/usage costs')
        rows = [line for line in usage_text.splitlines() if re.match(r'^[A-Z][a-z]{2} \d{2}\s+',line)]
        assert len({re.search(r'(?:[0-9,]+|unknown)[* ]?$',line).end() for line in rows}) == 1, rows
        # Days of last year, seen in January, also say their year.
        this_year = time.localtime().tm_year
        for age, line in zip(range(6, -1, -1), rows):
            year = time.localtime(time.time() - age * 86400).tm_year
            label = 6 if year == this_year else 10
            assert line.index('  ', 6) == label and (label == 6 or line[6:10] == " '%02d" % (year % 100)), rows
        begin = len(output); tall = command('/usage 30d')
        chart = [line for line in tall.splitlines() if any(ch in line for ch in '▁▂▃▄▅▆▇█')]
        assert len(chart) == 2 and all(len(line) == 30 for line in chart), chart
        assert b'\x1b[38;5;244m'+ '▁'.encode() in output[begin:], 'zero days retain a muted baseline'
        date_line = next(line for line in tall.splitlines() if re.match(r'^[A-Z][a-z]{2} \d{2}',line))
        assert len(date_line) == 30 and '→' not in date_line, date_line
        assert '/usage 90d' not in tall and 'height levels' not in tall
        begin = len(output); grid = command('/usage 90d')
        assert all(label in grid for label in ('Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat', 'Sun'))
        assert '░░▒▒▓▓██ More' in grid and '██' in grid
        assert '\x1b[48;5;236m  \x1b[0m\x1b[38;5;75m░░▒▒▓▓██'.encode() in output[begin:]
        year_grid = command('/usage 365d')
        assert " '%02d" % ((time.localtime().tm_year-1)%100) in year_grid
        cost = command('/usage costs')
        assert '$0.001300 USD' in cost and '1 priced requests' in cost
        assert '3 undated requests excluded' in cost
        assert 'Subscription quotas excluded' not in cost
        assert '* Includes' not in cost
        ledger_path = state / 'chats' / 'usage-demo.session'
        records = json.loads(ledger_path.read_text())
        records['llm_request_log'].extend([
            {'started_at': int(time.time())-1, 'tokens': {'measured':False}, 'price_estimate': {'status':'unknown_pricing'}},
            {'started_at': int(time.time())-1, 'tokens': {'measured':False}, 'price_estimate': {'status':'subscription'}}])
        ledger_path.write_text(json.dumps(records))
        begin = len(output); marked = command('/usage costs')
        assert '* Includes requests with unknown usage/pricing' in marked
        assert 'º Costs exclude subscription charges' in marked
        assert '$0.001300*º' in marked
        assert 'Daily estimated API cost · peak $0.001300*º' in marked
        assert b'\x1b[38;5;244m*' in output[begin:] and 'º'.encode() in output[begin:]
        assert 'displayed totals may be partial' not in marked and 'not an invoice' not in marked
        assert 'Usage: /usage' in command('/usage 0d')
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 30, 0, 0))
        narrow_grid = command('/usage 90d')
        assert narrow_grid.count('Mon') == 2
        assert all(len(line) <= 30 for line in narrow_grid.splitlines() if line.startswith(('Mon','Tue','Wed','Thu','Fri','Sat','Sun')))
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 130, 0, 0))
        def open_commands_picker():
            b = len(output); send('/commands\r')
            wait(lambda: b'Enter run' in output[b:])
            text = ANSI.sub('', output[b:].decode(errors='replace')).replace('\r', '')
            send('\x1b'); wait(lambda: output.endswith(b'\x1b[2C'))
            return text
        user_text = open_commands_picker()
        assert '/alpha' in user_text and '/zebra' in user_text, user_text
        assert user_text.index('/alpha') < user_text.index('/zebra'), user_text
        late = state / 'commands' / 'late.md'
        late.write_text('!`true`\n')  # Expands to nothing, so no agent turn starts.
        assert '/late' in open_commands_picker(), 'new custom command discovered without restart'
        late_text = command('/late')
        assert 'Unknown command' not in late_text and 'expanded to an empty prompt' in late_text, 'new custom command dispatched without TUI registration'
        late.unlink()
        assert '/late' not in open_commands_picker(), 'deleted command removed without restart'
        slow = state / 'commands' / 'slow.md'
        slow.write_text('Waiting: !`printf started > slow-started; sleep 30`\n')
        begin = len(output); send('/slow\r')
        wait(lambda: (root / 'slow-started').exists())
        send(b'\x03')
        wait(lambda: b'command cancelled' in output[begin:])
        assert 'Directory' in command('/cwd'), 'command cancellation returns to usable prompt'
        slow.unlink()


        begin = len(output); send('/agents\r')
        wait(lambda: b'list-test' in output[begin:] and b'Enter select' in output[begin:])
        send('\x1b'); wait(lambda: output.endswith(b'\x1b[2C'))
        begin = len(output); agents_text = command('/agent')
        assert 'Agent Default' in agents_text, agents_text
        assert b'\x1b[38;5;244mAgent\x1b[0m \x1b[97mDefault' in output[begin:]
        cwd_text = command('/cwd')
        assert f'Directory {directory}' in cwd_text
        assert '!pwd' not in cwd_text
        assert f'Session   {state}/chats/profile.json' in cwd_text
        assert f'Settings  {state}/chats/profile.session' in cwd_text
        begin = len(output)
        context_text = command('/context')
        context_raw = output[begin:]
        assert 'Context   163,200 / 272,000 tokens · 60%' in context_text
        assert 'Auto-compact at 193,612 tokens · ~71%' in context_text
        assert 'Model     mock-model · mock' in context_text and 'Effort    ' in context_text
        assert 'Memory    Auto-compact ON' in context_text
        assert 'Total     6,932 tokens · 6,416 in · 516 out · 2,560 cached 40%' in context_text
        assert 'Ledger    3 requests · 2 successful · 1 cancelled' in context_text
        assert '0 in context' in context_text and ' sent' not in context_text
        assert b'\x1b[97m2,560 cached\x1b[0m\x1b[38;5;244m 40%' in context_raw
        assert b'\x1b[48;5;24m\x1b[38;5;153m' in context_raw
        assert b'\x1b[48;5;236m' in context_raw
        assert b'\x1b[38;5;180m' in context_raw and '│' in context_text
        bar = next(line for line in context_text.splitlines() if '░' in line)
        assert len(bar) == 40 and bar.count('░') == 18 and bar.count('│') == 1, bar
        assert b'\x1b[38;5;114mON' in context_raw and '(config)' not in context_text
        config = json.loads((state / 'config.json').read_text())
        config['auto_summarize'] = False
        write_config(state / 'config.json', json.dumps(config))
        assert 'Auto-compact disabled' in command('/context'), 'chats follow the global /config value'
        command('/config auto-compact off')
        begin = len(output)
        off_text = command('/context')
        assert 'Auto-compact disabled' in off_text and '│' not in off_text
        assert b'\x1b[38;5;167mOFF' in output[begin:]
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 30, 0, 0))
        narrow = command('/context')
        assert ' tools' in narrow and re.search(r'\b\d+ tools\b', narrow)
        assert len(next(line for line in narrow.splitlines() if '░' in line)) == 30
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 130, 0, 0))
        model_config = dict(config, provider='codex', model='gpt-5.6-luna')
        write_config(state / 'config.json', json.dumps(model_config))
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 100, 130, 0, 0))
        begin = len(output); send('/models\r')
        wait(lambda: b'Configure a provider with /auth' in output[begin:] and output.endswith(b'\x1b[2C'))
        assert b'Second Model' not in output[begin:], 'unconfigured provider must not expose cached models'
        write_config(state / 'config.json', json.dumps(config))
        # /effort uses the horizontal slider; /security uses a list picker.
        begin = len(output); send('/effort\r')
        wait(lambda: b'Ctrl+D set default' in output[begin:] and b'Faster' in output[begin:])
        picker = output[begin:]
        assert b'Low' in picker and b'Medium' in picker and b'High' in picker and b'Smarter' in picker
        send('\x03'); wait(lambda: output.endswith(b'\x1b[2C'))
        begin = len(output); send('/security\r')
        wait(lambda: b'Security' in output[begin:] and b'[Current]' in output[begin:])
        picker = output[begin:]
        assert b'\x1b[38;5;117mDefault' in picker and b'agent permissions' in picker
        assert b'\x1b[38;5;214m  [Current]' in picker
        assert b'(current session)' not in picker and b'Default -' not in picker
        send('\x03'); wait(lambda: output.endswith(b'\x1b[2C'))
        # Picking a value leaves one summary line: a short label and the chosen row.
        for cmd, marker, prefix, echoed in (
            ('/effort', b'Faster', b'\x1b[J\x1b[38;5;244mEffort\x1b[0m \x1b[97mMedium', b'Effort    '),
            ('/security', b'[Current]', b'\x1b[J\x1b[38;5;244mSecurity  \x1b[0m\x1b[97mDefault', b'Security  default')):
            begin = len(output); send(cmd + '\r')
            wait(lambda: marker in output[begin:])
            send('\r'); wait(lambda: output.endswith(b'\x1b[2C'))
            # Everything after the picker clears itself is what stays on screen.
            chosen = output[begin:]
            # Live pickers restore line wrap and the cursor once they clear.
            summary = chosen[chosen.rfind(b'\x1b[J'):].replace(b'\x1b[?7h\x1b[?25h', b'')
            assert summary.startswith(prefix), summary
            assert b'Select ' not in summary and b'[Current]' not in summary, summary
            assert echoed not in chosen, 'the runtime result is not printed a second time'
        # Ctrl+D in /effort saves the global default, like /models.
        begin = len(output); send('/effort\r'); wait(lambda: b'Faster' in output[begin:])
        send('\x1b[C\x04')  # Medium -> High, then Ctrl+D
        default_agent = lambda: (state / 'agents' / 'default.md').read_text()
        wait(lambda: 'reasoning_effort: high' in default_agent() and output.endswith(b'\x1b[2C'))
        # /config sets the global security mode and hides thinking.
        command('/config security full hide-thinking on')
        saved = json.loads((state / 'config.json').read_text())
        assert 'security_mode: full' in default_agent() and saved['hide_thinking'] is True, saved
        command('/config security default hide-thinking off')
        write_config(state / 'config.json', json.dumps(config))
        assert 'Usage: /auth add|chatgpt|claude|antigravity|opencode|openrouter|ollama|firecrawl' in command('/auth unknown')
        assert 'Unknown command' in command('/oauth codex')
        assert 'Install Claude Code' in command('/auth claude')
        send('/auth opencode\r')
        wait(lambda: b'OpenCode API key: ' in output)
        key = 'sk-local-command-test'
        send(key + '\r')
        token = state / 'oauth' / 'opencode-go.json'
        wait(lambda: token.exists() and output.endswith(b'\x1b[2C'))
        assert json.loads(token.read_text())['api_key'] == key
        assert stat.S_IMODE(token.stat().st_mode) == 0o600
        assert key.encode() not in output, 'API key is masked, including its submitted line'
        assert key not in (state / 'history').read_text(), 'API key does not enter command history'
        # A second /auth reports the sign-in and defaults to keeping it.
        begin = len(output); send('/auth opencode\r')
        wait(lambda: b'already configured (saved with /auth)' in output[begin:] and b'No, keep the current sign-in' in output[begin:])
        send('\r')
        wait(lambda: b'Kept the current sign-in.' in output[begin:] and output.endswith(b'\x1b[2C'))
        assert b'OpenCode API key: ' not in output[begin:], 'No never prompts for a replacement key'
        # Yes, then cancelling the key prompt, also keeps the existing key.
        begin = len(output); send('/auth opencode\r')
        wait(lambda: b'Yes, sign in again' in output[begin:])
        send('\x1b[B\r')
        wait(lambda: b'OpenCode API key: ' in output[begin:])
        send('\r')
        wait(lambda: b'No key entered; nothing changed.' in output[begin:] and output.endswith(b'\x1b[2C'))
        assert json.loads(token.read_text())['api_key'] == key, 'cancelling a replacement keeps the saved key'
        send('/auth firecrawl\r')
        wait(lambda: b'Firecrawl API key: ' in output)
        firecrawl_key = 'fc-local-command-test'
        send(firecrawl_key + '\r')
        firecrawl_token = state / 'oauth' / 'firecrawl.json'
        wait(lambda: firecrawl_token.exists() and output.endswith(b'\x1b[2C'))
        assert json.loads(firecrawl_token.read_text())['api_key'] == firecrawl_key
        assert stat.S_IMODE(firecrawl_token.stat().st_mode) == 0o600
        assert firecrawl_key.encode() not in output, 'Firecrawl key is masked'
        assert firecrawl_key not in (state / 'history').read_text(), 'Firecrawl key does not enter command history'
        model_header = '←/→ effort · Enter select · Ctrl+D set default · Esc to exit'.encode()
        def open_model_picker():
            begin = len(output)
            send('/models\r')
            wait(lambda: model_header in output[begin:] and b'Second Test Model' in output[begin:])
            return begin

        default_before = (state / 'agents' / 'default.md').read_text()
        begin = open_model_picker()
        frame = ANSI.sub('', output[begin:].decode()).replace('\r', '')
        assert 'Default gpt-5.6-luna · high\nSearch: ' in frame and '[Default]' not in frame, frame
        assert b'\x1b[97mgpt-5.6-luna\x1b[0m' in output[begin:]
        assert '\x1b[38;5;244m · \x1b[0m\x1b[97mhigh'.encode() in output[begin:]
        assert re.search(r'❯ gpt-5.6-luna .*\[Current\]', frame), frame
        send('\x1b[B\r')
        wait(lambda: json.loads(location_path.read_text()).get('model') == 'opencode-go/kimi-first'
             and output.endswith(b'\x1b[2C'))
        assert (state / 'agents' / 'default.md').read_text() == default_before, 'a chat pick keeps the default model'

        # Changing only effort must confirm the new value after the picker closes.
        for keys, expected in [('\x1b[D', 'low'), ('\x1b[C', 'medium')]:
            open_model_picker()
            begin = len(output)
            send(keys + '\r')
            wait(lambda: json.loads(location_path.read_text()).get('reasoning_effort') == expected
                 and output.endswith(b'\x1b[2C'))
            saved = json.loads(location_path.read_text())
            assert saved['model'] == 'opencode-go/kimi-first'
            result = output[begin:]
            summary = result[result.rfind(b'\x1b[J'):]
            plain = ANSI.sub('', summary.decode()).replace('\r', '')
            assert f'Model First Test Model · Effort {expected.capitalize()}\n' in plain, plain
            assert b'\x1b[38;5;244mEffort \x1b[97m' in summary, summary
        assert (state / 'agents' / 'default.md').read_text() == default_before

        # Ctrl+D saves the default and keeps the picker open with the cursor on it.
        begin = open_model_picker()
        picker = ANSI.sub('', output[begin:].decode()).replace('\r', '')
        assert re.search(r'❯ ?First Test Model .*\[Current\]', picker), picker
        assert picker.index('❯ First Test Model') < picker.index('  gpt-5.6-luna'), picker
        assert b'\x1b[38;5;214m  [Current]' in output[begin:]
        # Previewing a different effort hides Current. Cycling back restores it.
        for key, current in [('\x1b[C', False), ('\x1b[D', True)]:
            begin = len(output); send(key)
            wait(lambda: b'Second Test Model' in output[begin:])
            frame = ANSI.sub('', output[begin:].decode()).replace('\r', '')
            assert ('[Current]' in frame) == current, frame
        begin = len(output); send('\x1b[B\x1b[B\x04')
        wait(lambda: 'model: opencode-go/kimi-second' in (state / 'agents' / 'default.md').read_text())
        def default_repainted():
            frames = ANSI.sub('', output[begin:].decode(errors='replace')).replace('\r', '')
            return 'Default Second Test Model · ' in frames and '❯ Second Test Model' in frames
        wait(default_repainted)
        assert not output.endswith(b'\x1b[2C'), 'Ctrl+D keeps the model picker open'
        send('\x1b')
        wait(lambda: output.endswith(b'\x1b[2C') and b'Default model' in output[begin:])
        assert 'Default model Second Test Model · Effort Medium' in ANSI.sub('', output[begin:].decode())
        saved = json.loads((state / 'config.json').read_text())
        assert saved['provider'] == 'opencode-go' and saved['url'].endswith('/chat/completions')
        assert saved['context_limit'] == 272000
        assert json.loads(location_path.read_text())['model'] == 'opencode-go/kimi-first'
        begin = open_model_picker()
        picker = ANSI.sub('', output[begin:].decode()).replace('\r', '')
        assert 'Default Second Test Model · ' in picker and '[Default]' not in picker, picker
        assert re.search(r'❯ First Test Model .*\[Current\]', picker), picker
        send('\x1b')
        wait(lambda: output.endswith(b'\x1b[2C'))
        assert json.loads(location_path.read_text())['model'] == 'opencode-go/kimi-first'

        # Typing filters; Enter ignores an empty result and Esc clears the query first.
        open_model_picker()
        begin = len(output); send('zzz-no-model')
        wait(lambda: b'No matches' in output[begin:])
        send('\r\x1b')
        wait(lambda: b'type to filter' in output[begin:])
        send('\x1b')
        wait(lambda: output.endswith(b'\x1b[2C'))
        assert json.loads(location_path.read_text())['model'] == 'opencode-go/kimi-first'

        open_model_picker()
        begin = len(output); send('SECOND test')
        wait(lambda: b'Search: SECOND test' in output[begin:] and b'(1/' in output[begin:])
        send('\r')
        wait(lambda: 'model' not in json.loads(location_path.read_text()) and output.endswith(b'\x1b[2C'))
        write_config(state / 'config.json', json.dumps(config))
        project = root / 'menu-project'
        command('/cwd ' + str(root))
        project.mkdir()
        command('/cwd ' + str(project))
        # Definitions created after the cwd switch must appear on first menu open.
        skill_dir = project / '.nubols/skills/menu-skill'
        skill_dir.mkdir(parents=True)
        (skill_dir / 'SKILL.md').write_text('---\nname: menu-skill\ndescription: Cwd-specific menu fixture\n---\nfixture')
        (project / '.nubols/mcp.json').write_text(json.dumps({'excluded':['menu-mcp'], 'servers':[
            {'name':'menu-mcp','command':['python3',str(Path(__file__).parent.resolve() / 'mcp_fixture.py'),'menu']}]}))
        begin = len(output); send('/skills\r')
        wait(lambda: b'menu-skill' in output[begin:])
        send('\x1b'); wait(lambda: output.endswith(b'\x1b[2C'))
        begin = len(output); send('/mcps\r')
        wait(lambda: b'menu-mcp' in output[begin:])
        send('\x1b'); wait(lambda: output.endswith(b'\x1b[2C'))
        # A peer changes settings after the TUI cached its session. A history
        # save must not flush the old cached values back over those changes.
        peer_settings = json.loads(location_path.read_text())
        peer_settings.update(model='peer-model', security_mode='sandbox', auto_compact=False,
                             skills=['peer-skill'])
        location_path.write_text(json.dumps(peer_settings))
        command('!printf persistence-check')
        saved = json.loads(location_path.read_text())
        for key in ('model', 'security_mode', 'auto_compact', 'skills'):
            assert saved[key] == peer_settings[key], (key, saved[key], peer_settings[key])
        # Passive cwd events merge into fresh history, and a rename must not
        # replace the moved history with the TUI's previously loaded copy.
        history_path = state / 'chats/profile.json'
        peer_history = json.loads(history_path.read_text())
        peer_history.append({'role':'assistant', 'content':'Peer history before cwd'})
        history_path.write_text(json.dumps(peer_history))
        command('/cwd ' + str(root))
        assert any(m.get('content') == 'Peer history before cwd' for m in json.loads(history_path.read_text()))
        peer_history = json.loads(history_path.read_text())
        peer_history.append({'role':'assistant', 'content':'Peer history before rename'})
        history_path.write_text(json.dumps(peer_history))
        command('/rename  Peer   renamed chat ')
        # /rename sets the title; the chat keeps its key and its history.
        assert any(m.get('content') == 'Peer history before rename' for m in json.loads(history_path.read_text()))
        assert json.loads((state / 'chats/profile.session').read_text()).get('display_name') == 'Peer renamed chat'
        stale_path = history_path
        latest = json.loads(stale_path.read_text())
        latest.append({'role':'assistant', 'content':'Peer changed the idle draft'})
        stale_path.write_text(json.dumps(latest))
        latest_bytes = stale_path.read_bytes()
        conflict = command('A stale TUI draft must not start a model turn')
        assert 'Chat history changed in another writer' in conflict, conflict
        assert stale_path.read_bytes() == latest_bytes, 'stale TUI input overwrote peer history'
        command('/new')
        command('/cwd ' + str(root))  # Transient events remain in memory.
        command('/rename transient named')
        # An unsaved chat is saved under a key made from the title.
        assert (state / 'chats/transient_named.json').exists()
        assert json.loads((state / 'chats/transient_named.session').read_text()).get('display_name') == 'transient named'
        # /auth claude runs Claude Code's own login when signed out, and asks
        # before running it again once connected.
        claude = root / 'missing-claude'
        claude.write_text('#!/bin/sh\n'
            'state="$0.state"\n'
            'if [ "$1 $2" = "auth status" ]; then\n'
            '  if [ -f "$state" ]; then echo \'{"loggedIn":true,"authMethod":"claude.ai"}\'; else echo \'{"loggedIn":false}\'; exit 1; fi\n'
            'elif [ "$1 $2" = "auth login" ]; then echo login >> "$0.logins"; touch "$state"; echo FAKE_LOGIN_DONE\n'
            'fi\n')
        claude.chmod(0o700)
        begin = len(output); send('/auth claude\r')
        wait(lambda: b'Claude Code connected.' in output[begin:] and output.endswith(b'\x1b[2C'))
        assert b'FAKE_LOGIN_DONE' in output[begin:] and (root / 'missing-claude.logins').read_text() == 'login\n'
        begin = len(output); send('/auth claude\r')
        wait(lambda: b'Claude Code is already connected.' in output[begin:] and b'No, keep the current sign-in' in output[begin:])
        send('\x1b')
        wait(lambda: b'Kept the current sign-in.' in output[begin:] and output.endswith(b'\x1b[2C'))
        assert (root / 'missing-claude.logins').read_text() == 'login\n', 'keeping the sign-in does not rerun login'
        send('/exit\r')
        wait(lambda: process.poll() is not None)
        assert process.returncode == 0
        print('PASS: ordered built-in help, separate user commands, agent alias, cwd files masked OpenCode authentication and context colors/threshold/width')
    finally:
        if process.poll() is None: process.kill(); process.wait(timeout=5)
        os.close(master)
        catalog.shutdown()
        catalog.server_close()
