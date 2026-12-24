"""A home from before agent profiles (agent settings in config.json plus
default-agent.md) still starts; leftovers are reported, not read, and the
Runtime API sets Default's model on agents/default.md with unchanged shapes."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path


def call(port, path, method='GET', body=None):
    request = urllib.request.Request(f'http://127.0.0.1:{port}{path}', method=method,
                                     data=None if body is None else json.dumps(body).encode(),
                                     headers={'Authorization': 'Bearer legacy-test', 'Content-Type': 'application/json'})
    with urllib.request.urlopen(request, timeout=10) as response:
        return json.loads(response.read())


def main():
    binary = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(dir=os.environ.get('TMPDIR')) as directory:
        root = Path(directory)
        state = root / 'state'
        state.mkdir()
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        old_config = {'port': port, 'http_token': 'legacy-test', 'model': 'opencode-go/old-model',
                      'reasoning_effort': 'high', 'security_mode': 'full', 'temperature': 0.2, 'auto_summarize': False}
        (state / 'config.json').write_text(json.dumps(old_config))
        (state / 'default-agent.md').write_text('---\ndescription: old default\n---\nOld default prompt.\n')
        env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
        env.update(HOME=directory, NUBOLS_MODELS_FETCH='0')

        doctor = subprocess.run([binary, 'doctor', '--nubols-dir', state, '--workspace', directory, '--output', 'json'],
                                cwd=directory, env=env, text=True, capture_output=True, timeout=30)
        checks = {check['name']: check for check in json.loads(doctor.stdout)['checks']}
        old = checks['Old settings']
        assert old['status'] == 'warn' and '"model"' in old['detail'] and '"security_mode"' in old['detail'], old
        assert 'default-agent.md' in old['detail'], old
        assert checks['Default model']['status'] == 'warn' and 'Default agent' in checks['Default model']['detail'], checks
        print('PASS: doctor reports leftover agent settings and the missing Default model')

        log_path = root / 'runtime.log'
        with log_path.open('w') as log:
            process = subprocess.Popen([binary, '--serve', '--workspace', directory, '--nubols-dir', str(state)],
                                       env=env, stdout=log, stderr=log)
            try:
                for _ in range(200):
                    try:
                        urllib.request.urlopen(f'http://127.0.0.1:{port}/health/ready', timeout=1).close()
                        break
                    except OSError:
                        time.sleep(.05)
                else:
                    raise AssertionError('runtime did not start: ' + log_path.read_text())
                defaults = call(port, '/configuration/defaults')
                assert defaults['model'] == '' and defaults['reasoning_effort'] == 'medium' and \
                    defaults['security_mode'] == 'default', defaults
                print('PASS: old-style home starts and ignores leftover agent settings')

                call(port, '/configuration/defaults', 'PATCH',
                     {'model': 'opencode-go/deepseek-v4-pro', 'reasoning_effort': 'low', 'security_mode': 'sandbox'})
                defaults = call(port, '/configuration/defaults')
                assert defaults['model'] == 'opencode-go/deepseek-v4-pro' and defaults['reasoning_effort'] == 'low' and \
                    defaults['security_mode'] == 'sandbox', defaults
                profile = (state / 'agents' / 'default.md').read_text()
                assert 'model: opencode-go/deepseek-v4-pro' in profile and 'reasoning_effort: low' in profile, profile
                config = json.loads((state / 'config.json').read_text())
                assert config['provider'] == 'opencode-go' and config['model'] == 'opencode-go/old-model', config
                index = call(port, '/agents')
                assert index['default']['model'] == 'opencode-go/deepseek-v4-pro', index
                tools = index['default']['tools']
                assert tools['bash'] == 'ask' and tools['read_file'] == 'allow', tools
                assert not {'configure', 'set_agent', 'send_message', 'create_subagent', 'update_subagent'} & set(tools), tools
                assert all(agent['name'].lower() != 'default' for agent in index['agents']), index
                document = call(port, '/configuration/documents/agents/Default')
                assert document['agent']['model'] == 'opencode-go/deepseek-v4-pro', document
                print('PASS: PATCH /configuration/defaults writes the Default agent with unchanged shapes')
            finally:
                process.terminate()
                process.wait(timeout=10)
        log = log_path.read_text()
        assert 'Ignored agent settings in config.json' in log and 'default-agent.md' in log, log
        print('PASS: startup warns about leftover agent settings')


if __name__ == '__main__':
    main()
