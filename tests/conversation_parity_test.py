#!/usr/bin/env python3
"""Compare actual terminal rows with normal rendering as the reference."""
import codecs, fcntl, http.server, json, os, pty, select, struct, subprocess, sys, tempfile, termios, threading, time
from pathlib import Path
from rapid_resize_test import Screen
from nubols_home import write_config
binary=str(Path(sys.argv[1]).resolve())
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self,*args):pass
    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        i=self.server.calls;self.server.calls+=1
        text=f'## Heading {i}\n' + 'A wrapped paragraph with `inline code` and Unicode π. '*4 + f'\n\n- Item {i}\n\n```text\ncode {i}\n```\nEND_{i}'
        self.send_response(200);self.send_header('Content-Type','text/event-stream');self.end_headers()
        self.wfile.write(('data: '+json.dumps({'type':'text','content':text})+'\n\ndata: [DONE]\n\n').encode())
views=[]
for enabled in (False,True):
    with tempfile.TemporaryDirectory(prefix='nubols-parity-') as directory:
        root=Path(directory);state=root/'state';(state/'chats').mkdir(parents=True)
        server=http.server.ThreadingHTTPServer(('127.0.0.1',0),Provider);server.calls=0
        threading.Thread(target=server.serve_forever,daemon=True).start()
        write_config(state / 'config.json', json.dumps({'provider':'mock','model':'mock','url':f'http://127.0.0.1:{server.server_port}/agent','conversation_screen':enabled}))
        (state/'chats/parity.json').write_text(json.dumps([{'role':'user','content':'SEED'},{'role':'assistant','content':'SEED_REPLY'}]))
        (state/'chats/parity.session').write_text(json.dumps({'cwd':directory,'project_root':directory,'workspace_root':directory}))
        env={k:v for k,v in os.environ.items() if not k.startswith(('NUBOLS_','LINENOISE_'))};env.update(HOME=directory,TERM='xterm-256color')
        master,slave=pty.openpty();fcntl.ioctl(slave,termios.TIOCSWINSZ,struct.pack('HHHH',120,100,0,0))
        proc=subprocess.Popen([binary,'--continue','--workspace',directory,'--nubols-dir',str(state)],stdin=slave,stdout=slave,stderr=slave,env=env,start_new_session=True);os.close(slave)
        screen=Screen(100,120);output=bytearray();decoder=codecs.getincrementaldecoder('utf-8')(errors='replace')
        def pump():
            while select.select([master],[],[],0)[0]:
                try:chunk=os.read(master,65536)
                except OSError:break
                output.extend(chunk);screen.feed(decoder.decode(chunk))
        def wait(check):
            end=time.monotonic()+20
            while time.monotonic()<end:
                pump()
                if check():return
                assert proc.poll() is None,output[-1000:]
                time.sleep(.01)
            raise AssertionError(screen.paragraphs())
        def send(text):os.write(master,text.encode())
        try:
            wait(lambda:b'Ctrl+Q scope' in output);send('\r');wait(lambda:b'> ' in output)
            for i in range(3):
                turn_start=len(output)
                send(f'WORK_{i}\r')
                wait(lambda:f'END_{i}' in screen.paragraphs() and len(json.loads((state/'chats/parity.json').read_text()))>=4+2*i)
                # Persistence and END can precede the final screen handoff.
                # Wait for it, then for the idle frame, before comparing rows.
                active_begin=output.index(b'\x1b[?1000h',turn_start)
                wait(lambda:b'\x1b[?1000l' in output[active_begin:])
                if enabled:
                    handoff=output.index(b'\x1b[?1000l',active_begin)
                    idle_frame=b'\x1b[?2026h\x1b[?7l\x1b[?25l\x1b[H\x1b[2J'
                    wait(lambda:idle_frame in output[handoff:])
                    idle_start=output.index(idle_frame,handoff)
                    wait(lambda:b'\x1b[?2026l' in output[idle_start:])

                wait(lambda:[line for row in screen.rows if (line:=''.join(row).rstrip())][-1]=='local >')
                if not enabled:
                    handoff=output.index(b'\x1b[?1000l',active_begin)
                    wait(lambda:b'\x1b[?2026l' in output[handoff:])
                    end_handoff=output.index(b'\x1b[?2026l',handoff)+len(b'\x1b[?2026l')
                    handoff_screen=Screen(100,120)
                    handoff_screen.feed(bytes(output[:end_handoff]).decode('utf-8'))
                    assert handoff_screen.col==8 and ''.join(handoff_screen.rows[handoff_screen.row]).startswith('local > '), 'handoff cursor stays after the prompt'

            if enabled:
                send('\x1b[5~'*12);time.sleep(.2);pump()
            lines=[''.join(row).rstrip() for row in screen.rows]
            assert 'END_2' in lines, repr(lines)
            begin=lines.index('local > WORK_0');end=lines.index('END_2')
            view=lines[begin:end+1]
            for i in range(3):assert view.count(f'local > WORK_{i}')==1 and view.count(f'END_{i}')==1,view
            views.append(view)
            send('/config conversation-screen '+('off' if enabled else 'on')+'\r')
            wait(lambda:json.loads((state/'config.json').read_text())['conversation_screen'] is (not enabled))
            # A global setting: the chat keeps no value of its own.
            assert json.loads((state/'chats/parity.session').read_text()).get('conversation_screen') is None
            send('/exit\r');wait(lambda:b'Exiting...' in output);assert proc.wait(timeout=5)==0
            # A fresh process and unnamed chat inherit the saved app default.
            os.close(master)
            master,slave=pty.openpty();fcntl.ioctl(slave,termios.TIOCSWINSZ,struct.pack('HHHH',120,100,0,0))
            output.clear();decoder.reset();screen=Screen(100,120)
            proc=subprocess.Popen([binary,'--workspace',directory,'--nubols-dir',str(state)],stdin=slave,stdout=slave,stderr=slave,env=env,start_new_session=True);os.close(slave)
            wait(lambda:b'\x1b[120;' in output if not enabled else output.endswith(b'\x1b[8C'))
            assert (b'\x1b[?1049h' in output) is (not enabled), 'screen preference survives restart in a new chat'
            send('/exit\r');wait(lambda:b'Exiting...' in output);assert proc.wait(timeout=5)==0
        finally:
            if proc.poll() is None:proc.kill();proc.wait()
            os.close(master);server.shutdown();server.server_close()
assert views[0]==views[1], '\nNORMAL: '+repr(views[0])+'\nPERSISTENT: '+repr(views[1])
print('PASS: normal/persistent transcript parity, prompt/response spacing, unique history and saved screen defaults')
