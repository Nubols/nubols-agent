#!/usr/bin/env python3
"""Batch CLI integration using a local provider: no accounts or live-model costs."""
import http.server
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())
requests = []
workspace = None
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        if self.path == '/v2/scrape':
            time.sleep(5)
            self.send_response(200); self.end_headers()
            try: self.wfile.write(b'{}')
            except (BrokenPipeError, ConnectionResetError): pass
            return
        messages = body['messages']
        requests.append(body)
        users = [m['content'] for m in messages if m['role'] == 'user']
        prompt = users[0]
        tools = [m for m in messages if m['role'] == 'tool']
        count = len(tools)
        name, args = None, None
        answer = 'BATCH_OK'
        if prompt == 'HANG':
            time.sleep(5)
        if prompt == 'RETRY' and sum(b['messages'][0].get('content') == 'RETRY' for b in requests) <= 2:
            content = b'{"error":{"message":"temporary fixture failure"}}'
            self.send_response(503); self.send_header('Content-Length', str(len(content))); self.end_headers()
            self.wfile.write(content)
            return
        if 'PROVIDER_FAIL' in prompt:
            content = b'{"error":{"message":"fixture failure"}}'
            self.send_response(400); self.send_header('Content-Length', str(len(content))); self.end_headers()
            self.wfile.write(content)
            return
        if prompt.startswith('You are a subagent created by'):
            if count == 0:
                name, args = ('bash', {'cmd': 'printf child-started > child-started; sleep 60; printf finished > child-finished'}) if 'CHILD_SLOW' in prompt else ('bash', {'cmd': 'printf child > child.txt'}) if 'CHILD_ASK' in prompt else ('read_file', {'path': 'note.txt'})
            else:
                name, args = 'update_subagent', {'state': 'done', 'report': 'Read note: before'}
        elif prompt.startswith('DELEGATE'):
            if not count:
                name, args = 'create_subagent', {'name': 'reader', 'task': 'CHILD_SLOW' if 'SLOW' in prompt else 'CHILD_ASK' if 'ASK' in prompt else 'CHILD_READ', 'start': True}
                if 'ASK' in prompt or 'SLOW' in prompt: args['agent'] = 'childask'
            elif any('Completion ID:' in text for text in users):
                answer = 'DELEGATION_COMPLETE'
            else: answer = 'Delegated.'
        elif not count and prompt == 'WEBHANG':
            name, args = 'web_fetch', {'url': 'https://example.com'}
        elif not count and prompt == 'MCPHANG':
            name, args = 'load_mcp', {'name': 'hung'}
        elif not count and prompt == 'EDIT':
            name, args = 'edit_file', {'path': 'note.txt', 'old_text': 'before', 'new_text': 'after'}
        elif not count and prompt == 'BANNED':
            name, args = 'bash', {'cmd': 'printf banned > banned.txt'}
        elif not count and prompt == 'RUN':
            name, args = 'bash', {'cmd': 'printf inside > inside.txt'}
        elif not count and prompt == 'OUTSIDE':
            name, args = 'bash', {'cmd': 'printf escape > ' + str(workspace.parent / 'outside.txt')}
        elif not count and prompt == 'SLOW':
            name, args = 'bash', {'cmd': 'printf started > started; sleep 60; printf finished > finished'}
        if prompt == 'OUTSIDE' and count:
            result = json.loads(tools[-1]['content'])
            assert result['exit_code'] != 0, result
            answer = 'SANDBOX_BLOCKED'
        delta = {'content': answer} if name is None else {'tool_calls': [{
            'index': 0, 'id': f'call-{count}', 'type': 'function',
            'function': {'name': name, 'arguments': json.dumps(args)}}]}
        usage = {'prompt_tokens': 100, 'completion_tokens': 20, 'total_tokens': 120, 'prompt_tokens_details': {'cached_tokens': 40}}
        content = ('data: ' + json.dumps({'choices': [{'delta': delta, 'finish_reason': 'tool_calls' if name else 'stop'}]}) + '\n\ndata: ' + json.dumps({'choices': [], 'usage': usage}) + '\n\ndata: [DONE]\n\n').encode()
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(content)))
        self.end_headers()
        try: self.wfile.write(content)
        except (BrokenPipeError, ConnectionResetError): pass

provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
threading.Thread(target=provider.serve_forever, daemon=True).start()
try:
    with tempfile.TemporaryDirectory(prefix='nubols-batch-test-', dir=Path.home()) as directory:
        root = Path(directory)
        workspace = root / 'workspace'; workspace.mkdir()
        state = root / 'state'; (state / 'agents').mkdir(parents=True)
        (workspace / 'note.txt').write_text('before')
        config = {'provider': 'openai', 'model': 'fixture', 'api_key': 'test-only',
                  'url': f'http://127.0.0.1:{provider.server_port}/v1/chat/completions',
                  'port': 'invalid-unused-http-config', 'auto_summarize': False, 'subagents_enabled': True,
                  'unsafe_commands': ['printf banned > banned.txt']}
        write_config(state / 'config.json', json.dumps(config))
        (state / 'agents/ask.md').write_text('---\ntools:\n  bash: ask\n  edit_file: ask\n---\nFollow the request.\n')
        (state / 'agents/childask.md').write_text('---\ntools:\n  bash: ask\n---\nRun the request and summarize.\n')
        (state / 'agents/deny.md').write_text('---\ntools:\n  bash: deny\n  read_file: allow\n---\nRead only.\n')
        env = {k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}
        env['HOME'] = str(root)
        env['NUBOLS_FIRECRAWL_API_URL'] = f'http://127.0.0.1:{provider.server_port}'
        env['NUBOLS_FIRECRAWL_API_KEY'] = 'test-only'
        mcp_script = workspace / 'hung_mcp.py'
        mcp_script.write_text('import os,time\nfrom pathlib import Path\nPath("mcp-pid").write_text(str(os.getpid()))\ntime.sleep(60)\n')
        (state / 'mcp.json').write_text(json.dumps({'excluded': ['hung'], 'servers': [{'name': 'hung', 'command': ['python3', str(mcp_script)]}]}))
        common = [binary, '--workspace', str(workspace), '--nubols-dir', str(state)]
        def batch(prompt, *flags, stdin=None):
            result = subprocess.run(common + ['--batch',prompt,*flags], input=stdin,
                text=True, capture_output=True, env=env, timeout=20)
            assert '\x1b' not in result.stdout and '\x1b' not in result.stderr, result
            return result
        for flags in [['--batch'], ['--batch',''], ['--batch','RUN','--continue'],
                      ['--batch','RUN','--serve'], ['--security','nope'],
                      ['--yes'], ['--serve','--security','sandbox'], ['--timeout','1'], ['--max-requests','1'],
                      ['--batch','RUN','--timeout','0'], ['--batch','RUN','--max-requests','-1'],
                      ['--batch','RUN','--timeout','1x'], ['--batch','RUN','--timeout','2147483648'],
                      ['--batch','RUN','--max-requests']]:
            invalid = subprocess.run([binary,*flags],capture_output=True,text=True,env=env,timeout=3)
            assert invalid.returncode == 2, (flags,invalid)
        assert batch('-',stdin=' \n').returncode == 2
        assert batch('-',stdin='x' * (1024 * 1024 + 1)).returncode == 2
        before = len(requests)
        simple = batch('-',stdin='A tiny request with spaces\nand Unicode café.')
        assert simple.returncode == 0 and simple.stdout == 'BATCH_OK\n', simple
        assert requests[before]['messages'][-1]['content'] == 'A tiny request with spaces\nand Unicode café.'
        assert 'Session ' in simple.stderr
        assert 'Usage 120 measured tokens · 100 in · 20 out · 40 cached' in simple.stderr, simple.stderr
        assert '1 unknown pricing' in simple.stderr and 'Cost Unknown' in simple.stderr
        subscription_config = dict(config, provider='opencode-go', protocol='openai_chat_completions')
        write_config(state / 'config.json', json.dumps(subscription_config))
        subscription = batch('SUBSCRIPTION')
        assert subscription.returncode == 0 and 'Cost Subscription usage (tokens only)' in subscription.stderr, subscription
        assert '$' not in subscription.stderr and '1 subscription requests' in subscription.stderr
        write_config(state / 'config.json', json.dumps(config))
        priced_config = dict(config, model_prices={'openai/fixture': {'input_per_million': 2, 'output_per_million': 10, 'cached_input_per_million': 1}})
        write_config(state / 'config.json', json.dumps(priced_config))
        priced = batch('PRICE')
        assert 'Cost $0.000360 estimated API cost · 1 priced · 0 unknown pricing' in priced.stderr, priced.stderr
        write_config(state / 'config.json', json.dumps(config))
        before = len(requests)
        capped = batch('RUN','--agent','ask','--yes','--max-requests','1')
        assert capped.returncode == 1 and len(requests) - before == 1, capped
        assert 'batch job request limit reached' in capped.stderr
        assert (workspace / 'inside.txt').exists(), 'last admitted request can execute its tools'
        assert not list((state / 'logs').rglob('command-*')), 'short command output keeps no log'
        (workspace / 'inside.txt').unlink()
        before = len(requests)
        exact = batch('DONE','--max-requests','1')
        assert exact.returncode == 0 and len(requests) - before == 1, exact
        before = len(requests)
        retry = batch('RETRY','--max-requests','2')
        assert retry.returncode == 1 and len(requests) - before == 2, retry
        assert 'Requests 2' in retry.stderr
        started = time.monotonic()
        hung = batch('HANG','--timeout','1')
        assert hung.returncode == 1 and time.monotonic() - started < 4, hung
        assert 'batch job deadline reached' in hung.stderr
        for tool_prompt in ['WEBHANG', 'MCPHANG']:
            started = time.monotonic()
            tool_hung = batch(tool_prompt, '--timeout', '1')
            assert tool_hung.returncode == 1 and time.monotonic() - started < 4, tool_hung
            assert 'batch job deadline reached' in tool_hung.stderr
        assert (workspace / 'mcp-pid').exists(), 'stdio MCP launched'
        try: os.kill(int((workspace / 'mcp-pid').read_text()), 0)
        except ProcessLookupError: pass
        else: raise AssertionError('stalled stdio MCP survived deadline')
        mcp_config = json.loads((state / 'mcp.json').read_text())
        mcp_config['excluded'] = []
        (state / 'mcp.json').write_text(json.dumps(mcp_config))
        started = time.monotonic()
        startup_hung = batch('DONE', '--timeout', '1')
        assert startup_hung.returncode == 1 and time.monotonic() - started < 4, startup_hung
        assert 'batch job deadline reached' in startup_hung.stderr
        mcp_config['excluded'] = ['hung']
        (state / 'mcp.json').write_text(json.dumps(mcp_config))
        started = time.monotonic()
        slow = batch('SLOW','--yes','--agent','ask','--timeout','1')
        assert slow.returncode == 1 and time.monotonic() - started < 4, slow
        assert (workspace / 'started').exists() and not (workspace / 'finished').exists()
        (workspace / 'started').unlink()
        before = len(requests)
        child_cap = batch('DELEGATE_READ','--max-requests','4')
        assert child_cap.returncode == 1 and len(requests) - before == 4, child_cap
        assert 'batch job request limit reached' in child_cap.stderr
        assert 'Usage 480 measured tokens' in child_cap.stderr, child_cap.stderr
        started = time.monotonic()
        child_slow = batch('DELEGATE_SLOW','--yes','--timeout','2')
        assert child_slow.returncode == 1 and time.monotonic() - started < 5, child_slow
        assert (workspace / 'child-started').exists() and not (workspace / 'child-finished').exists()
        assert 'batch job deadline reached' in child_slow.stderr

        assert batch('RUN','--agent','missing').returncode == 2
        denied = batch('RUN','--agent','ask')
        assert denied.returncode == 3 and not (workspace / 'inside.txt').exists(), denied
        assert 'input required' in denied.stderr
        approved = batch('RUN','--agent','ask','--security','sandbox','--yes')
        assert approved.returncode == 0 and (workspace / 'inside.txt').read_text() == 'inside', approved
        assert batch('EDIT','--agent','ask').returncode == 3
        assert (workspace / 'note.txt').read_text() == 'before'
        edited = batch('EDIT','--agent','ask','--yes')
        assert edited.returncode == 0 and (workspace / 'note.txt').read_text() == 'after', edited
        (workspace / 'note.txt').write_text('before')
        escaped = batch('OUTSIDE','--agent','ask','--security','sandbox','--yes')
        assert escaped.returncode == 0 and 'SANDBOX_BLOCKED' in escaped.stdout, escaped
        assert not (root / 'outside.txt').exists()
        (workspace / 'inside.txt').unlink()
        policy = batch('RUN','--agent','deny','--security','full','--yes')
        assert policy.returncode == 3 and not (workspace / 'inside.txt').exists(), policy
        banned = batch('BANNED','--agent','ask','--security','full','--yes')
        assert not (workspace / 'banned.txt').exists(), banned
        assert batch('PROVIDER_FAIL').returncode == 1
        before = len(requests)
        delegated = batch('DELEGATE_READ')
        assert delegated.returncode == 0 and 'DELEGATION_COMPLETE' in delegated.stdout, delegated
        job_requests = len(requests) - before
        assert f'Requests {job_requests} · 0 with unknown token usage' in delegated.stderr, delegated.stderr
        assert f'Usage {job_requests * 120} measured tokens' in delegated.stderr, delegated.stderr
        child_block = batch('DELEGATE_ASK')
        assert child_block.returncode == 3 and not (workspace / 'child.txt').exists(), child_block
        child_yes = batch('DELEGATE_ASK','--yes','--security','sandbox')
        assert child_yes.returncode == 0 and (workspace / 'child.txt').read_text() == 'child', child_yes
        process = subprocess.Popen(common + ['--batch','SLOW','--yes','--agent','ask'],
            env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
        try:
            until = time.monotonic()+10
            while not (workspace / 'started').exists() and time.monotonic() < until:
                time.sleep(.02)
            assert (workspace / 'started').exists(), 'long command started'
            process.send_signal(signal.SIGINT)
            out, err = process.communicate(timeout=10)
            assert process.returncode == 130 and not (workspace / 'finished').exists(), (out,err,process.returncode)
        finally:
            if process.poll() is None: process.kill(); process.wait()
        assert json.loads((state / 'config.json').read_text()) == {k: v for k, v in config.items() if k != 'model'}, 'CLI flags do not change global configuration'
        parent_sessions = list((state / 'chats').glob('batch-*.session'))
        assert parent_sessions and all(json.loads(p.read_text())['cwd'] == str(workspace) for p in parent_sessions)
        for p in (state / 'chats').glob('*.json'):
            messages = json.loads(p.read_text())
            calls = [m['id'] for m in messages if m['role'] == 'tool_use']
            results = [m['id'] for m in messages if m['role'] == 'tool_result']
            assert calls == results, (p.name,calls,results)
        print('PASS: shared job deadlines/request caps, usage/costs, batch stdin/stdout, validation, approvals, sandbox, denials, delegation, cancellation and saved sessions')
finally:
    provider.shutdown()
