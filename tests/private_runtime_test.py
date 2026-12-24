#!/usr/bin/env python3
"""The TUI and its runtime are two processes. Whichever dies, the other ends:
no process, socket or lost reply stays behind, and nothing runs twice."""
import fcntl, http.server, json, os, pty, select, signal, struct, subprocess, sys, tempfile, termios, threading, time
from pathlib import Path
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())
prompts = []
streaming = threading.Event()


class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        if 'You generate descriptive conversation titles.' in request.get('system', ''):
            self.wfile.write(b'data: {"type":"text","content":"Private"}\n\ndata: [DONE]\n\n')
            return
        prompts.append(request['messages'][-1]['content'])
        try:
            self.wfile.write(b'data: {"type":"text","content":"FIRST_PART "}\n\n')
            self.wfile.flush()
            time.sleep(3.5)  # Past the draft interval, so the next chunk is saved too.
            self.wfile.write(b'data: {"type":"text","content":"SECOND_PART "}\n\n')
            self.wfile.flush()
            streaming.set()
            time.sleep(15)
        except OSError:
            pass


def alive(pid):
    try:
        return Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()[0] != 'Z' if Path('/proc/self').exists() else not os.kill(pid, 0)
    except (OSError, IndexError):
        return False


def child_of(pid):
    found = subprocess.run(['ps', '-A', '-o', 'pid=,ppid='], capture_output=True, text=True, check=True).stdout.split('\n')
    return [int(line.split()[0]) for line in found if line.split() and line.split()[1] == str(pid)]


def socket_folder(pid):
    """Where the runtime listens; None where the system cannot say."""
    if not Path('/proc/net/unix').exists():
        return None
    inodes = set()
    for fd in Path(f'/proc/{pid}/fd').iterdir():
        try:
            inodes.add(os.readlink(fd))
        except OSError:
            pass
    for line in Path('/proc/net/unix').read_text().splitlines()[1:]:
        fields = line.split()
        if len(fields) > 7 and f'socket:[{fields[6]}]' in inodes and fields[7].endswith('/runtime.sock'):
            return Path(fields[7]).parent
    raise AssertionError('the runtime has no private socket')


def run(how):
    streaming.clear()
    prompts.clear()
    with tempfile.TemporaryDirectory(prefix='nubols-private-') as directory:
        root = Path(directory)
        state = root / 'state'
        state.mkdir()
        provider = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Provider)
        threading.Thread(target=provider.serve_forever, daemon=True).start()
        write_config(state / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock',
                                                        'url': f'http://127.0.0.1:{provider.server_port}/agent'}))
        env = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
        # The terminal's own runtime, not the shared one (shared_runtime_test).
        env.update(HOME=directory, TERM='xterm-256color', NUBOLS_PRIVATE_RUNTIME='1')
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
        process = subprocess.Popen([binary, '--workspace', directory, '--nubols-dir', str(state)],
                                   stdin=slave, stdout=slave, stderr=slave, env=env, start_new_session=True)
        os.close(slave)
        output = bytearray()
        runtime = None

        def until(done, seconds=15):
            deadline = time.monotonic() + seconds
            while not done():
                assert time.monotonic() < deadline, (how, output.decode(errors='replace')[-1500:])
                if select.select([master], [], [], .05)[0]:
                    try:
                        output.extend(os.read(master, 65536))
                    except OSError:
                        time.sleep(.05)

        try:
            until(lambda: b'> ' in output)
            children = child_of(process.pid)
            assert len(children) == 1, children
            runtime = children[0]
            folder = socket_folder(runtime)
            assert folder is None or folder.stat().st_mode & 0o077 == 0, 'only the user can reach it'
            working = how in ('runtime dies', 'terminal dies')
            if working:
                os.write(master, b'PROMPT_ONE\r')
                until(lambda: streaming.is_set() and b'SECOND_PART' in output)
                time.sleep(1)  # The draft is written just after the text is shown.
            if how.startswith('runtime dies'):
                os.kill(runtime, signal.SIGKILL)
                if how == 'runtime dies idle':
                    os.write(master, b'hello\r')  # Its request finds no runtime.
            elif how == 'terminal dies':
                process.kill()
            else:
                os.write(master, b'\x04')
            until(lambda: process.poll() is not None)
            while select.select([master], [], [], .2)[0]:  # What it printed last.
                try:
                    output.extend(os.read(master, 65536))
                except OSError:
                    break
            until(lambda: not alive(runtime))
            until(lambda: folder is None or not folder.exists())
            if how.startswith('runtime dies'):
                assert process.returncode == 1, process.returncode
                assert b'Nubols stopped unexpectedly.' in output, output.decode(errors='replace')[-1500:]
                assert output.count(b'Cannot reach the runtime') <= 1, 'a lost runtime is not asked over and over'
            elif how == 'quit':
                assert process.returncode == 0 and b'Exiting...' in output, output.decode(errors='replace')[-1500:]
            if working:
                saved = ''.join(f.read_text() for f in (state / 'chats').rglob('*') if f.is_file())
                assert 'PROMPT_ONE' in saved and 'SECOND_PART' in saved, (how, saved[-1500:])
                assert len(prompts) == 1, ('an interrupted turn never runs again by itself', prompts)
        finally:
            for pid in (process.pid, runtime):
                if pid and alive(pid):
                    os.kill(pid, signal.SIGKILL)
            process.wait()
            os.close(master)
            provider.shutdown()


for case in ('quit', 'runtime dies', 'runtime dies idle', 'terminal dies'):
    run(case)
print('PASS: quitting, a runtime crash and a terminal crash leave no process or socket, and keep the reply')
