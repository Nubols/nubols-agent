#!/usr/bin/env python3
"""TUI titles use a parallel model request; failed requests keep the fallback."""
import fcntl, http.server, json, os, pty, select, struct, subprocess, sys, tempfile, termios, threading, time
from pathlib import Path
from nubols_home import write_config
binary = str(Path(sys.argv[1]).resolve())
for fail in (False, True):
    title_started = threading.Event()
    answer_started = threading.Event()
    requests = []
    class Provider(http.server.BaseHTTPRequestHandler):
        def log_message(self, *_): pass
        def do_POST(self):
            req = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            requests.append(req)
            title = 'You generate descriptive conversation titles.' in req.get('system', '')
            if title:
                title_started.set()
                assert answer_started.wait(5), 'title must not block the main request'
                if fail:
                    self.send_error(400, 'title unavailable'); return
                text = 'Compare Python 3.12 and 3.14'
            else:
                answer_started.set()
                assert title_started.wait(5), 'title request runs concurrently'
                text = 'ANSWER_READY'
                time.sleep(.3)
            self.send_response(200)
            self.send_header('Content-Type','text/event-stream'); self.end_headers()
            for event in [{'type':'text','content':text}, {'type':'usage','usage':{'input_tokens':10,'output_tokens':5}}]:
                self.wfile.write(('data: '+json.dumps(event)+'\n\n').encode()); self.wfile.flush()
            self.wfile.write(b'data: [DONE]\n\n'); self.wfile.flush()
    server = http.server.ThreadingHTTPServer(('127.0.0.1',0),Provider)
    thread = threading.Thread(target=server.serve_forever,daemon=True); thread.start()
    with tempfile.TemporaryDirectory(prefix='nubols-title-') as temp:
        root=Path(temp); state=root/'state'; (state/'chats').mkdir(parents=True)
        write_config(state / 'config.json', json.dumps({'provider':'mock','model':'mock-model','url':f'http://127.0.0.1:{server.server_port}/agent'}))
        env={k:v for k,v in os.environ.items() if not k.startswith('NUBOLS_')}
        env.update(HOME=temp,TERM='xterm-256color',NUBOLS_OPENCODE_GO_BASE_URL='http://127.0.0.1:1')
        master,slave=pty.openpty()
        fcntl.ioctl(slave,termios.TIOCSWINSZ,struct.pack('HHHH',30,120,0,0))
        proc=subprocess.Popen([binary,'--workspace',temp,'--nubols-dir',str(state)],stdin=slave,stdout=slave,stderr=slave,env=env)
        os.close(slave); output=bytearray()
        def wait(predicate):
            deadline=time.monotonic()+15
            while time.monotonic()<deadline:
                while select.select([master],[],[],0)[0]:
                    try: output.extend(os.read(master,65536))
                    except OSError: break
                if predicate(): return
                assert proc.poll() is None,output[-1500:]
                time.sleep(.01)
            raise AssertionError(output[-2000:])
        try:
            wait(lambda:b'> ' in output)
            os.write(master,b'I would like to understand why Python 3.12 differs from 3.14\r')
            wait(lambda:b'ANSWER_READY' in output)
            time.sleep(.2); os.write(master,b'/cwd\r')
            expected='I_would_like_to_understand_why' if fail else 'Compare_Python_3.12_and_3.14'
            wait(lambda:(state/'chats'/f'{expected}.session').exists())
            data=json.loads((state/'chats'/f'{expected}.json').read_text())
            assert any(m.get('role')=='assistant' and 'ANSWER_READY' in m.get('content','') for m in data)
            assert len(list((state/'chats').glob('*.json')))==1
            def title_recorded():
                doc=json.loads((state/'chats'/f'{expected}.session').read_text())
                return any(x.get('purpose')=='title' for x in doc.get('llm_request_log',[]))
            wait(title_recorded)
            doc=json.loads((state/'chats'/f'{expected}.session').read_text())
            logs=[x for x in doc.get('llm_request_log',[]) if x.get('purpose')=='title']
            assert len(logs)==1 and logs[0]['status']==('fallback' if fail else 'success'),doc
            assert len(requests)==2,requests
            assert b'Chat history changed in another writer' not in output, 'own checkpoints must advance the TUI revision'
            os.write(master,b'/exit\r'); proc.wait(timeout=5)
        finally:
            if proc.poll() is None: proc.kill(); proc.wait()
            os.close(master)
    server.shutdown(); server.server_close()
print('PASS: parallel generated TUI titles, persisted filenames/ledger, and API-error fallback')
