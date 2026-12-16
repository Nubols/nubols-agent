#!/usr/bin/env python3
"""The parent-side subagent tools (create_subagent, list_subagents,
control_subagent) are off by default: a default chat offers them to the model
only with the subagents setting on, and then all three together. A configured
agent that lists one keeps it either way."""
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time, urllib.request
from pathlib import Path
from nubols_home import write_config

PARENT_TOOLS = {'create_subagent', 'list_subagents', 'control_subagent'}
offered = []  # the tool names of each model request, in order


def tool_names(request):
    names = set()
    for tool in request.get('tools', []):
        name = tool.get('name') or tool.get('function', {}).get('name')
        if name:
            names.add(name)
    return names


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.end_headers()
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            content = 'Subagents Test'
        else:
            offered.append(tool_names(request))
            content = 'ok'
        self.wfile.write(('data: ' + json.dumps({'type': 'text', 'content': content}) + '\n\n').encode())
        self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-subagents-') as directory:
    root = Path(directory); state = root / 'state'; (state / 'agents').mkdir(parents=True)
    provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0)); port = sock.getsockname()[1]
    write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock', 'auto_summarize': False,
        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
    (state / 'agents' / 'delegator.md').write_text('---\ntools:\n  read_file: allow\n  create_subagent: allow\n---\nDelegate.\n')
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_HTTP_TOKEN='subagents-test', NUBOLS_HTTP_PORT=str(port))
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env, cwd=directory)

    def request(path, data=None, method=None):
        body = None if data is None else json.dumps(data).encode()
        with urllib.request.urlopen(urllib.request.Request(
                f'http://127.0.0.1:{port}{path}', data=body, method=method,
                headers={'Authorization': 'Bearer subagents-test', 'Content-Type': 'application/json'}), timeout=30) as response:
            return json.loads(response.read() or b'null') if 'json' in response.headers.get('Content-Type', '') else response.read()

    def send(chat, message, agent=None):
        before = len(offered)
        request(f'/chat/{chat}', {'message': message, **({'agent': agent} if agent else {})})
        deadline = time.time() + 15
        while len(offered) == before:
            assert time.time() < deadline, f'no model request for {chat}'
            time.sleep(0.05)
        return offered[-1]

    try:
        deadline = time.time() + 15
        while True:
            try:
                defaults = request('/configuration/defaults'); break
            except OSError:
                assert time.time() < deadline, 'server did not start'
                time.sleep(0.1)
        assert defaults['subagents'] is False, ('subagents are off by default', defaults)

        tools = send('plain', 'hello')
        assert tools and not tools & PARENT_TOOLS, ('a default chat is not offered subagent tools', sorted(tools))

        tools = send('delegating', 'hello', agent='delegator')
        assert 'create_subagent' in tools, ('a configured agent that lists the tool keeps it', sorted(tools))

        assert request('/configuration/defaults', {'subagents': True}, method='PATCH')['subagents'] is True
        tools = send('plain', 'again')
        assert PARENT_TOOLS <= tools, ('the setting enables all three parent tools', sorted(tools))
        assert 'update_subagent' not in tools, 'update_subagent stays a child-only tool'

        assert request('/configuration/defaults', {'subagents': False}, method='PATCH')['subagents'] is False
        tools = send('plain', 'once more')
        assert not tools & PARENT_TOOLS, ('turning the setting off removes them again', sorted(tools))
        print('PASS: subagent tools are off by default, come together with the setting, and stay for agents that list them')
    finally:
        process.terminate()
        try:
            process.wait(10)
        except subprocess.TimeoutExpired:
            process.kill()
