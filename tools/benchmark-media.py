"""Full-HD animated synthetic NVENC -> browser benchmark. No desktop or OS input."""
import json,os,sys,time,statistics
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'deps/test-python'))
from playwright.sync_api import sync_playwright

def main():
 sys.stdout.reconfigure(encoding='utf-8')
 fixture=json.loads((ROOT/'tmp/browser-fixture.json').read_text(encoding='utf-8'));directory=Path(fixture['dir']).resolve();assert directory.is_relative_to(ROOT/'tmp')
 with sync_playwright() as p:
  context=p.chromium.launch_persistent_context(str(directory/'benchmark-browser'),executable_path=str(Path(os.environ['ProgramFiles'])/'Google/Chrome/Application/chrome.exe'),headless=True,bypass_csp=True,viewport={'width':1440,'height':900},args=['--mute-audio','--no-first-run'])
  page=context.pages[0]
  try:
   page.goto(fixture['url']);page.wait_for_function("typeof api==='function'")
   page.evaluate("api('register',{username:'benchmark',password:'benchmark-pass-123'})")
   page.evaluate("api('share')")
   page.wait_for_function("/^\\d{6}$/.test(document.querySelector('#myCode').textContent)",timeout=40000)
   result=page.evaluate("async()=>{const s=await api('status');return api('resolve',{device:s.info.device,code:s.info.code})}")
   report={}
   for mode in ('fast','ultra'):
    page.evaluate("mode=>document.querySelector('#quality').value=mode",mode)
    page.evaluate("config=>start(config)",result)
    page.wait_for_function("document.querySelector('#video').videoWidth===1920",timeout=70000)
    page.wait_for_timeout(3500)
    samples=[]
    for i in range(11):
     stats=page.evaluate("async()=>{const s=await pc.getStats();const v=Array.from(s.values()).find(r=>r.type==='inbound-rtp'&&r.kind==='video');return {time:v.timestamp,frames:v.framesDecoded,bytes:v.bytesReceived,width:v.frameWidth,height:v.frameHeight,decode:v.totalDecodeTime,codec:s.get(v.codecId)?.mimeType}}")
     samples.append(stats);page.wait_for_timeout(1000)
    rates=[(b['frames']-a['frames'])*1000/(b['time']-a['time']) for a,b in zip(samples,samples[1:])]
    assert all(v['width']==1920 and v['height']==1080 and v['codec']=='video/H264' for v in samples),samples[-1]
    report[mode]={'fps_mean':round(statistics.mean(rates),1),'fps_min':round(min(rates),1),'fps_max':round(max(rates),1),'width':1920,'height':1080,'samples':samples}
    (directory/'benchmark.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
    print(mode,json.dumps({k:v for k,v in report[mode].items() if k!='samples'}),flush=True)
    page.screenshot(path=str(directory/f'fullhd-{mode}.png'))
    assert statistics.mean(rates)>=(110 if mode=='fast' else 132),report[mode]
    old=page.evaluate("stop('',true)")
    result=page.evaluate("handle=>api('viewer-info',{handle})",old);page.wait_for_timeout(1500)
   (directory/'benchmark.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
   print('PASS: Full-HD animated synthetic hardware encoding benchmark; not a WAN guarantee.',flush=True)
  finally:
   context.close();(directory/'done').write_text('done')
if __name__=='__main__':main()
