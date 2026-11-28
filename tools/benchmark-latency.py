"""Synthetic input-to-decoded-frame benchmark; never reads a real desktop.

Requires opt-in browser fixture with RDPPLUS_TEST_LATENCY and TEST_FULLHD.
Canvas observes only a generated black/white marker, not physical scanout.
"""
import argparse,json,os,statistics,sys
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'deps/test-python'))
from playwright.sync_api import sync_playwright

def summary(values):
    values=sorted(v for v in values if v is not None)
    return dict(count=len(values),median=round(statistics.median(values),2),p95=round(values[min(len(values)-1,int(len(values)*.95))],2),min=round(values[0],2),max=round(values[-1],2)) if values else None

def main():
    sys.stdout.reconfigure(encoding='utf-8')
    parser=argparse.ArgumentParser();parser.add_argument('--label',default='baseline');parser.add_argument('--public-relay',action='store_true');parser.add_argument('--receiver-zero',action='store_true');parser.add_argument('--allow-direct',action='store_true');parser.add_argument('--samples',type=int,default=32);args=parser.parse_args()
    fixture=json.loads((ROOT/'tmp/browser-fixture.json').read_text(encoding='utf-8'))
    directory=Path(fixture['dir']).resolve();assert directory.is_relative_to(ROOT/'tmp')
    with sync_playwright() as p:
        browser=p.chromium.launch_persistent_context(str(directory/'latency-browser'),executable_path=str(Path(os.environ['ProgramFiles'])/'Google/Chrome/Application/chrome.exe'),headless=True,bypass_csp=True,viewport={'width':1280,'height':800},args=['--mute-audio','--no-first-run'])
        page=browser.pages[0]
        try:
            page.goto(fixture['url']);page.wait_for_function("typeof api==='function'")
            if not args.public_relay:page.evaluate("api('register',{username:'latency-test',password:'latency-pass-123'})")
            page.evaluate("api('share')");page.wait_for_function("/^\\d{6}$/.test(document.querySelector('#myCode').textContent)",timeout=40000)
            info=page.evaluate("async()=>{const s=await api('status');return api('resolve',{device:s.info.device,code:s.info.code})}")
            page.evaluate("document.querySelector('#quality').value='fast'");page.evaluate("config=>start(config)",info)
            page.wait_for_function("document.querySelector('#video').videoWidth===1920",timeout=70000)
            page.wait_for_timeout(5000)
            page.evaluate("""()=>{
              const video=document.querySelector('#video'),canvas=document.createElement('canvas');canvas.width=1;canvas.height=1;
              const ctx=canvas.getContext('2d',{willReadFrequently:true});
              window.marker=()=>{ctx.drawImage(video,20,20,1,1,0,0,1,1);const p=ctx.getImageData(0,0,1,1).data;return p[0]+p[1]+p[2]>384;};
              window.latencySample=()=>new Promise((resolve,reject)=>{
                const old=marker(),start=performance.now();let done=false;
                const timeout=setTimeout(()=>{done=true;reject(Error('Synthetic marker did not change'));},3000);
                function next(){if(done)return;if(marker()!==old){clearTimeout(timeout);done=true;resolve(performance.now()-start);}else video.requestVideoFrameCallback(next);}
                video.requestVideoFrameCallback(next);
                for(const down of [1,0])send(3,10,v=>{v.setInt32(0,200,true);v.setInt32(4,200,true);v.setUint8(8,0);v.setUint8(9,down);});
              });
              window.latencyStats=async()=>{const s=await pc.getStats(),rows=Array.from(s.values()),v=rows.find(r=>r.type==='inbound-rtp'&&r.kind==='video'),t=rows.find(r=>r.type==='transport'&&r.selectedCandidatePairId),pair=s.get(t?.selectedCandidatePairId),local=s.get(pair?.localCandidateId),remote=s.get(pair?.remoteCandidateId);return {time:v.timestamp,frames:v.framesDecoded,bytes:v.bytesReceived,decode:v.totalDecodeTime,jitterDelay:v.jitterBufferDelay,jitterCount:v.jitterBufferEmittedCount,jitterTarget:v.jitterBufferTargetDelay,processing:v.totalProcessingDelay,dropped:v.framesDropped,received:v.packetsReceived,lost:v.packetsLost,freezeCount:v.freezeCount,freezeDuration:v.totalFreezesDuration,networkMs:pair?.currentRoundTripTime*1000,inputMs:networkRTT,path:local?.candidateType==='relay'||remote?.candidateType==='relay'?'relay':'direct',protocol:local?.protocol,codec:s.get(v.codecId)?.mimeType};};
            }""")
            results={}
            for mode in (('default','receiver-zero') if args.receiver_zero else ('default',)):
                if mode=='receiver-zero':
                    supported=page.evaluate("()=>{const r=pc.getReceivers().find(r=>r.track.kind==='video');if('jitterBufferTarget' in r){r.jitterBufferTarget=0;return true;}return false;}")
                    if not supported:continue
                    page.wait_for_timeout(2500)
                before=page.evaluate('latencyStats()');delays=[];stats=[]
                for _ in range(args.samples):
                    delays.append(page.evaluate('latencySample()'));stats.append(page.evaluate('latencyStats()'));page.wait_for_timeout(250)
                after=stats[-1];dt=(after['time']-before['time'])/1000;frames=after['frames']-before['frames']
                def per_frame(name,count='frames'):
                    den=after.get(count,0)-before.get(count,0)
                    return round((after[name]-before[name])*1000/den,3) if name in before and name in after and den>0 else None
                result=dict(input_to_frame_ms=summary(delays),network_rtt_ms=summary([s.get('networkMs') for s in stats]),input_rtt_ms=summary([s.get('inputMs') for s in stats]),fps=round(frames/dt,1),mbps=round((after['bytes']-before['bytes'])*8/dt/1e6,2),decode_ms=per_frame('decode'),jitter_buffer_ms=per_frame('jitterDelay','jitterCount'),jitter_target_ms=per_frame('jitterTarget','jitterCount'),processing_ms=per_frame('processing'),frames_dropped=after.get('dropped',0)-before.get('dropped',0),packets_lost=after.get('lost',0)-before.get('lost',0),freeze_count=after.get('freezeCount',0)-before.get('freezeCount',0),path=after['path'],protocol=after['protocol'],codec=after['codec'])
                if args.public_relay and not args.allow_direct:assert result['path']=='relay',result
                print(args.label,mode,json.dumps(result),flush=True)
                result['input_samples_ms']=delays;result['stats_samples']=stats;results[mode]=result
            report=dict(label=args.label,scope='Same PC synthetic host and browser, input-to-decoded-frame via TURN; excludes physical display scanout and user phone/access network',results=results)
            (directory/'latency.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
            (ROOT/'tmp'/('latency-'+args.label+'.json')).write_text(json.dumps(report,indent=2),encoding='utf-8')
        finally:browser.close();(directory/'done').write_text('done')

if __name__=='__main__':main()
