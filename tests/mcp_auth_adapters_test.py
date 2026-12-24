#!/usr/bin/env python3
"""Exercise MCP OAuth adapters through a real runtime and terminal."""
import fcntl
import http.server
import json
import os
from pathlib import Path
import pty
import re
import select
import socket
import struct
import subprocess
import sys
import termios
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from nubols_home import temporary_home

binary = str(Path(sys.argv[1]).resolve())
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def reply(self, body, status=200):
        data = json.dumps(body).encode()
        self.send_response(status); self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data))); self.end_headers(); self.wfile.write(data)
    def do_GET(self):
        if self.path.startswith('/.well-known/oauth-protected-resource'):
            self.reply({'resource': origin+'/mcp', 'authorization_servers': [origin], 'scopes_supported':['read']})
        elif self.path == '/.well-known/oauth-authorization-server':
            self.reply({'issuer':origin, 'authorization_endpoint':origin+'/authorize',
                'token_endpoint':origin+'/token', 'registration_endpoint':origin+'/register',
                'code_challenge_methods_supported':['S256']})
        else: self.reply({},404)
    def do_POST(self):
        data = self.rfile.read(int(self.headers.get('Content-Length',0)))
        if self.path == '/register': self.reply({'client_id':'test-client'})
        elif self.path == '/token':
            args = urllib.parse.parse_qs(data.decode())
            assert args['resource'] == [origin+'/mcp'] and args.get('code_verifier')
            self.reply({'access_token':'private-access', 'token_type':'Bearer', 'expires_in':3600})
        else:
            if self.headers.get('Authorization') != 'Bearer private-access':
                self.reply({},401); return
            request = json.loads(data)
            method = request['method']
            result = {'protocolVersion':'2024-11-05','capabilities':{},'serverInfo':{'name':'fixture','version':'1'}} if method == 'initialize' else {'tools':[]}
            self.reply({'jsonrpc':'2.0','id':request.get('id'), 'result':result})
server = http.server.ThreadingHTTPServer(('127.0.0.1',0),Provider)
origin = 'http://127.0.0.1:'+str(server.server_port)
thread = threading.Thread(target=server.serve_forever); thread.start()
try:
    with temporary_home('nubols-auth-adapters-') as directory:
        root=Path(directory); state=root/'state'; state.mkdir()
        with socket.socket() as sock:
            sock.bind(('127.0.0.1',0)); port=sock.getsockname()[1]
        (state/'config.json').write_text(json.dumps({'port':port,'http_token':'adapter-test'}))
        (state/'mcp.json').write_text(json.dumps({'excluded':['fixture'], 'servers':[{'name':'fixture','url':origin+'/mcp'}]}))
        env={k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}
        # Sign-in opens a browser: record the URL rather than launching one.
        programs=Path(directory)/'bin'; programs.mkdir(); opened=Path(directory)/'opened'
        (programs/'xdg-open').write_text(f'#!/bin/sh\nprintf %s "$1" > {opened}\n'); (programs/'xdg-open').chmod(0o755)
        env.update(HOME=directory,TERM='xterm-256color',PATH=f'{programs}:{os.environ["PATH"]}')
        base='http://127.0.0.1:'+str(port)
        def post(path, body, auth=True):
            headers={'Content-Type':'application/json'}
            if auth: headers['Authorization']='Bearer adapter-test'
            try:
                with urllib.request.urlopen(urllib.request.Request(base+path,data=json.dumps(body).encode(),headers=headers),timeout=5) as response:
                    return response.status,json.load(response)
            except urllib.error.HTTPError as error: return error.code,error.read()
        with (root/'http.log').open('w') as log:
            process=subprocess.Popen([binary,'--serve','--workspace',directory,'--nubols-dir',str(state)],env=env,stdout=log,stderr=log)
            try:
                for _ in range(100):
                    try: urllib.request.urlopen(base+'/health/ready',timeout=1).close(); break
                    except OSError: time.sleep(.05)
                assert post('/mcps/fixture/auth',{'redirect_uri':origin+'/callback'},False)[0]==401
                assert post('/mcps/auth/callback',{'state':'bad','code':'code'},False)[0]==401
                project=root/'project'; (project/'.nubols').mkdir(parents=True)
                (project/'.nubols/mcp.json').write_text(json.dumps({'servers':[{'name':'project-only','url':origin+'/mcp'}]}))
                (state/'chats').mkdir(exist_ok=True)
                (state/'chats/project.json').write_text('[]')
                (state/'chats/project.session').write_text(json.dumps({'cwd':str(project)}))
                def catalog(path):
                    with urllib.request.urlopen(urllib.request.Request(base+path,headers={'Authorization':'Bearer adapter-test'}),timeout=5) as response:
                        return json.load(response)
                assert {entry['name'] for entry in catalog('/mcps?chat=project')['mcps']} == {'fixture','project-only'}
                assert 'project-only' not in {entry['name'] for entry in catalog('/mcps')['mcps']}
                assert any(source['kind']=='mcps' and source['name']=='project-only' for source in catalog('/capabilities?chat=project')['sources'])
                assert post('/mcps/project-only/auth',{'redirect_uri':origin+'/callback'})[0]==404
                scoped_status,scoped_flow=post('/mcps/project-only/auth',{'redirect_uri':origin+'/callback','chat':'project'})
                assert scoped_status==200,scoped_flow
                assert post('/mcps/auth/callback',{'state':scoped_flow['state'],'error':'cancelled'})[0]==200
                status,event=post('/mcps/fixture/auth',{'redirect_uri':origin+'/callback'})
                assert status==200,event
                assert 'private-access' not in json.dumps(event)
                assert post('/mcps/auth/callback',{'state':event['state'],'code':'code'})[0]==200
                assert post('/mcps/auth/callback',{'state':event['state'],'code':'code'})[0]==400
            finally:
                process.terminate(); process.wait(timeout=10)
        master,slave=pty.openpty()
        fcntl.ioctl(slave,termios.TIOCSWINSZ,struct.pack('HHHH',30,160,0,0))
        process=subprocess.Popen([binary,'--workspace',directory,'--nubols-dir',str(state)],env=env,stdin=slave,stdout=slave,stderr=slave,start_new_session=True)
        os.close(slave); output=bytearray()
        def wait(predicate):
            deadline=time.monotonic()+10
            while time.monotonic()<deadline:
                if select.select([master],[],[],.05)[0]:
                    try: output.extend(os.read(master,65536))
                    except OSError: break
                if predicate(): return
                assert process.poll() is None,output[-1000:]
            raise AssertionError(output[-2000:])
        try:
            wait(lambda: output.endswith(b'\x1b[2C'))
            os.write(master,b'/mcps auth fixture\r')
            wait(lambda:b'Waiting for authorization' in output)
            wait(lambda:opened.exists() and '/authorize?' in opened.read_text())
            url=re.search(rb'http://127\.0\.0\.1:[0-9]+/authorize[^\r\n\x1b ]+',output).group().decode()
            params=urllib.parse.parse_qs(urllib.parse.urlsplit(url).query)
            callback=params['redirect_uri'][0]+'?'+urllib.parse.urlencode({'state':params['state'][0],'code':'code'})
            urllib.request.urlopen(callback,timeout=5).close()
            wait(lambda:b'MCP authorized: fixture' in output and output.endswith(b'\x1b[2C'))
            begin=len(output); os.write(master,b'/mcps auth fixture\r')
            wait(lambda:b'Waiting for authorization' in output[begin:])
            os.write(master,b'\x03')
            wait(lambda:b'MCP login cancelled' in output[begin:] and output.endswith(b'\x1b[2C'))
        finally:
            os.write(master,b'/exit\r')
            try: process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill(); process.wait(timeout=5)
            os.close(master)
    print('PASS: authenticated HTTP OAuth start/callback/replay and TUI login/cancellation')
finally:
    server.shutdown(); thread.join(); server.server_close()
