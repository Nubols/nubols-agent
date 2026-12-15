#!/usr/bin/env python3
"""Persistent alternate screen behavior and matched-workload RSS sampling."""
import codecs, fcntl, http.server, json, os, pty, re, select, struct, subprocess, sys, tempfile, termios, threading, time
from pathlib import Path
from rapid_resize_test import Screen
from nubols_home import write_config
class Provider(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        self.send_response(200); self.send_header('Content-Type','text/event-stream'); self.end_headers()
        text = ''.join('WORK_ROW_%04d some representative terminal output\n' % i for i in range(400)) + 'WORK_DONE\n'
        self.wfile.write(('data: ' + json.dumps({'type':'text','content':text}) + '\n\ndata: [DONE]\n\n').encode()); self.wfile.flush()
binary=str(Path(sys.argv[1]).resolve())
profile='--profile' in sys.argv
samples=[]
for enabled in ([False,True]*3 if profile else [True]):
    with tempfile.TemporaryDirectory(prefix='nubols-conversation-') as directory:
        root=Path(directory); state=root/'state'; (state/'chats').mkdir(parents=True)
        server=http.server.ThreadingHTTPServer(('127.0.0.1',0),Provider)
        threading.Thread(target=server.serve_forever,daemon=True).start()
        write_config(state / 'config.json', json.dumps({'provider':'mock','model':'mock','url':f'http://127.0.0.1:{server.server_port}/agent','conversation_screen':enabled}))
        seed=[]
        for i in range(60): seed += [{'role':'user','content':f'SEED_{i}'},{'role':'assistant','content':f'SEED_REPLY_{i}\n' + 'some representative saved conversation text\n'*12}]
        (state/'chats/profile.json').write_text(json.dumps(seed))
        (state/'chats/profile.session').write_text(json.dumps({'cwd':directory,'project_root':directory,'workspace_root':directory}))
        env={k:v for k,v in os.environ.items() if not k.startswith(('NUBOLS_','LINENOISE_'))};env.update(HOME=directory,TERM='xterm-256color')
        master,slave=pty.openpty();fcntl.ioctl(slave,termios.TIOCSWINSZ,struct.pack('HHHH',24,100,0,0))
        proc=subprocess.Popen([binary,'--continue','--workspace',directory,'--nubols-dir',str(state)],stdin=slave,stdout=slave,stderr=slave,env=env,start_new_session=True);os.close(slave)
        output=bytearray();screen=Screen(100,24)
        decoder=codecs.getincrementaldecoder('utf-8')(errors='replace')
        def pump():
            while select.select([master],[],[],0)[0]:
                try:
                    chunk=os.read(master,65536);output.extend(chunk);screen.feed(decoder.decode(chunk))
                except OSError: break
        def wait(predicate):
            end=time.monotonic()+20
            while time.monotonic()<end:
                pump()
                if predicate(): return
                assert proc.poll() is None,output[-1000:]
                time.sleep(.01)
            raise AssertionError(output[-2000:])
        def send(value):os.write(master,value.encode() if isinstance(value,str) else value)
        def rss():return next(int(l.split()[1]) for l in Path(f'/proc/{proc.pid}/status').read_text().splitlines() if l.startswith('VmRSS:'))
        def done():
            try:return any(m.get('role')=='assistant' and 'WORK_DONE' in m.get('content','') for m in json.loads((state/'chats/profile.json').read_text()))
            except (OSError,json.JSONDecodeError):return False
        try:
            wait(lambda:b'Ctrl+Q scope' in output);send('\r')
            wait(lambda:b'\x1b[24;' in output if enabled else output.endswith(b'\x1b[2C'))
            time.sleep(.2);pump();start_rss=rss()
            if enabled:
                assert b'\x1b[0m> ' in output and b'\x1b[38;5;244m> ' not in output, 'prompt uses the normal terminal foreground'
                assert output.count(b'\x1b[?1049h')==1 and b'\x1b[?1049l' not in output
                send('idle-draft');wait(lambda:'> idle-draft' in screen.paragraphs())
                begin=len(output);send(b'\x1b[5~'*4);wait(lambda:len(output)>begin and '> idle-draft' not in screen.paragraphs())
                send('x');wait(lambda:'> idle-draftx' in screen.paragraphs())
                send(b'\x15')
                assert b'\x1b[?1049l' not in output, 'idle scrolling stays in the alternate screen'
                send(b'\x1b[6~'*100)
            send('WORK\r');wait(done)
            if enabled: send(b'\x1b[6~'*100)
            wait(lambda:b'WORK_DONE' in output)
            time.sleep(.5);pump();after_rss=rss()
            if enabled:
                assert output.count(b'\x1b[?1049h')==1 and b'\x1b[?1049l' not in output, 'no buffer switch across turn completion'
                handoff=b'\x1b[?2026h\x1b[?1002l\x1b[?1000l\x1b[?1006l\x1b[0m\x1b[?7h\x1b[?25h'
                commits=[part.split(b'\x1b[?2026l',1)[0] for part in bytes(output).split(handoff)[1:]]
                assert commits and all(b'WORK_ROW_' not in part for part in commits), 'completion preserves the frame instead of replaying/scrolling away the response'
                send('/config\r');wait(lambda:'Full conversation screen' in screen.paragraphs())
                send(b'\x1b')
                wait(lambda:len(screen.rows)>23 and ''.join(screen.rows[23]).strip()=='>' and 'Full conversation screen' not in screen.paragraphs())
                lines=[''.join(row).rstrip() for row in screen.rows[:24]]
                assert lines[20:24] == ['> /config', '', '~ · Mock · Medium', '>'], ('one blank row before the prompt header',lines)
                begin=len(output);send('draft\x1b\rsecond');wait(lambda:b'draft\r\r\nsecond' in output[begin:] or b'second' in output[begin:])
                fcntl.ioctl(master,termios.TIOCSWINSZ,struct.pack('HHHH',12,50,0,0));wait(lambda:b'\x1b[12;' in output[begin:])
                # Ctrl-U deletes one line, then the newline before it: three clear 'draft\nsecond'.
                send(b'\x15\x15\x15')
                fcntl.ioctl(master,termios.TIOCSWINSZ,struct.pack('HHHH',24,100,0,0))
                previous_enters=output.count(b'\x1b[?1049h')
                send('!printf SHELL_MODE_OK\r');wait(lambda:output.count(b'\x1b[?1049h')>previous_enters)
                assert b'SHELL_MODE_OK' in output, 'shell terminal handoff restores the conversation view'
                send('/config\r');wait(lambda:b'Full conversation screen' in output[begin:])
                send(b'\x1b[B'*4+b' '+b'\x1b')
                wait(lambda:json.loads((state/'config.json').read_text()).get('conversation_screen') is False)
                wait(lambda:b'\x1b[?1049l' in output)
            send('/exit\r');wait(lambda:b'Exiting...' in output);assert proc.wait(timeout=5)==0
            samples.append({'mode':'persistent' if enabled else 'normal','idle_kib':start_rss,'after_workload_kib':after_rss})
        finally:
            if proc.poll() is None:proc.kill();proc.wait()
            os.close(master);server.shutdown();server.server_close()
print(json.dumps(samples))
print('PASS: conversation screen, idle scrolling, turn continuity, multiline resize, menus and toggle-off')
