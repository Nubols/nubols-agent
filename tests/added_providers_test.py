#!/usr/bin/env python3
"""Providers added through /providers: form, test, keys, models, routing, removal."""
import http.server, json, os, socket, subprocess, sys, threading, time, urllib.error, urllib.request
from pathlib import Path
from nubols_home import temporary_home, write_config

requests = []


class Server(http.server.BaseHTTPRequestHandler):
    """A local server such as vLLM: lists two chat models and an embedding one."""

    def log_message(self, *_):
        pass

    def respond(self, status, body, kind='application/json'):
        data = body.encode()
        self.send_response(status)
        self.send_header('Content-Type', kind)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        requests.append((self.path, self.headers.get('Authorization'), None))
        self.respond(200, json.dumps({'data': [{'id': 'text-embed-1'}, {'id': 'org/big'}, {'id': 'qwen-mini', 'max_model_len': 40960}]}))

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        requests.append((self.path, self.headers.get('Authorization') or self.headers.get('x-api-key'), body))
        if body['model'] == 'missing':
            return self.respond(404, json.dumps({'error': {'message': 'model missing not found'}}))
        if not body.get('stream'):
            return self.respond(200, json.dumps({'choices': [{'message': {'content': 'OK'}}]}))
        self.respond(200, 'data: ' + json.dumps({'choices': [{'delta': {'content': 'from-' + body['model']}, 'finish_reason': 'stop'}]})
                     + '\n\ndata: [DONE]\n\n', 'text/event-stream')


server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Server)
threading.Thread(target=server.serve_forever, daemon=True).start()
address = f'127.0.0.1:{server.server_port}'
binary = str(Path(sys.argv[1]).resolve())

with temporary_home('nubols-added-') as directory:
    root = Path(directory)
    state = root / 'state'
    state.mkdir()
    write_config(state / 'config.json', json.dumps({'provider': 'mock', 'model': 'mock-model', 'auto_summarize': False}))
    env = {k: v for k, v in os.environ.items() if not k.startswith(('NUBOLS_', 'AZURE_', 'GOOGLE_', 'AWS_'))}
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]
    env.update(HOME=directory, NUBOLS_MODELS_FETCH='0', NUBOLS_API_KEY='generic-must-not-leak', NUBOLS_HTTP_TOKEN='t',
               NUBOLS_HTTP_PORT=str(port), NUBOLS_OLLAMA_BASE_URL='http://127.0.0.1:1/v1')
    process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)

    def call(method, path, body=None):
        request = urllib.request.Request(f'http://127.0.0.1:{port}{path}', method=method,
                                         data=None if body is None else json.dumps(body).encode(),
                                         headers={'Authorization': 'Bearer t', 'Content-Type': 'application/json'})
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                text = response.read()
                return response.status, json.loads(text) if text.startswith(b'{') else text.decode()
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read() or b'{}')

    def say(chat):
        status, text = call('POST', f'/chat/{chat}', {'message': 'hi'})
        assert status == 200, text
        return text

    try:
        for _ in range(200):
            try:
                if call('GET', '/health/ready')[0] == 200:
                    break
            except OSError:
                time.sleep(.05)
        status, listed = call('GET', '/providers')
        assert listed['providers'] == [] and [t['id'] for t in listed['types']] == [
            'custom', 'azure', 'google-vertex', 'amazon-bedrock', 'openai', 'anthropic'], listed

        # Testing saves nothing; the address needs no scheme or /v1, and a small model answers.
        form = {'type': 'custom', 'name': 'My vLLM', 'url': address, 'api_key': 'secret-1'}
        status, tested = call('POST', '/providers/test', form)
        assert tested['ok'] and tested['model'] == 'qwen-mini' and tested['models'] == ['org/big', 'qwen-mini'], tested
        assert requests[-1][:2] == ('/v1/chat/completions', 'Bearer secret-1'), requests[-1]
        assert call('GET', '/providers')[1]['providers'] == []
        assert call('POST', '/providers/test', {**form, 'models': 'missing'})[1]['error'] == \
            'missing did not answer. HTTP 404: model missing not found'
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            closed = probe.getsockname()[1]
        assert 'Nothing answered' in call('POST', '/providers/test', {'type': 'custom', 'url': f'127.0.0.1:{closed}'})[1]['error']

        # Saving: the key is stored apart and never returned.
        status, saved = call('POST', '/providers', {**form, 'models': 'typed-model, org/big'})
        assert status == 201 and saved['id'] == 'my-vllm' and saved['has_key'] and saved['url'] == f'http://{address}/v1', saved
        assert 'secret-1' not in json.dumps(call('GET', '/providers')[1])
        assert 'secret-1' not in (state / 'providers.json').read_text()
        key_file = state / 'oauth' / 'provider-my-vllm.json'
        assert json.loads(key_file.read_text())['api_key'] == 'secret-1'
        assert os.name == 'nt' or key_file.stat().st_mode & 0o777 == 0o600

        # Its models are in the picker, typed ones first, and a chat uses them.
        catalog = call('GET', '/models')[1]
        slugs = [m['slug'] for m in catalog['models'] if m['provider'] == 'my-vllm']
        assert slugs == ['my-vllm/typed-model', 'my-vllm/org/big', 'my-vllm/qwen-mini'], slugs
        assert {'id': 'my-vllm', 'display_name': 'My vLLM', 'type': 'custom', 'configured': True} in catalog['providers']
        assert call('PUT', '/chat/one/model', {'model': 'my-vllm/org/big'})[0] == 200
        assert 'from-org/big' in say('one')
        assert requests[-1][0] == '/v1/chat/completions' and requests[-1][1] == 'Bearer secret-1', requests[-1][:2]

        # A saved key never follows a changed address.
        status, refused = call('PUT', '/providers/my-vllm', {'url': 'http://other.test/v1'})
        assert status == 400 and 'Enter the key again' in refused['error'], refused
        assert call('POST', '/providers/test', {'id': 'my-vllm', 'url': 'http://other.test/v1'})[0] == 400
        # Other changes keep it; an empty key removes it, and the generic key is never sent.
        status, edited = call('PUT', '/providers/my-vllm', {'name': 'Renamed', 'models': '', 'context_window': '16384'})
        assert status == 200 and edited['id'] == 'my-vllm' and edited['has_key'] and edited['models'] == [], edited
        assert call('PUT', '/providers/my-vllm', {'api_key': ''})[1]['has_key'] is False
        say('one')
        assert requests[-1][1] is None, requests[-1][:2]

        # The same name gets its own id; reserved names never replace a built-in provider.
        assert call('POST', '/providers', {'type': 'custom', 'name': 'my vllm', 'url': address})[1]['id'] == 'my-vllm-2'
        assert call('POST', '/providers', {'type': 'openai', 'name': 'OpenAI', 'api_key': 'sk-x'})[1]['id'] == 'openai-api'

        # What is missing or wrong is said in words.
        for body, words in [({'type': 'nope'}, 'provider type'), ({'type': 'custom', 'url': ''}, 'address'),
                            ({'type': 'custom', 'url': 'ftp://x'}, 'http'), ({'type': 'custom', 'url': 'http://u:p@host'}, 'passwords'),
                            ({'type': 'openai'}, 'Enter the key'), ({'type': 'openai', 'api_key': 'a b'}, 'spaces'),
                            ({'type': 'azure', 'resource': 'r', 'api_key': 'k'}, 'Deployment names'),
                            ({'type': 'amazon-bedrock', 'region': 'us east', 'api_key': 'k'}, 'AWS region'),
                            ({'type': 'custom', 'url': address, 'context_window': 'big'}, 'number of tokens')]:
            status, answer = call('POST', '/providers', body)
            assert status == 400 and words in answer['error'], (body, answer)
        status, azure = call('POST', '/providers', {'type': 'azure', 'resource': 'https://Contoso.openai.azure.com/', 'models': 'gpt', 'api_key': 'k'})
        assert azure['base_url'] == 'https://contoso.openai.azure.com/openai/v1', azure
        status, vertex = call('POST', '/providers', {'type': 'google-vertex', 'project': 'p1', 'location': 'us-central1', 'models': 'google/gemini'})
        assert status == 201 and vertex['auth'] == 'cli', vertex
        assert vertex['base_url'] == 'https://us-central1-aiplatform.googleapis.com/v1/projects/p1/locations/us-central1/endpoints/openapi'

        # Stopped servers are named, with what to do.
        call('POST', '/providers', {'type': 'custom', 'name': 'Off', 'url': f'127.0.0.1:{closed}', 'models': 'm'})
        assert call('PUT', '/chat/two/model', {'model': 'off/m'})[0] == 200
        answer = say('two')
        assert f'Off is not answering at http://127.0.0.1:{closed}/v1. Start it, or choose another model.' in answer, answer
        (state / 'agents').mkdir(exist_ok=True)
        (state / 'agents' / 'local.md').write_text('---\ndescription: x\nmodel: ollama/qwen3:8b\n---\nHi.\n')
        assert call('PUT', '/chat/three/agent', {'agent': 'local'})[0] == 200
        answer = say('three')
        assert 'Ollama is not running at http://127.0.0.1:1/v1. Start Ollama, or choose another model.' in answer, answer

        # Removed: the key goes too, and the chat says so without calling anyone.
        assert call('DELETE', '/providers/my-vllm')[0] == 204 and not (state / 'oauth' / 'provider-my-vllm.json').exists()
        assert call('DELETE', '/providers/my-vllm')[0] == 404
        before = len(requests)
        answer = say('one')
        assert 'was removed' in answer and len(requests) == before, answer
        # Adding it again brings its chats back.
        assert call('POST', '/providers', form)[1]['id'] == 'my-vllm'
        assert 'from-org/big' in say('one')
    finally:
        process.terminate()
        process.wait(10)
print('added providers: ok')
