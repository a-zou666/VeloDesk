"""Local synthetic TURN and a deliberate primary-input cut; no production programs."""
import argparse,ipaddress,json,os,re,subprocess,time
from pathlib import Path
root=Path(__file__).resolve().parents[1]
parser=argparse.ArgumentParser();parser.add_argument('--host',required=True);parser.add_argument('--exe',default='output/rust-r2/viewer-fixture-final.exe');parser.add_argument('--output',default='output/rust-r2/final-turn');opts=parser.parse_args()
assert ipaddress.ip_address(opts.host).is_private
out=root/opts.output;out.mkdir(parents=True,exist_ok=True)
ice=out/'ice.txt'
with (out/'turn.log').open('w')as log:
 server=subprocess.Popen([str(root/'output/rust-r2/turn-fixture.exe'),'--host',opts.host,'--ready',str(ice),'--seconds','65'],cwd=root,stdout=log,stderr=log,creationflags=subprocess.CREATE_NO_WINDOW)
 deadline=time.monotonic()+5
 while not ice.exists():
  assert server.poll()is None,'isolated TURN fixture exited'
  assert time.monotonic()<deadline,'isolated TURN fixture startup timeout'
  time.sleep(.05)
 with (out/'viewer.log').open('w')as log:
  result=subprocess.run([str(root/opts.exe),'50',str(ice),str(out)],cwd=root,stdout=log,stderr=log,timeout=60,creationflags=subprocess.CREATE_NO_WINDOW)
 assert result.returncode==0,(out/'viewer.log').read_text(encoding='utf-8')[-2000:]
 assert server.wait(timeout=20)==0
report=json.loads((out/'fixture-report.json').read_text(encoding='utf-8'))
samples=[json.loads(line)for line in (out/'diagnostics.jsonl').read_text(encoding='utf-8').splitlines()]
assert report['passed']and report['primary_input_cut']and report['backup_input_receipts']>=20,report
backup=[s for s in samples if not s['primary_input_open']and s['backup_input_open']]
assert len(backup)>=5 and backup[-1]['applied_sequence']>backup[0]['applied_sequence'],backup
relay=[s for s in samples if s['relayed']]
assert len(relay)>=5 and any('media_mode=tcp'in s['diagnostics']for s in relay),relay
def pong_count(sample,path):
 match=re.search(r'input_path='+path+r' .*?input_n=(\d+) window_ms=5000',sample['diagnostics'])
 assert match,(path,sample['elapsed_ms'])
 return int(match[1])
assert any(pong_count(s,'primary')>0 and pong_count(s,'backup')>0 for s in samples), 'Both PONG paths must be measured before deduplication'
assert any(pong_count(s,'primary')==0 and pong_count(s,'backup')>0 for s in backup), 'Primary samples must expire while backup remains measured'
report.update(backup_only_samples=len(backup),relayed_video_samples=len(relay),local_only=True)
report['android_input_latency_semantics_verified']=True
(out/'acceptance.json').write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding='utf-8')
print(json.dumps(report,ensure_ascii=False))
