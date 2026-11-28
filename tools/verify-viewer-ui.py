"""Product Rust UI and C ABI against the unmodified synthetic HostSession fixture."""
import argparse,json,os,subprocess,threading,time,copy,csv,ctypes
from pathlib import Path
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
ROOT=Path(__file__).resolve().parents[1]
args=argparse.ArgumentParser();args.add_argument('--seconds',type=int,default=15);args.add_argument('--scale',default='1.5');args.add_argument('--output',default='output/rust-r2/ui');args.add_argument('--exe',default='.cache/rust-target/x86_64-pc-windows-msvc/release/rdpplus.exe');args.add_argument("--host-exe",default="output/rust-r2/viewer-host-fixture.exe");opts=args.parse_args()
OUT=ROOT/opts.output;OUT.mkdir(parents=True,exist_ok=True)
host=subprocess.Popen([str(ROOT/opts.host_exe)],cwd=ROOT,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=open(OUT/'host-error.log','w'),text=True,encoding='utf-8',creationflags=subprocess.CREATE_NO_WINDOW)
responses={};condition=threading.Condition();rpc_lock=threading.Lock();next_id=0
def reader():
 with(OUT/'host.log').open('w',encoding='utf-8')as log:
  for line in host.stdout:
   if line.startswith('FIXTURE_RPC '):
    _,id,body=line.split(' ',2)
    with condition:responses[int(id)]=json.loads(body);condition.notify_all()
   else:log.write(line);log.flush()
threading.Thread(target=reader,daemon=True).start()
def rpc(value):
 global next_id
 with rpc_lock:
  next_id+=1;id=next_id
  host.stdin.write(json.dumps(dict(value,id=id))+'\n');host.stdin.flush()
  with condition:
   assert condition.wait_for(lambda:id in responses,timeout=15),'fixture RPC timeout'
   return responses.pop(id)
state=json.loads((ROOT/'tools/rust-r1/logged-out.json').read_text(encoding='utf-8'));state['status']['version']='R1-fixture';state['status']['configured']=True
actions=[]
class Handler(BaseHTTPRequestHandler):
 def log_message(self,*args):pass
 def do_POST(self):
  value=json.loads(self.rfile.read(int(self.headers['Content-Length'])));a=value['action'];actions.append(a)
  assert self.headers['Authorization']=='Bearer '+'a'*43
  if a=='status':response=state['status']
  elif a=='prefs':response=state['prefs']
  elif a=='pair':response={'handle':'synthetic','iceServers':[],'relay':False,'fixture':True,'fixtureReport':str(OUT/'report.json'),'fixtureSeconds':opts.seconds,'fixtureAudio':opts.seconds<60}
  elif a in ['offer','answer','disconnect','reconnect']:response=rpc(value)
  elif a=='viewer-info':response={'handle':'synthetic','iceServers':[],'relay':False}
  else:raise AssertionError(a)
  body=json.dumps(response).encode();self.send_response(200);self.send_header('Content-Length',str(len(body)));self.end_headers();self.wfile.write(body)
with ThreadingHTTPServer(('127.0.0.1',0),Handler)as server:
 threading.Thread(target=server.serve_forever,daemon=True).start()
 window=OUT/'window.json';window.write_text(json.dumps({'url':f'http://127.0.0.1:{server.server_port}/#'+'a'*43}))
 env=dict(os.environ,SLINT_SCALE_FACTOR=opts.scale,RDPPLUS_R1_ERROR=str(OUT/'error.json'))
 process=subprocess.Popen([str(ROOT/opts.exe),'--window-state',str(window),'--viewer-fixture','--local-prefs',str(OUT/'prefs.json'),'--seconds',str(opts.seconds+5)],cwd=ROOT,env=env,creationflags=subprocess.CREATE_NO_WINDOW)
 (OUT/'processes.json').write_text(json.dumps({'ui':process.pid,'synthetic_host':host.pid}))
 class Memory(ctypes.Structure):
  _fields_=[('cb',ctypes.c_ulong),('faults',ctypes.c_ulong)]+[(n,ctypes.c_size_t)for n in ['peak_working_set','working_set','quota_peak_paged','quota_paged','quota_peak_nonpaged','quota_nonpaged','pagefile','peak_pagefile','private_bytes']]
 kernel=ctypes.WinDLL('kernel32',use_last_error=True);psapi=ctypes.WinDLL('psapi',use_last_error=True)
 kernel.OpenProcess.restype=ctypes.c_void_p
 kernel.CloseHandle.argtypes=[ctypes.c_void_p]
 kernel.GetProcessHandleCount.argtypes=[ctypes.c_void_p,ctypes.POINTER(ctypes.c_ulong)]
 psapi.GetProcessMemoryInfo.argtypes=[ctypes.c_void_p,ctypes.POINTER(Memory),ctypes.c_ulong]
 started=time.monotonic()
 with (OUT/'process-stability.csv').open('w',newline='')as file:
  writer=csv.writer(file);writer.writerow(['elapsed_ms','role','pid','private_bytes','working_set_bytes','handles'])
  while process.poll()is None:
   for role,pid in [('ui',process.pid),('synthetic_host',host.pid)]:
    handle=kernel.OpenProcess(0x410,False,pid);assert handle,ctypes.get_last_error()
    memory=Memory();memory.cb=ctypes.sizeof(memory);count=ctypes.c_ulong()
    try:
     assert psapi.GetProcessMemoryInfo(handle,ctypes.byref(memory),memory.cb),ctypes.get_last_error()
     assert kernel.GetProcessHandleCount(handle,ctypes.byref(count)),ctypes.get_last_error()
     writer.writerow([round((time.monotonic()-started)*1000),role,pid,memory.private_bytes,memory.working_set,count.value])
    finally:kernel.CloseHandle(handle)
   file.flush();time.sleep(1)
   if time.monotonic()-started>opts.seconds+40:raise TimeoutError('viewer fixture exceeded deadline')
 result=process
 time.sleep(.3);server.shutdown()
host.stdin.close();host.wait(timeout=20)
assert result.returncode==0,(result.returncode,(OUT/'error.json').read_text(encoding='utf-8')if(OUT/'error.json').exists()else'')
report=json.loads((OUT/'report.json').read_text(encoding='utf-8'));report['actions']=actions
assert report['passed'] and report['distinct_render_callbacks']>120,report
log=(OUT/'host.log').read_text(encoding='utf-8')+(OUT/'host-error.log').read_text(encoding='utf-8');assert all(s in log for s in ['TEST_INPUT 2','TEST_INPUT 3','TEST_TEXT','TEST_CLIPBOARD']),log[-1500:]
assert actions.count('disconnect')==1,actions
(OUT/'report.json').write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding='utf-8');print(json.dumps(report,ensure_ascii=False))
