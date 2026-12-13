"""Drive both Nubols processes through a local OpenSSH stand-in."""
import fcntl, json, os, pty, re, select, struct, subprocess, sys, tempfile, termios, time
from pathlib import Path
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix='nubols-connect-') as tmp:
    root = Path(tmp)
    local, remote = root / 'local', root / 'remote'
    project = remote / 'a $project'
    local.mkdir()
    project.mkdir(parents=True)
    state = remote / '.nubols'
    state.mkdir()
    write_config(state / 'config.json', json.dumps({'model_registry_fetch': False, 'security_mode': 'full'}))
    ssh = root / 'ssh'
    ssh.write_text('''#!/usr/bin/env python3
import os, sys
from pathlib import Path
args = sys.argv[1:]
if '-O' in args:
    assert args[args.index('-O') + 1] == 'forward'
    local, remote = args[args.index('-L') + 1].split(':')
    os.symlink(remote, local)
    Path(os.environ['LOG']).write_text(local + '\\n' + remote)
else:
    assert args[-3:-1] == ['--', 'tester@box']
    assert '--ssh-runtime' in args[-1] and '$project' not in args[-1]
    if os.getenv('MISSING'):
        print('NUBOLS_MISSING')
        sys.exit(127)
    os.chdir(os.environ['REMOTE'])
    os.environ['HOME'] = os.getcwd()
    os.execl(os.environ['BIN'], 'nubols', '--ssh-runtime')
''')
    ssh.chmod(0o700)
    env = dict(PATH=str(root) + ':/usr/bin:/bin', HOME=str(local), REMOTE=str(remote), BIN=binary,
               LOG=str(root / 'paths'), TERM='xterm-256color', NUBOLS_MODELS_PREFETCH='0')

    def check(target, expected, missing=False):
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 30, 120, 0, 0))
        proc = subprocess.Popen([binary, 'connect', target, '--workspace', str(project)], cwd=local,
                                env={**env, **({'MISSING': '1'} if missing else {})},
                                stdin=slave, stdout=slave, stderr=slave, start_new_session=True)
        def until(marker, following=b''):
            data = b''
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                if select.select([master], [], [], .05)[0]:
                    data += os.read(master, 65536)
                plain = re.sub(rb'\x1b\[[0-?]*[ -/]*[@-~]', b'', data)
                if marker in plain and following in plain.split(marker, 1)[1]:
                    return data
            raise AssertionError(data[-500:])
        try:
            if expected == 0:
                prompt = f'tester@box {project}'.encode()
                until(prompt, b'\r> ')
                os.write(master, b'!touch proof && echo proof$((1+2))\r')
                until(b'proof3', prompt)
                assert (project / 'proof').exists()
                os.write(master, b'/cwd ..\r')
                until(f'tester@box {remote}'.encode(), b'\r> ')
                os.write(master, b'!touch moved && echo moved$((2+3))\r')
                until(b'moved5', f'tester@box {remote}'.encode())
                assert (remote / 'moved').exists()
                os.write(master, b'/exit\r')
            elif missing:
                output = until(b'https://github.com/Nubols/nubols-agent')
                assert b'curl -fsSL https://nubols.com/install.sh | bash' in output
            assert proc.wait(timeout=10) == expected
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=20)
            os.close(slave)
            os.close(master)

    mismatch = subprocess.run([binary, '--ssh-runtime'], input=b'{"api_version":"unsupported"}\n',
                              capture_output=True, env=env, cwd=local, timeout=5)
    assert mismatch.returncode == 2 and list(json.loads(mismatch.stdout)) == ['api_version']

    check('-oProxyCommand=x@box', 2)
    check('tester@box', 1, missing=True)
    assert not list(local.iterdir())
    check('tester@box', 0)
    assert not (local / '.nubols').exists()
    def manage(*args):
        return subprocess.check_output([binary, 'connections', *args], env=env, cwd=local, text=True)
    assert 'box  tester@box' in manage()
    manage('rename', 'box', 'work')
    assert 'work  tester@box' in manage('list')
    manage('remove', 'work')
    assert 'No saved connections' in manage()
    for path in (root / 'paths').read_text().splitlines():
        assert not Path(path).parent.exists()
    print('PASS: SSH selection, manual installation, remote shell, changed folder and cleanup')
