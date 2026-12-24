#!/usr/bin/env python3
"""Exercise search through a real isolated runtime, without model requests."""
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

with tempfile.TemporaryDirectory(prefix='nubols-search-http-') as directory:
    root = Path(directory)
    state = root / 'state'
    chats = state / 'chats'
    chats.mkdir(parents=True)
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    (state / 'config.json').write_text(json.dumps({'port': port, 'http_token': 'search-test'}))
    (chats / 'redis.json').write_text(json.dumps([{'role': 'assistant', 'content': 'Cache ready at localhost:6379'}]))
    env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    # Not the user's accounts: /usage would ask them for their limits.
    env.update(HOME=directory, NUBOLS_ANTIGRAVITY_CLI=str(root / 'none'))
    base = f'http://127.0.0.1:{port}'
    def request(path, authenticated=True, data=None, method=None):
        headers = {'Authorization': 'Bearer search-test'} if authenticated else {}
        try:
            with urllib.request.urlopen(urllib.request.Request(base + path, headers=headers, data=data, method=method), timeout=3) as response:
                return response.status, json.load(response) if response.status != 204 else None
        except urllib.error.HTTPError as error:
            return error.code, error.read()
    def command(chat, text):
        body = json.dumps({'message': text}).encode()
        headers = {
            'Authorization': 'Bearer search-test',
            'Content-Type': 'application/json',
        }
        with urllib.request.urlopen(urllib.request.Request(
            base + '/chat/' + chat, headers=headers, data=body, method='POST'
        ), timeout=5) as response:
            return response.read().decode()
    with (root / 'runtime.log').open('w') as log:
        process = subprocess.Popen([str(Path(sys.argv[1]).resolve()), '--serve', '--workspace', directory, '--nubols-dir', str(state)], env=env, stdout=log, stderr=log)
        try:
            for _ in range(100):
                try:
                    urllib.request.urlopen(base + '/health/ready', timeout=1).close()
                    break
                except OSError:
                    time.sleep(.05)
            assert request('/chats/search', False)[0] == 401
            assert request('/workspace/files', False)[0] == 401
            assert request('/usage', False)[0] == 401
            assert request('/usage', False, method='DELETE')[0] == 401
            assert request('/usage?days=0')[0] == 400
            assert request('/usage?days=30oops')[0] == 400
            status, statistics = request('/usage?days=7')
            assert status == 200 and statistics['scope'] == 'local' and statistics['rangeDays'] == 7
            assert len(statistics['timeline']) == 7 and statistics['totals']['modelTurns'] == 0
            assert request('/usage', method='DELETE')[0] == 200
            # Sidebar order: empty by default, saved as given, validated, private.
            assert request('/sidebar/order') == (200, {'chats': [], 'projects': []})
            order = {'chats': ['redis', 'other'], 'projects': ['__workspace__', '/w/app']}
            put = lambda body, auth=True: request('/sidebar/order', auth, json.dumps(body).encode(), 'PUT')
            assert put(order, False)[0] == 401 and request('/sidebar/order', False)[0] == 401
            assert put(order) == (200, order) and request('/sidebar/order') == (200, order)
            assert put({'chats': ['ok', 3], 'projects': []})[0] == 400
            assert put({'chats': []})[0] == 400
            assert request('/sidebar/order') == (200, order)
            assert (chats / 'redis.json').exists() and (state / 'config.json').exists()
            (root / 'notes.txt').write_text('hello workspace')
            (root / 'binary.dat').write_bytes(b'\x00\xff')
            (root / 'oversize.txt').write_bytes(b'x' * (2 * 1024 * 1024 + 1))
            (root / 'escape').symlink_to(state, target_is_directory=True)
            (root / 'config-link').symlink_to(state / 'config.json')
            status, listing = request('/workspace/files')
            assert status == 200 and {entry['name'] for entry in listing['entries']} >= {'notes.txt', 'binary.dat'}
            assert 'escape' not in {entry['name'] for entry in listing['entries']}
            assert request('/workspace/file?path=notes.txt')[1]['content'] == 'hello workspace'
            def save(path, content, expected, authenticated=True):
                return request('/workspace/file', authenticated,
                               json.dumps({'path': path, 'content': content,
                                           'expected_content': expected}).encode(), 'PUT')
            assert save('notes.txt', 'edited', 'hello workspace', False)[0] == 401
            assert save('notes.txt', 'edited', 'outdated')[0] == 409
            assert (root / 'notes.txt').read_text() == 'hello workspace'
            assert save('notes.txt', 'edited', 'hello workspace')[1]['content'] == 'edited'
            assert (root / 'notes.txt').read_text() == 'edited'
            assert save('notes.txt', 'stale', 'hello workspace')[0] == 409
            (root / 'other').mkdir()
            (root / 'other' / 'main.cc').write_text('int main() {}\n')
            assert save('other/main.cc', 'int main() { return 0; }\n', 'int main() {}\n')[0] == 200
            assert (root / 'other' / 'main.cc').read_text() == 'int main() { return 0; }\n'
            assert save('config-link', 'bad', '')[0] == 404
            assert save('../state/config.json', 'bad', '')[0] == 400
            assert save('binary.dat', 'bad', '')[0] == 409
            assert save('oversize.txt', 'bad', '')[0] == 413
            assert request('/workspace/file?path=binary.dat')[1]['binary'] is True
            assert request('/workspace/file?path=oversize.txt')[0] == 413
            assert request('/workspace/file?path=config-link')[0] == 404
            assert request('/workspace/files?path=escape')[0] == 404
            assert request('/workspace/file?path=..%2Fstate%2Fconfig.json')[0] == 400
            assert request('/workspace/file?path=%2Fetc%2Fpasswd')[0] == 400
            assert request('/workspace/file?path=%00notes.txt')[0] == 400
            assert request('/workspace/file?path=%FFnotes.txt')[0] == 400
            status, catalog = request('/commands')
            assert status == 200
            names = {item['name'] for item in catalog['commands']}
            assert {'compact', 'context', 'cwd', 'security', 'effort', 'help'} <= names
            assert 'exit' not in names and 'models' not in names
            command_output = command('web-command', '/cwd')
            assert '"type":"command_result"' in command_output and directory in command_output
            stored = json.loads((chats / 'web-command.json').read_text())
            assert [item['role'] for item in stored] == ['user', 'command']
            assert stored[0]['content'] == '/cwd'
            assert stored[0]['command_input'] is True
            cwd_event = next(json.loads(line[6:]) for line in command_output.splitlines()
                             if line.startswith('data: {') and 'command_result' in line)
            assert cwd_event['output'] == stored[1]['output']
            assert cwd_event['output'][0] == {'kind': 'field', 'label': 'Directory', 'values': [directory]}, cwd_event

            def inspect(message, chat='web-command', authenticated=True):
                return request('/chat/' + chat + '/commands/inspect', authenticated,
                               json.dumps({'message': message}).encode())

            original = (chats / 'web-command.json').read_bytes()
            status, snapshot = inspect('/context')
            assert status == 200 and snapshot['data']['messages'] == 2, snapshot
            assert snapshot['output'] == [{'kind': 'context', 'label': '', 'values': []}]
            assert inspect('/cwd') == (200, cwd_event)
            assert inspect('/usage 2d')[1]['data']['days'] == 2
            assert inspect('/config')[1]['data']['hooks']
            assert inspect('/help', authenticated=False)[0] == 401
            assert inspect('/help', chat='missing')[0] == 404
            assert not (chats / 'missing.json').exists()
            for rejected in [None, 42, '', 'help', '/cwd /tmp', '/config hooks off', '/safe *', '/compact',
                             '/agent default', '/unknown', '/help\n/cwd']:
                assert inspect(rejected)[0] == 400, rejected
            assert inspect('/config')[1]['data']['hooks']
            assert (chats / 'web-command.json').read_bytes() == original
            context_output = command('web-command', '/context')
            context_event = next(json.loads(line[6:]) for line in context_output.splitlines()
                                 if line.startswith('data: {') and 'command_result' in line)
            assert context_event['format'] == 'context'
            assert context_event['data']['limit'] > 0
            assert context_event['data']['messages'] >= 2
            assert '\\u001b' not in context_output
            help_output = command('web-command', '/help')
            help_event = next(json.loads(line[6:]) for line in help_output.splitlines()
                              if line.startswith('data: {') and 'command_result' in line)
            assert help_event['format'] == 'help'
            assert help_event['output'][0] == {'kind': 'heading', 'label': 'Commands:', 'values': []}
            assert any(o['kind'] == 'list' and o['label'] == 'cwd' and o['values'] for o in help_event['output'])
            assert inspect('/help') == (200, help_event)
            assert any(item['name'] == 'context' for item in help_event['data']['commands'])
            for text, kind, check in [
                ('/usage 30d', 'usage', lambda data: data['days'] == 30 and len(data['daily']) == 30 and not data['costs']),
                ('/usage costs', 'usage', lambda data: data['days'] == 7 and data['costs']),
                ('/config', 'config', lambda data: not data['token_budget_enabled'] and data['hooks']),
                ('/config token-budget on budget-tokens 50000', 'config', lambda data: data['token_budget_enabled'] and data['token_budget_tokens'] == 50000),
            ]:
                output = command('web-command', text)
                event = next(json.loads(line[6:]) for line in output.splitlines()
                             if line.startswith('data: {') and 'command_result' in line)
                assert event['format'] == kind and check(event['data']), event
                assert event['content'] != 'Command completed.'
                assert json.loads((chats / 'web-command.json').read_text())[-1]['data'] == event['data']
            invalid_usage = command('web-command', '/usage 0d')
            invalid_event = next(json.loads(line[6:]) for line in invalid_usage.splitlines()
                                 if line.startswith('data: {') and 'command_result' in line)
            assert invalid_event['format'] == 'text' and 'Usage: /usage' in invalid_event['content']
            assert invalid_event['output'] == [{'kind': 'text', 'label': invalid_event['content'], 'values': []}]
            assert request('/files/upload?name=cv.pdf', False, b'pdf')[0] == 401
            assert request('/files/upload?name=..%2Fescape', data=b'bad')[0] == 400
            status, upload = request('/files/upload?name=cv.pdf', data=b'%PDF-example')
            assert status == 200, upload
            uploaded = Path(upload['path'])
            assert uploaded.is_relative_to(root / 'attachments')
            assert uploaded.read_bytes() == b'%PDF-example'
            assert uploaded.stat().st_mode & 0o777 == 0o600
            assert request('/files/upload?name=empty', data=b'')[0] == 413
            from urllib.parse import quote
            delete_path = '/files/attachment?path=' + quote(str(uploaded))
            assert request(delete_path, False, method='DELETE')[0] == 401
            assert request(delete_path, method='DELETE')[0] == 204
            assert not uploaded.exists()
            assert request('/files/upload?name=cv.pdf&cwd=/tmp', data=b'bad')[0] == 409
            project = root / 'project'
            project.mkdir()
            status, result = request('/files/upload?name=cv.pdf&cwd=project', data=b'project pdf')
            assert status == 200 and Path(result['path']).parent == project / 'attachments'
            assert request('/files/attachment?path=' + quote(str(state / 'config.json')), method='DELETE')[0] == 400
            quota_file = root / 'attachments' / 'quota-test'
            with quota_file.open('wb') as handle:
                handle.truncate(25 * 1024 * 1024)
            assert request('/files/upload?name=over-quota.pdf', data=b'bad')[0] == 413
            quota_file.unlink()
            (root / 'attachments').rmdir()
            (root / 'attachments').symlink_to(state, target_is_directory=True)
            assert request('/files/upload?name=escape.pdf', data=b'bad')[0] == 409
            (root / 'attachments').unlink()
            status, result = request('/chats/search?q=cache%20ready&limit=1&offset=0')
            assert status == 200 and result['total'] == 1 and result['chats'][0]['name'] == 'redis', result
            assert request('/chats/search?q=none')[1]['total'] == 0
            for invalid in ['limit=0', 'limit=101', 'offset=-1', 'offset=abc', 'offset=999999999999999', 'q=' + 'a' * 513]:
                assert request('/chats/search?' + invalid)[0] == 400, invalid
            (chats / 'redis.json').write_text(json.dumps([{'role': 'user', 'content': 'PostgreSQL ready'}]))
            assert request('/chats/search?q=cache')[1]['total'] == 0
            assert request('/chats/search?q=postgresql')[1]['total'] == 1
            (chats / 'redis.json').unlink()
            (chats / 'web-command.json').unlink()
            assert request('/chats/search')[1]['total_chats'] == 0

            def seed(name, age, cwd=None, parent=None):
                path = chats / (name + '.json')
                path.write_text('[]')
                os.utime(path, (age, age))
                if cwd is not None:
                    settings = {'cwd': str(cwd), 'project_root': directory}
                    if parent:
                        settings.update(kind='subagent', parent_chat=parent)
                    (chats / (name + '.session')).write_text(json.dumps(settings))

            seed('legacy', 50)
            seed('outside', 40, root.parent)
            seed('child', 30, root.parent, 'local')
            seed('local', 20, root)
            seed('missing', 10, root / 'missing')
            select = '/chats?view=selection&saved=true&current=missing'
            status, selection = request(select + '&scope=project&order=recent')
            rows = selection['chats']
            assert status == 200 and [row['name'] for row in rows] == ['local', 'child', 'missing'], rows
            assert rows[0]['directory_available'] and rows[1]['depth'] == 1
            assert rows[2]['active'] and rows[2]['directory_known'] and not rows[2]['directory_available']
            assert request(select + '&scope=project')[1]['chats'][0]['name'] == 'missing'
            rows = request(select + '&order=recent')[1]['chats']
            assert rows[0]['name'] == 'legacy' and not rows[0]['directory_known'], rows
            assert any(row['name'] == 'outside' for row in rows)
            assert not (chats / 'legacy.session').exists()
            assert all('directory_known' not in row for row in request('/chats')[1]['chats'])
            assert request(select + '&scope=bad')[0] == 400
            assert request(select + '&details=maybe')[0] == 400
            full = request(select + '&order=recent')[1]
            brief = request(select + '&order=recent&details=false')[1]
            assert full['runtime_project'] == brief['runtime_project'] == directory
            assert [row['name'] for row in brief['chats']] == [row['name'] for row in full['chats']]
            assert all('sources' in row for row in full['chats']) and not any('sources' in row for row in brief['chats'])
            assert request('/chat/absent/resume', data=b'{}')[0] == 404
            assert request('/chat/missing/resume', data=b'{}')[0] == 409
            assert request('/chat/legacy/resume', False, data=b'{}')[0] == 401
            status, resumed = request('/chat/legacy/resume', data=b'{}')
            assert status == 200 and resumed == {'chat': 'legacy', 'cwd': directory, 'legacy': True}, resumed
            assert request('/chat/legacy/resume', data=b'{}')[1]['legacy'] is False
            assert (chats / 'legacy.json').read_text() == '[]'

            # Fork through the latest reply; delete can report an unknown chat.
            latest = json.dumps({'through_message': 'latest'}).encode()
            assert request('/chat/local/fork', data=latest)[0] == 400
            assert request('/chat/local/fork', data=b'{"through_message": "newest"}')[0] == 400
            (chats / 'local.json').write_text(json.dumps([
                {'role': 'user', 'content': 'one'}, {'role': 'assistant', 'content': 'two'}, {'role': 'user', 'content': 'three'}]))
            status, fork = request('/chat/local/fork', data=latest)
            assert status == 201 and fork == {'chat': 'local fork', 'source': 'local'}, fork
            assert [row['content'] for row in json.loads((chats / 'local fork.json').read_text())] == ['one', 'two']
            assert request('/chat/local%20fork?strict=true', method='DELETE')[0] == 204
            assert request('/chat/local%20fork?strict=true', method='DELETE')[0] == 404
            assert request('/chat/local%20fork', method='DELETE')[0] == 204

            print('PASS: authenticated HTTP search, validation, updates and deletion')
        finally:
            process.terminate()
            process.wait(timeout=10)
