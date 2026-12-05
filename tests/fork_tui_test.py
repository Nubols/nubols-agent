#!/usr/bin/env python3
"""Exercise /fork in an isolated real TUI; no provider requests are needed."""
import fcntl
import json
import os
from pathlib import Path
import pty
import select
import struct
import subprocess
import sys
import tempfile
import termios
import time
from nubols_home import write_config

with tempfile.TemporaryDirectory(prefix='nubols-fork-tui-') as directory:
    root = Path(directory)
    state = root/'state'
    chats = state/'chats'
    chats.mkdir(parents=True)
    project = root/'project'
    project.mkdir()
    write_config(state / 'config.json', json.dumps({'provider':'mock','model':'mock-model','url':'http://127.0.0.1:1/agent'}))
    messages = [{'role':'user','content':'first'}, {'role':'assistant','content':'first reply'},
                {'role':'user','content':'second'}, {'role':'assistant','content':'latest reply'},
                {'role':'user','content':'unanswered after latest reply'}]
    (chats/'profile.json').write_text(json.dumps(messages))
    (chats/'profile.session').write_text(json.dumps({'cwd':str(project),'workspace_root':directory,'project_root':str(project),'display_name':'My chat','security_mode':'sandbox'}))
    env = {key:value for key,value in os.environ.items() if not key.startswith('NUBOLS_')}
    env.update(HOME=directory, TERM='xterm-256color')
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH',24,100,0,0))
    process = subprocess.Popen([str(Path(sys.argv[1]).resolve()), '--continue', '--workspace', directory, '--nubols-dir', str(state)], env=env, stdin=slave, stdout=slave, stderr=slave)
    os.close(slave)
    output = bytearray()
    def wait_for(condition):
        deadline = time.monotonic()+7
        while time.monotonic() < deadline:
            while select.select([master], [], [], 0)[0]:
                try: output.extend(os.read(master,65536))
                except OSError: break
            if condition(): return
            assert process.poll() is None, output.decode(errors='replace')
            time.sleep(.02)
        raise AssertionError(output.decode(errors='replace'))
    try:
        wait_for(lambda: b'Ctrl+Q scope' in output)
        os.write(master,b'\r')
        wait_for(lambda: b'\x1b[?2004h' in output)
        os.write(master,b'/fork\r')
        wait_for(lambda: (chats/'profile fork.json').exists())
        fork = json.loads((chats/'profile fork.json').read_text())
        assert fork == messages[:4], fork
        assert json.loads((chats/'profile.json').read_text()) == messages
        assert json.loads((chats/'profile fork.session').read_text())['cwd'] == str(project)
        os.write(master,b'/fork\r')
        wait_for(lambda: (chats/'profile fork fork.json').exists())
        assert json.loads((chats/'profile fork fork.json').read_text()) == messages[:4]
        os.write(master,b'/exit\r')
        wait_for(lambda: process.poll() is not None)
        assert process.returncode == 0
        print('PASS: TUI forks at latest assistant, preserves source, and switches to fork')
    finally:
        if process.poll() is None: process.kill(); process.wait(timeout=5)
        os.close(master)
