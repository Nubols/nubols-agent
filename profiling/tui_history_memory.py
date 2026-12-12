#!/usr/bin/env python3
"""Offline real-PTY long-chat benchmark: tools, growing usage attribution, and release."""
import argparse, datetime, fcntl, hashlib, http.server, json, os, platform, pty, select, struct
import re, subprocess, tempfile, termios, threading, time, socket, urllib.request, urllib.error, csv
from pathlib import Path
from metrics import Sampler
from metadata import git_metadata
ROOT = Path(__file__).resolve().parent.parent


def usage(index, attribution):
    value = dict(prompt_tokens=12000, completion_tokens=80, total_tokens=12080,
                 prompt_tokens_details=dict(cached_tokens=8000))
    if attribution:
        value['attribution'] = {'items': {f'msg_{i:056x}': dict(input_tokens=100, output_tokens=2,
              cached_tokens=70, cache_write_tokens=0) for i in range((index+1)*2)}}
    return value


def measure(binary, out, rounds, payload_bytes, attribution, settle, arena_max, probe, seed_session=None, strip_attribution=False, mode="tui", cycles=1, reply_bytes=0, tool_mode="read", trim_at_end=False, compact_seed=False):
    out.mkdir()
    counter = 0
    markdown='## Runtime inspection\nA paragraph with `inline code`.\n\n- First item\n- Second item\n\n| Name | Bytes |\n|---|---:|\n| Sample | 16384 |\n\n```cpp\nint value = 42;\n```\n\n'
    reply=(markdown*((reply_bytes+len(markdown)-1)//len(markdown)))[:reply_bytes]
    class Provider(http.server.BaseHTTPRequestHandler):
        def log_message(self, *_): pass
        def do_POST(self):
            nonlocal counter
            req = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            self.send_response(200); self.send_header('Content-Type','text/event-stream'); self.end_headers()
            def event(value):
                self.wfile.write(('data: '+json.dumps(value)+'\n\n').encode()); self.wfile.flush()
            if any('You generate descriptive conversation titles.' in m.get('content','') for m in req.get('messages',[]) if m.get('role')=='system'):
                event({'choices':[{'delta':{'content':'Benchmark continuation'},'finish_reason':'stop'}]}); return
            messages = req['messages']
            # The provider also gets step reminders in the user role after a tool.
            last = max(i for i, m in enumerate(messages)
                       if m.get('role') == 'user' and re.fullmatch(r'TURN_[0-9]+', m.get('content', '')))
            done = any(m.get('role')=='tool' for m in messages[last+1:])
            user = messages[last]['content']
            if done:
                text=reply+f'DONE_{user}'
                for offset in range(0,len(text),512):
                    event({'choices':[{'delta':{'content':text[offset:offset+512]},'finish_reason':None}]})
                    if reply_bytes: time.sleep(.001)
                event({'choices':[{'delta':{},'finish_reason':'stop'}]})
            else:
                event({'choices':[{'delta':{'tool_calls':[{'index':0,'id':f'call_{counter}',
                    'type':'function','function':{'name':'bash' if tool_mode=='mixed' and int(user.split('_')[-1])%2 else 'read_file','arguments':json.dumps({'command':f'cat file-{int(user.split("_")[-1])}.txt'} if tool_mode=='mixed' and int(user.split('_')[-1])%2 else {'path':f'file-{int(user.split("_")[-1])}.txt'})}}]},'finish_reason':'tool_calls'}]})
            event({'choices':[],'usage':usage(counter,attribution)})
            counter += 1
    server = http.server.ThreadingHTTPServer(('127.0.0.1',0),Provider)
    threading.Thread(target=server.serve_forever,daemon=True).start()
    process = sampler = None
    master = None
    try:
        with tempfile.TemporaryDirectory(prefix='nubols-tui-memory-') as temp:
            root=Path(temp); state=root/'state'; (state/'chats').mkdir(parents=True)
            for i in range(rounds): (root/f'file-{i}.txt').write_text('x' * payload_bytes)
            with socket.socket() as sock:
                sock.bind(('127.0.0.1',0)); runtime_port=sock.getsockname()[1]
            base=f'http://127.0.0.1:{runtime_port}'
            def api(path, body=None, method=None):
                req=urllib.request.Request(base+path,data=json.dumps(body).encode() if body is not None else None,
                    method=method,headers={'Authorization':'Bearer profiling-only','Content-Type':'application/json'})
                with urllib.request.urlopen(req,timeout=40) as response:
                    raw=response.read()
                    return json.loads(raw) if 'application/json' in response.headers.get('Content-Type','') else raw
            (state/'config.json').write_text(json.dumps(dict(port=runtime_port,http_bind='127.0.0.1',http_token='profiling-only',provider='openai',protocol='openai_chat_completions',model='mock-model',
                url=f'http://127.0.0.1:{server.server_port}/agent',safe_commands=['cat file-*.txt'],auto_summarize=False,context_limit=300000)))
            history=state/'chats/profile.json'
            original_messages=json.loads(seed_session.read_text()) if seed_session else [{'role':'user','content':'Benchmark seed'},{'role':'assistant','content':'Ready.'}]
            history.write_text(json.dumps(original_messages))
            original_settings=json.loads(seed_session.with_suffix('.session').read_text()) if seed_session else {}
            seed_doc={k:v for k,v in original_settings.items() if k in ('llm_request_log','usage_log','cumulative_usage','context_usage')}
            if strip_attribution:
                for key in ('llm_request_log','usage_log'):
                    for entry in seed_doc.get(key,[]): entry.get('usage',{}).pop('attribution',None)
                seed_doc.get('context_usage',{}).get('usage',{}).pop('attribution',None)
            initial_requests=len(seed_doc.get('llm_request_log',[]))
            initial_tools=sum(m.get('role')=='tool_result' for m in original_messages)
            settings=state/'chats/profile.session'
            seed_doc.update(cwd=temp,project_root=temp)
            settings.write_text(json.dumps(seed_doc))
            env={k:v for k,v in os.environ.items() if not k.startswith(('NUBOLS_','MALLOC_','GLIBC_TUNABLES','LD_PRELOAD','PROFILE_HEAP_'))}
            env.update(HOME=temp,TERM='xterm-256color',NUBOLS_OPENCODE_GO_BASE_URL='http://127.0.0.1:1')
            if arena_max: env['MALLOC_ARENA_MAX']=str(arena_max)
            if probe:
                env['LD_PRELOAD']=str(probe); env['PROFILE_HEAP_PROBE_DIR']=str(out)
            if compact_seed:
                # Test fixture preparation only; production intentionally has no legacy migration.
                assert isinstance(seed_doc.get('llm_request_log'),list), 'compact seed requires request ledger'
                keys={'prompt_tokens','input_tokens','completion_tokens','output_tokens','total_tokens',
                      'cached_tokens','cache_read_input_tokens','cache_creation_input_tokens'}
                def compact_usage(usage):
                    out={k:v for k,v in usage.items() if k in keys}
                    for key in ('input_tokens_details','prompt_tokens_details'):
                        if isinstance(usage.get(key),dict) and 'cached_tokens' in usage[key]:
                            out[key]={'cached_tokens':usage[key]['cached_tokens']}
                    return out
                for entry in seed_doc['llm_request_log']:
                    if isinstance(entry.get('usage'),dict): entry['usage']=compact_usage(entry['usage'])
                context=seed_doc.get('context_usage',{})
                if isinstance(context.get('usage'),dict): context['usage']=compact_usage(context['usage'])
                seed_doc.pop('usage_log',None)
                seed_doc['usage_storage_version']=1
                settings.write_text(json.dumps(seed_doc))
            master,slave=pty.openpty()
            fcntl.ioctl(slave,termios.TIOCSWINSZ,struct.pack('HHHH',30,110,0,0))
            process=subprocess.Popen([str(binary),'--continue' if mode=='tui' else '--serve','--workspace',temp,'--nubols-dir',str(state)],
                cwd=temp,stdin=slave if mode=='tui' else subprocess.DEVNULL,stdout=slave if mode=='tui' else subprocess.DEVNULL,stderr=slave if mode=='tui' else subprocess.DEVNULL,env=env,start_new_session=True)
            os.close(slave); launched=time.monotonic(); sampler=Sampler(process.pid,out)
            tail=bytearray()
            def drain():
                while select.select([master],[],[],0)[0]:
                    try: tail.extend(os.read(master,65536))
                    except OSError: break
                if len(tail)>131072: del tail[:-131072]
            def wait(predicate, seconds=40):
                deadline=time.monotonic()+seconds
                while time.monotonic()<deadline:
                    drain()
                    if predicate(): return
                    if process.poll() is not None: raise RuntimeError('benchmark process exited unexpectedly')
                    time.sleep(.02)
                raise TimeoutError(bytes(tail[-1000:]).decode(errors='replace'))
            def idle():
                deadline=time.monotonic()+settle
                while time.monotonic()<deadline: drain(); time.sleep(.02)
            def snap(name):
                shot=sampler.snapshot(name)
                shot['seconds_since_launch']=time.monotonic()-launched
                if mode=='http': shot['resources']=api('/diagnostics/resources')
                if probe:
                    logs=list(out.glob('heap-*.csv'))
                    assert len(logs)==1, 'missing allocator probe output'
                    rows=list(csv.DictReader(logs[0].open()))
                    valid=[row for row in rows if all(row.get(key) not in (None,'') for key in ('seconds','live_heap_bytes','free_heap_bytes','arena_bytes','mmap_bytes'))]
                    assert valid, 'missing allocator counters'
                    row=valid[-1]
                    shot['allocator_sample']={key:float(value) if key=='seconds' else int(value) for key,value in row.items()}
                    assert shot['seconds_since_launch']-float(row['seconds'])<1, 'stale allocator counters'
                shot['io']={k:int(v) for k,v in (line.split(':') for line in Path(f'/proc/{process.pid}/io').read_text().splitlines())}
                return shot
            def tui_command(command):
                drain(); tail.clear(); os.write(master,(command+'\r').encode())
                wait(lambda:b'\x1b[?2004h' in tail); idle()
            def attach():
                tail.clear()
                if mode=='tui':
                    os.write(master,b'/chats profile\r'); wait(lambda:b'Ctrl+Q scope' in tail); tail.clear(); os.write(master,b'\r'); wait(lambda:b'\x1b[?2004h' in tail); idle()
                else:
                    api('/chat/profile/agent',{'agent_md':'---\npermission:\n  read_file: allow\n  bash: allow\nhooks: []\n---\nBenchmark only.'},'PUT'); idle()
            if mode=='tui':
                wait(lambda:b'Ctrl+Q scope' in tail); os.write(master,b'\r'); wait(lambda:b'\x1b[?2004h' in tail); idle()
            else:
                def ready():
                    try: return api('/health/ready').get('ready')
                    except OSError: return False
                wait(ready); attach()
            # Reuse the prepared seed across bounded workload cycles.
            persisted_seed=json.loads(settings.read_text())
            if persisted_seed.get('usage_storage_version',0)>=1: seed_doc=persisted_seed
            cycle_results=[]
            for cycle in range(cycles):
                if cycle:
                    counter=0
                    history.write_text(json.dumps(original_messages))
                    settings.write_text(json.dumps(seed_doc))
                    attach()
                baseline=snap(f'cycle-{cycle+1}-baseline'); checkpoints=[]; start=time.monotonic()
                for i in range(rounds):
                    sampler.phase=f'cycle-{cycle+1}-turn-{i+1}'
                    if mode=='tui':
                        drain(); tail.clear(); os.write(master,f'TURN_{i}\r'.encode())
                    else:
                        response=api('/chat/profile',{'message':f'TURN_{i}'})
                        assert b'data: [DONE]' in response, 'headless stream did not finish'
                        for line in response.splitlines():
                            if line.startswith(b'data: ') and line[6:]!=b'[DONE]':
                                event=json.loads(line[6:])
                                assert event.get('type') not in ('error','input_request'), 'headless turn failed'
                    def saved():
                        try:
                            return any(m.get('role')=='assistant' and m.get('content')==reply+f'DONE_TURN_{i}' for m in json.loads(history.read_text()))
                        except (OSError,json.JSONDecodeError): return False
                    wait(saved)
                    if mode=='tui':
                        # Persisted completion can precede the final terminal redraw.
                        def terminal_ready():
                            entered=tail.rfind(b'\x1b[?1049h'); exited=tail.rfind(b'\x1b[?1049l')
                            return entered<=exited and b'\x1b[?2004h' in tail[max(0,exited):]
                        wait(terminal_ready)
                    idle()
                    if (i+1)%5==0 or i+1==rounds: checkpoints.append(dict(turn=i+1,**snap(f'turn-{i+1}')))
                elapsed=time.monotonic()-start
                doc=json.loads(settings.read_text()); chat=json.loads(history.read_text())
                assert len(doc['llm_request_log'])==initial_requests+2*rounds and counter==2*rounds, f'expected {initial_requests+2*rounds} ledger entries/{2*rounds} calls, got {len(doc["llm_request_log"])}/{counter}'
                assert all(x.get('has_usage') and x.get('tokens',{}).get('input')==12000 for x in doc['llm_request_log'][initial_requests:])
                assert sum('attribution' in x.get('usage',{}) for x in doc['llm_request_log'][initial_requests:])==(2*rounds if attribution and doc.get('usage_storage_version',0)<1 else 0)
                assert sum(m.get('role')=='tool_result' for m in chat)==initial_tools+rounds
                new_results=[m for m in chat[len(original_messages):] if m.get('role')=='tool_result']
                assert all('x'*payload_bytes in m.get('result',{}).get('content',m.get('result',{}).get('output','')) for m in new_results), 'tools must return the full fixture payload'
                sizes={key:len(json.dumps(doc.get(key,{}),separators=(',',':')).encode()) for key in ('llm_request_log','usage_log','context_usage')}
                sizes.update(chat_file_bytes=history.stat().st_size,session_file_bytes=settings.stat().st_size,
                    attribution_bytes_per_log=sum(len(json.dumps(x.get('usage',{}).get('attribution',{}),separators=(',',':')).encode()) for x in doc['llm_request_log'] if 'attribution' in x.get('usage',{})))
                before_new=snap('retained-chat')
                if mode=='tui':
                    tui_command('/new')
                else:
                    wait(lambda:not api('/runs')['runs'])
                    api('/chat/profile',method='DELETE'); idle()
                after_new=snap('after-release')
                if mode=='tui': tui_command('/usage')
                after_usage=snap('after-usage')
                cycle_results.append(dict(cycle=cycle+1,baseline=baseline,checkpoints=checkpoints,retained_chat=before_new,after_release=after_new,after_usage=after_usage,sizes=sizes,elapsed_seconds=elapsed))
                print(f"cycle {cycle+1}/{cycles} {mode}: retained={before_new['status']['VmRSS']/1024:.2f} released={after_new['status']['VmRSS']/1024:.2f} MiB",flush=True)
            after_trim=None
            if trim_at_end:
                marker=out/'trim.request'; marker.touch()
                wait(lambda:not marker.exists(),seconds=5); idle()
                after_trim=snap('after-explicit-trim')
            if mode=='tui':
                os.write(master,b'/exit\r'); wait(lambda:process.poll() is not None)
                assert process.returncode==0
            else:
                process.terminate(); process.wait(timeout=15)
            sampler.finish()
            (out/'samples.json').write_text(json.dumps(sampler.samples))
            result=dict(mode=mode,cycles=cycle_results,rounds=rounds,requests=counter*cycles,payload_bytes=payload_bytes,reply_bytes=reply_bytes,tool_mode=tool_mode,attribution=attribution,
                compact_seed=compact_seed,storage_version=doc.get('usage_storage_version',0),instrumented=bool(probe),arena_max=arena_max or 8,elapsed_seconds=sum(c['elapsed_seconds'] for c in cycle_results),
                baseline=cycle_results[0]['baseline'],checkpoints=checkpoints,retained_chat=before_new,
                after_new=after_new,after_usage=after_usage,after_explicit_trim=after_trim,peak_rss_kib=sampler.peak_rss,
                kernel_peak_rss_kib=after_usage['status']['VmHWM'],
                sizes=sizes,sampler_errors=sampler.errors)
            (out/'summary.json').write_text(json.dumps(result,indent=2)); return result
    finally:
        if sampler: sampler.finish()
        if process and process.poll() is None: process.kill(); process.wait()
        if master is not None: os.close(master)
        server.shutdown(); server.server_close()


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary',default='./nubols'); parser.add_argument('--rounds',type=int,default=35)
    parser.add_argument('--repeats',type=int,default=3); parser.add_argument('--settle',type=float,default=.3)
    parser.add_argument('--output',type=Path); parser.add_argument('--arena-max',type=int)
    parser.add_argument('--heap-probe',action='store_true')
    parser.add_argument('--compact-seed',action='store_true',help='compact temporary fixture offline before measurement; requires --seed-session')
    parser.add_argument('--trim-at-end',action='store_true',help='profiling-only glibc malloc_trim diagnostic after all cycles; requires --heap-probe')
    parser.add_argument('--mode',choices=['tui','http'],default='tui')
    parser.add_argument('--tool-mode',choices=['read','mixed'],default='read',help='mixed alternates read_file and safe Bash cat')
    parser.add_argument('--reply-bytes',type=int,default=0,help='stream Markdown-rich assistant content in 512-byte chunks')
    parser.add_argument('--cycles',type=int,default=1,help='identical bounded replay cycles within one process')
    parser.add_argument('--strip-seed-attribution',action='store_true',help='diagnostic only: strip attribution from the temporary seed copy')
    parser.add_argument('--seed-session',type=Path,help='copy a saved chat and usage data into a temporary HOME; original is read-only')
    parser.add_argument('--scenarios',nargs='+',choices=['small-tools','large-tools','large-tools-attribution'])
    args=parser.parse_args()
    if args.compact_seed and not args.seed_session: parser.error('--compact-seed requires --seed-session')
    if args.trim_at_end and not args.heap_probe: parser.error('--trim-at-end requires --heap-probe')
    if args.strip_seed_attribution and not args.seed_session: parser.error('--strip-seed-attribution requires --seed-session')
    if args.reply_bytes<0 or args.cycles<1 or args.rounds<1 or args.repeats<1 or args.settle<0: parser.error('invalid workload dimensions')
    binary=Path(args.binary).resolve()
    out=(args.output or ROOT/'profiling/results'/('tui-history-'+datetime.datetime.now().strftime('%Y%m%d-%H%M%S'))).resolve()
    out.mkdir(parents=True,exist_ok=False)
    digest=hashlib.sha256(binary.read_bytes()).hexdigest()
    seed_hashes={suffix:hashlib.sha256(args.seed_session.with_suffix(suffix).read_bytes()).hexdigest() for suffix in ('.json','.session')} if args.seed_session else {}
    probe=None
    if args.heap_probe:
        probe=out/'heap_probe.so'
        subprocess.run(['gcc','-std=c11','-O2','-Wall','-Wextra','-Werror','-shared','-fPIC',
            str(ROOT/'profiling/heap_probe.c'),'-pthread','-o',str(probe)],check=True)
    results=[]
    for repeat in range(args.repeats):
        for name,size,attr in [('small-tools',64,False),('large-tools',16384,False),('large-tools-attribution',16384,True)]:
            if args.scenarios and name not in args.scenarios: continue
            print(f'{repeat+1}/{args.repeats} {name}',flush=True)
            result=measure(binary,out/f'{name}-{repeat+1}',args.rounds,size,attr,args.settle,args.arena_max,probe,args.seed_session,args.strip_seed_attribution,args.mode,args.cycles,args.reply_bytes,args.tool_mode,args.trim_at_end,args.compact_seed)
            result['scenario']=name; result['repeat']=repeat+1; results.append(result)
            print('retained/after-new/after-usage MiB:',*[round(result[k]['status']['VmRSS']/1024,2) for k in ('retained_chat','after_new','after_usage')],flush=True)
    if hashlib.sha256(binary.read_bytes()).hexdigest()!=digest: raise RuntimeError('binary changed during profiling')
    if args.seed_session and any(hashlib.sha256(args.seed_session.with_suffix(suffix).read_bytes()).hexdigest()!=value for suffix,value in seed_hashes.items()):
        raise RuntimeError('seed source changed during benchmark')
    summary=dict(metadata=dict(seed_hashes=seed_hashes,binary_sha256=digest,revision=git_metadata(ROOT)['revision'],
        platform=platform.platform(),instrumented=bool(probe),seeded=bool(args.seed_session),strip_seed_attribution=args.strip_seed_attribution,
        seed_sha256=hashlib.sha256(args.seed_session.read_bytes()).hexdigest() if args.seed_session else None,mode=args.mode,cycles=args.cycles,note='HTTP mock; no TLS; bounded seed reset between cycles; TUI /new retains disk history; HTTP DELETE removes session'),scenarios=results)
    (out/'summary.json').write_text(json.dumps(summary,indent=2))
    report=['# History memory benchmark (TUI / HTTP)', '',
        'Synthetic localhost HTTP provider; native unless instrumented=true. RSS includes shared pages.',
        'Seed copies are temporary; no session content is exported. `/new` keeps disk history.', '',
        '| Scenario | Repeat | Baseline MiB | Sampled peak MiB | Retained MiB | After release MiB | After TUI /usage MiB | Session MiB | wchar MiB |',
        '|---|---:|---:|---:|---:|---:|---:|---:|---:|']
    for row in results:
        mib=lambda stage:row[stage]['status']['VmRSS']/1024
        usage_rss=f"{mib('after_usage'):.2f}" if row['mode']=='tui' else '—'
        report.append(f"| {row['scenario']} | {row['repeat']} | {mib('baseline'):.2f} | {row['peak_rss_kib']/1024:.2f} | {mib('retained_chat'):.2f} | {mib('after_new'):.2f} | {usage_rss} | {row['sizes']['session_file_bytes']/1048576:.2f} | {(row['retained_chat']['io']['wchar']-row['baseline']['io']['wchar'])/1048576:.2f} |")
    report += ['', '## Bounded cycles within each process', '',
        'TUI release uses `/new`; HTTP release uses DELETE. These are different ownership paths.',
        'Seed files reset to identical content before reattachment; native and probe runs are separate.', '',
        '| Mode | Repeat | Cycle | Loaded MiB | Retained MiB | Released MiB | Arena live MiB | Arena free MiB | mmap MiB |',
        '|---|---:|---:|---:|---:|---:|---:|---:|---:|']
    for row in results:
        for cycle in row['cycles']:
            shot=cycle['after_release']; alloc=shot.get('allocator_sample',{})
            mib=lambda key:cycle[key]['status']['VmRSS']/1024
            heap=lambda key:f"{alloc[key]/1048576:.2f}" if key in alloc else '—'
            report.append(f"| {row['mode']} | {row['repeat']} | {cycle['cycle']} | {mib('baseline'):.2f} | {mib('retained_chat'):.2f} | {mib('after_release'):.2f} | {heap('live_heap_bytes')} | {heap('free_heap_bytes')} | {heap('mmap_bytes')} |")
    for row in results:
        if row.get('after_explicit_trim'):
            report += ['', f"Explicit diagnostic trim ({row['mode']}): RSS {row['after_usage']['status']['VmRSS']/1024:.2f} → {row['after_explicit_trim']['status']['VmRSS']/1024:.2f} MiB. This is not a production fix."]
    (out/'report.md').write_text('\n'.join(report)+'\n')
    print(out,flush=True)
if __name__=='__main__': main()
