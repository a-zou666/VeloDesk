"""R1b acceptance against isolated loopback fixtures; never opens an installed backend."""
import json,os,subprocess,threading,time,copy
from pathlib import Path
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
ROOT=Path(__file__).resolve().parents[1]
OUT=ROOT/'output/rust-r1b/checks'
OUT.mkdir(parents=True,exist_ok=True)
EXE=ROOT/'.cache/rust-target/x86_64-pc-windows-msvc/release/rdpplus.exe'
BASE=json.loads((ROOT/'tools/rust-r1/logged-out.json').read_text(encoding='utf-8'))
def run(case,auth=False,delay_status=False,offline=False):
 folder=OUT/case;folder.mkdir(exist_ok=True)
 state=copy.deepcopy(BASE);state['status']['version']='R1-fixture';state['status']['device']='';state['status']['username']='';state['status']['configured']=True
 actions=[]
 class Handler(BaseHTTPRequestHandler):
  def log_message(self,*args):pass
  def do_POST(self):
   assert self.path=='/api' and self.headers['Authorization']=='Bearer '+'a'*43
   v=json.loads(self.rfile.read(int(self.headers['Content-Length'])));a=v['action'];actions.append(a);code=200
   if a=='status':
    if delay_status:time.sleep(11)
    response=state['status']
   elif a=='prefs':response=state['prefs']
   elif a=='devices':response={'devices':[]}
   elif a=='grant-capabilities':response={'holderRevoke':True}
   elif a=='login':
    time.sleep(16 if case=='timeout' else .7)
    if case=='invalid':code,response=400,{'error':'账号或密码错误'}
    elif case=='server':code,response=503,{'error':'upstream failure'}
    else:state['status']['username']=v['username'];response={'ok':True}
   else:raise AssertionError(a)
   body=json.dumps(response,ensure_ascii=False).encode();self.send_response(code);self.send_header('Content-Length',str(len(body)));self.end_headers()
   try:self.wfile.write(body)
   except (BrokenPipeError,ConnectionResetError,ConnectionAbortedError):pass
 with ThreadingHTTPServer(('127.0.0.1',0),Handler)as server:
  if not offline:threading.Thread(target=server.serve_forever,daemon=True).start()
  window=folder/'window.json';window.write_text(json.dumps({'url':f'http://127.0.0.1:{server.server_port}/#'+'a'*43}))
  if offline:server.server_close()
  args=[str(EXE),'--window-state',str(window),'--inspect-report',str(folder/'report.json'),'--local-prefs',str(folder/'prefs.json')]
  if auth:args+=['--auth-case',case]
  env=dict(os.environ,RDPPLUS_R1_ERROR=str(folder/'error.json'),SLINT_SCALE_FACTOR='1.5')
  result=subprocess.run(args,cwd=ROOT,env=env,timeout=32)
  if not offline:server.shutdown()
 assert result.returncode==0,(case,result.returncode,(folder/'error.json').read_text()if(folder/'error.json').exists()else'')
 report=json.loads((folder/'report.json').read_text(encoding='utf-8'));report['actions']=actions
 if auth:assert report['loading'] and actions.count('login')==1,(case,report)
 if case=='logged-out':assert report['device']=='登录后获得设备码'and not report['has_device'],report
 if case=='read-timeout':assert '超时'in report['device'] and report['duration_ms']>=9900,report
 if offline:assert report['backend_missing']and'未运行'in report['device'],report
 (folder/'report.json').write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding='utf-8');return report
reports={}
for case in ['success','invalid','server','timeout']:reports[case]=run(case,auth=True)
reports['logged-out']=run('logged-out')
reports['read-timeout']=run('read-timeout',delay_status=True)
reports['background-missing']=run('background-missing',offline=True)
folder=OUT/'window-memory';folder.mkdir(exist_ok=True)
prefs=folder/'prefs.json';env=dict(os.environ,RDPPLUS_R1_ERROR=str(folder/'error.json'),SLINT_SCALE_FACTOR='1.5')
args=[str(EXE),'--fixture',str(ROOT/'tools/rust-r1/logged-out.json'),'--local-prefs',str(prefs)]
for label,extra in [('first',['--change-window']),('restored',[])]:
 result=subprocess.run(args+['--inspect-report',str(folder/(label+'.json'))]+extra,cwd=ROOT,env=env,timeout=10);assert result.returncode==0
first=json.loads((folder/'first.json').read_text(encoding='utf-8'));restored=json.loads((folder/'restored.json').read_text(encoding='utf-8'));assert first['placement']==restored['placement'],(first,restored)
assert first['admin']is True
reports['window-memory']={'passed':True,'first':first,'restored':restored}
# Both instances are our fixture processes, sharing only the isolated fixture mutex.
second_elapsed=0.0
first_process=subprocess.Popen(args+['--seconds','6'],cwd=ROOT,env=env);time.sleep(1)
start=time.monotonic();second=subprocess.run(args+['--seconds','6'],cwd=ROOT,env=env,timeout=4)
second_elapsed=time.monotonic()-start
assert second.returncode==0 and second_elapsed<3 and first_process.poll()is None
assert first_process.wait(timeout=8)==0
reports['single-instance']={'passed':True,'second_exit_seconds':second_elapsed,'production_touched':False}
(OUT/'report.json').write_text(json.dumps(reports,ensure_ascii=False,indent=2),encoding='utf-8')
print(json.dumps({'passed':True,'cases':list(reports)},ensure_ascii=False))
