"""Bounded SSH stream test and TCP latency; no remote files/packages or port changes."""
import json
import os
import socket
import statistics
import secrets
import struct
import subprocess
import threading
import time
from pathlib import Path

ROOT=Path(__file__).resolve().parents[1]
HOST=os.environ.get('RDPPLUS_PROBE_HOST', '203.0.113.10')
SIZE=64*1024*1024
report={}
def summarize(values):
    return {'samples':len(values),'min_ms':round(min(values),1),'median_ms':round(statistics.median(values),1),'max_ms':round(max(values),1)} if values else {'samples':0}
def sample(port):
    start=time.perf_counter()
    with socket.create_connection((HOST,port),timeout=2):return (time.perf_counter()-start)*1000
for port in (25565,3478):
    values=[]
    for _ in range(12):
        try:values.append(sample(port))
        except OSError:pass
        time.sleep(.1)
    report['idle_tcp_'+str(port)]=summarize(values)
udp=[]
with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as stun:
    stun.settimeout(2)
    for _ in range(12):
        tx=secrets.token_bytes(12);packet=struct.pack('!HHI',1,0,0x2112a442)+tx
        start=time.perf_counter();stun.sendto(packet,(HOST,3478))
        try:
            data,_=stun.recvfrom(2048)
            if len(data)>=20 and data[8:20]==tx:udp.append((time.perf_counter()-start)*1000)
        except OSError:pass
        time.sleep(.1)
report['idle_stun_udp_3478']=summarize(udp)
print(json.dumps(report),flush=True)
remote="import sys,time; n=67108864; b=b'x'*1048576; o=sys.stdout.buffer; i=sys.stdin.buffer; o.write(b'READY\\n'); o.flush(); [o.write(b) for _ in range(n//len(b))]; o.flush(); start=time.monotonic(); remaining=n\nwhile remaining:\n c=i.read(min(1048576,remaining))\n if not c: raise RuntimeError('short upload')\n remaining-=len(c)\no.write(('UPLOAD_SECONDS %.6f\\n'%(time.monotonic()-start)).encode());o.flush()"
quoted="'"+remote.replace("'","'\"'\"'")+"'"
command=['ssh','-T','-o','BatchMode=yes','-o','Compression=no','-o','ConnectTimeout=10','-i',str(Path.home()/'.ssh/id_ed25519'),'root@'+HOST,'python3 -u -c '+quoted]
process=subprocess.Popen(command,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
guard=threading.Timer(55,process.kill);guard.start()
loaded={'download':[],'upload':[]};direction='download';done=threading.Event()
def monitor():
    while not done.is_set():
        phase=direction
        try:loaded[phase].append(sample(3478))
        except OSError:pass
        done.wait(.2)
try:
    assert process.stdout.readline()==b'READY\n'
    monitor_thread=threading.Thread(target=monitor);monitor_thread.start()
    start=time.perf_counter();remaining=SIZE
    while remaining:
        block=process.stdout.read(min(1024*1024,remaining))
        if not block:raise RuntimeError('short download')
        remaining-=len(block)
    report['server_to_pc_mbps']=round(SIZE*8/(time.perf_counter()-start)/1e6,2)
    print('DOWNLOAD',report['server_to_pc_mbps'],'Mbps',flush=True)
    direction='upload'
    block=b'x'*(1024*1024)
    for _ in range(SIZE//len(block)):process.stdin.write(block)
    process.stdin.flush()
    line=process.stdout.readline().decode()
    assert line.startswith('UPLOAD_SECONDS ')
    report['pc_to_server_mbps']=round(SIZE*8/float(line.split()[1])/1e6,2)
    assert process.wait(timeout=5)==0
finally:
    done.set();guard.cancel()
    if process.poll() is None:process.kill()
    process.wait()
    if 'monitor_thread' in locals():monitor_thread.join(timeout=3)
report['loaded_tcp_3478']={k:summarize(v) for k,v in loaded.items()}
report['bytes_per_direction']=SIZE
report['scope']='This Windows PC <-> server over one uncompressed SSH TCP stream; excludes mobile last-mile and TURN/UDP.'
path=ROOT/'tmp/server-link-report.json';path.write_text(json.dumps(report,indent=2))
print(json.dumps(report,indent=2),flush=True)
