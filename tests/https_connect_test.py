"""An isolated HTTPS reverse proxy in front of a real authenticated runtime."""
import asyncio, fcntl, json, os, pty, re, secrets, socket, ssl, struct, subprocess, sys, tempfile, termios
from pathlib import Path
from nubols_home import write_config

binary = str(Path(sys.argv[1]).resolve())


async def test(root):
    local, remote = root / 'local', root / 'remote'
    local.mkdir()
    remote.mkdir()
    cert, key = root / 'test.crt', root / 'test.key'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                    '-keyout', str(key), '-out', str(cert), '-subj', '/CN=localhost',
                    '-addext', 'subjectAltName=DNS:localhost'], check=True, stderr=subprocess.DEVNULL)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]

    async def proxy(reader, writer):
        first = await reader.readline()
        if first.startswith(b'POST /api/workspaces/device/'):
            headers = await reader.readuntil(b'\r\n\r\n')
            body = json.loads(await reader.readexactly(int(re.search(rb'content-length: *(\d+)', headers.lower())[1])))
            assert b'authorization:' not in headers.lower()
            if b'/start ' in first and body == {'client': 'terminal'}:
                result = {'device_code': 'private-poll', 'user_code': 'ABCD-EFGH'}
            elif b'/token ' in first and body == {'device_code': 'private-poll'}:
                result = {'workspace_id': 'example', 'access_token': 'nubols_device_' + token}
            else:
                raise AssertionError('unexpected sign-in request')
            writer.write(b'HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n' + json.dumps(result).encode())
            await writer.drain()
            writer.close()
            return
        upstream, out = await asyncio.open_connection('127.0.0.1', port)
        cloud_proxy = b'/api/workspaces/example/runtime/' in first
        if cloud_proxy:
            headers = await reader.readuntil(b'\r\n\r\n')
            assert b'Bearer nubols_device_' + token.encode() in headers
            out.write(first.replace(b'/api/workspaces/example/runtime/', b'/') + headers.replace(b'Bearer nubols_device_', b'Bearer '))
        else:
            out.write(first)
        async def copy(src, dest, rewrite=False):
            try:
                while data := await src.read(65536):
                    if rewrite:
                        data = data.replace(b'/api/workspaces/example/runtime/', b'/').replace(b'Bearer nubols_device_', b'Bearer ')
                    dest.write(data)
                    await dest.drain()
            except ConnectionError:
                pass
            finally:
                dest.close()
        await asyncio.gather(copy(reader, out, cloud_proxy), copy(upstream, writer))

    async def provider(reader, writer):
        headers = await reader.readuntil(b'\r\n\r\n')
        await reader.readexactly(int(re.search(rb'content-length: *(\d+)', headers.lower())[1]))
        writer.write(b'HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n'
                     b'data: {"type":"text","content":"HTTPS_ANSWER"}\n\ndata: [DONE]\n\n')
        await writer.drain()
        writer.close()

    token = secrets.token_hex(18)
    clean = {k: v for k, v in os.environ.items() if not k.startswith('NUBOLS_')}
    env = dict(clean, HOME=str(local), TERM='xterm-256color', SSL_CERT_FILE=str(cert),
               NO_PROXY='localhost,127.0.0.1', no_proxy='localhost,127.0.0.1', NUBOLS_MODELS_FETCH='0', NUBOLS_MODELS_PREFETCH='0')
    async with await asyncio.start_server(proxy, '127.0.0.1', 0, ssl=tls) as front, \
               await asyncio.start_server(provider, '127.0.0.1', 0) as model:
        address = 'https://localhost:' + str(front.sockets[0].getsockname()[1])
        write_config(remote / 'config.json', json.dumps({'model': 'mock-model', 'provider': 'mock',
                     'url': 'http://127.0.0.1:%d/agent' % model.sockets[0].getsockname()[1]}))
        server = await asyncio.create_subprocess_exec(binary, '--serve', '--workspace', str(remote), '--nubols-dir', str(remote),
            cwd=remote, env=dict(env, HOME=str(remote), NUBOLS_HTTP_PORT=str(port), NUBOLS_HTTP_TOKEN=token),
            stdout=-3, stderr=-3)

        async def connect(destination, secret, trusted=True, switch=False):
            fd, slave = pty.openpty()
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 30, 120, 0, 0))
            os.set_blocking(fd, False)
            args = [binary, 'connect', destination]
            if switch:
                args = [binary]
            proc = await asyncio.create_subprocess_exec(*args, cwd=local, stdin=slave, stdout=slave, stderr=slave,
                env=env if trusted else {k: v for k, v in env.items() if k != 'SSL_CERT_FILE'})
            async def wait(marker, following=''):
                output = b''
                for _ in range(500):
                    await asyncio.sleep(.02)
                    try:
                        output += os.read(fd, 65536)
                    except BlockingIOError:
                        pass
                    text = re.sub(rb'\x1b\[[0-?]*[ -/]*[@-~]', b'', output).decode(errors='replace')
                    assert secret not in text, 'token echoed'
                    if marker in text and following in text.split(marker, 1)[1]:
                        return
                raise AssertionError((marker, text[-350:]))
            try:
                if switch:
                    await wait('> ')
                    os.write(fd, b'/connect localhost\r')
                    await wait('Connections')
                    os.write(fd, b'\r')
                if destination == 'cloud':
                    await wait('ABCD-EFGH')
                else:
                    await wait('Runtime token: ')
                    os.write(fd, secret.encode() + b'\r')
                if not trusted or secret != token:
                    assert await asyncio.wait_for(proc.wait(), 10) == 1
                    assert not (local / '.config').exists()
                    return
                if switch:
                    await wait('\r> ')
                    os.write(fd, b'/new localhost\r')
                await wait(('Cloud' if destination == 'cloud' else address) + ' ' + str(remote), '\r> ')
                os.write(fd, b'hello\r')
                await wait('HTTPS_ANSWER')
                await asyncio.sleep(.4)
                if switch:
                    os.write(fd, b'/chats\r')
                    await wait('Runtime localhost (2/2)')
                    os.write(fd, b'\x1b[D')
                    await wait('Runtime Local (1/2)')
                    os.write(fd, b'\r')
                    await wait('\r> ')
                    os.write(fd, b'/chats\r')
                    await wait('Runtime Local (1/2)')
                    os.write(fd, b'\x1b[C')
                    await wait('Runtime localhost (2/2)')
                    os.write(fd, b'\r')
                    await wait(address + ' ' + str(remote), '\r> ')
                    os.write(fd, b'/connect localhost\r')
                    await wait('Ctrl+D toggle connection')
                    os.write(fd, b'\x04')
                    await wait('Disconnected localhost')
                    os.write(fd, b'\x1b')
                    await wait('\r> ')
                os.write(fd, b'/exit\r')
                assert await asyncio.wait_for(proc.wait(), 10) == 0
            finally:
                if proc.returncode is None:
                    proc.kill()
                    await proc.wait()
                os.close(slave)
                os.close(fd)
        try:
            for _ in range(100):
                try:
                    _, writer = await asyncio.open_connection('127.0.0.1', port)
                    writer.close()
                    break
                except OSError:
                    await asyncio.sleep(.05)
            await connect(address, token, False)
            await connect(address, 'wrong-token')
            await connect(address, token)
            saved = local / '.config/nubols/connections/localhost.json'
            assert json.loads(saved.read_text()) == {'address': address, 'workspace': ''}
            assert saved.stat().st_mode & 0o077 == 0
            await connect('localhost', token)
            await connect('localhost', token, switch=True)
            env['NUBOLS_CLOUD_URL'] = address
            await connect('cloud', token)
            cloud_file = local / '.config/nubols/cloud.json'
            assert cloud_file.exists() and cloud_file.stat().st_mode & 0o077 == 0
            assert all(token.encode() not in path.read_bytes() for path in local.rglob('*') if path.is_file() and path != cloud_file)
        finally:
            server.terminate()
            await asyncio.wait_for(server.wait(), 20)


with tempfile.TemporaryDirectory(prefix='nubols-https-') as tmp:
    asyncio.run(test(Path(tmp)))
print('PASS: certificate and token checks, streaming, saved name and /connect')
