"""Exercise the web client's backup connection and media path switching against the synthetic host.

Needs the opt-in Go fixture (RDPPLUS_BROWSER_FIXTURE=1 go test -run TestBrowserFixture) like
verify-desktop.py. It uses a local TURN server with TCP, never a real network or OS input. libwebrtc cannot reach a
TURN server on loopback from its LAN-bound sockets, so run the fixture with RDPPLUS_BROWSER_TURN_IP set
to this PC's LAN address; on loopback the host cannot relay and the backup never connects.
"""
import json
import os
from pathlib import Path
import sys
import time

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'deps/test-python'))
from playwright.sync_api import sync_playwright

def main():
    sys.stdout.reconfigure(encoding='utf-8')
    fixture=json.loads((ROOT/'tmp/browser-fixture.json').read_text())
    directory=Path(fixture['dir']).resolve()
    assert directory.is_relative_to(ROOT/'tmp')
    browser=Path(os.environ['ProgramFiles'])/'Google/Chrome/Application/chrome.exe'
    errors=[]
    def host_log():
        return '\n'.join(f.read_text(encoding='utf-8',errors='replace') for f in directory.glob('session-*/rdpplus-media-test-host.exe.log'))
    def viewer_log():
        return '\n'.join(f.read_text(encoding='utf-8',errors='replace') for f in (directory/'viewer-logs').glob('viewer-*.log'))
    with sync_playwright() as p:
        context=p.chromium.launch_persistent_context(str(directory/'browser'),executable_path=str(browser),headless=True,bypass_csp=True,viewport={'width':1280,'height':850},args=['--disable-extensions','--no-first-run','--mute-audio'])
        page=context.pages[0]
        page.on('pageerror',lambda error: errors.append(str(error)))
        try:
            page.goto(fixture['url'])
            page.locator('#account').click()
            page.get_by_label('账号',exact=True).fill('browser-test')
            page.get_by_label('密码（至少 10 位）',exact=True).fill('test-password-123')
            page.get_by_text('没有账号？注册',exact=True).click()
            page.locator('#modalSubmit').click()
            page.wait_for_function("document.querySelector('#username').textContent==='browser-test'")
            page.locator('#shareTab').click()  # sidebar tab scrolls to the section; controls are always visible
            page.locator('#share').click()
            page.wait_for_function("document.querySelector('#myCode').textContent.match(/^\\d{6}$/)",timeout=40000)
            dev=page.locator('#myDevice').inner_text().replace(' ','')
            code=page.locator('#myCode').text_content()
            # The choices are kept by the bridge, not by the page.
            page.locator('#connectTab').click()
            page.locator('#network').select_option('cellular')
            page.wait_for_timeout(500)
            assert json.loads((directory/'prefs.json').read_text())['network']=='cellular'
            page.locator('#device').fill(dev)
            page.locator('#code').fill(code)
            page.locator('#connectForm button[type=submit]').click()
            page.wait_for_function("document.querySelector('#video').videoWidth===640 && !document.querySelector('#metrics').textContent.includes('— FPS')",timeout=70000)
            # 1. The TCP-relayed backup comes up and carries a copy of input.
            page.wait_for_function("backupInput?.readyState==='open'&&backupSignal?.readyState==='open'",timeout=40000)
            print('BACKUP: input channel open',flush=True)
            deadline=time.time()+10
            while 'BACKUP_CONNECTED' not in host_log() and time.time()<deadline:time.sleep(0.2)
            assert 'BACKUP_CONNECTED' in host_log() and 'BACKUP_INPUT open' in host_log(),host_log()
            assert 'CLIENT kind=browser' in host_log()
            assert ' cellular client' in host_log(),'network choice did not reach the host'
            # 2. Media moves to a fresh TCP connection and back, without ending the session.
            def frames():
                return page.evaluate("(async()=>{const s=await (mediaPeer||pc).getStats();return [...s.values()].find(v=>v.type==='inbound-rtp'&&v.kind==='video')?.framesDecoded||0})()")
            # The first connection reports a lost path while the backup is open: no stop, media moves.
            page.evaluate("firstPathState('disconnected')")
            assert page.evaluate("document.querySelector('#connecting').textContent")=='网络波动，正在恢复…'
            page.wait_for_function("mediaPeer!==null&&mediaPath.mode==='tcp'",timeout=30000)
            assert page.evaluate("graceStart")==0 and page.evaluate("document.querySelector('#viewer').hidden")==False
            print('MEDIA: recovered on TCP after the first path was reported lost',flush=True)
            page.wait_for_timeout(1500)
            a=frames();page.wait_for_timeout(1500);b=frames()
            assert b>a+10,(a,b)
            page.evaluate("switchMedia('udp','test')")
            page.wait_for_function("mediaPath.mode==='udp'",timeout=30000)
            print('MEDIA: switched back to UDP',flush=True)
            page.wait_for_timeout(1500)
            a=frames();page.wait_for_timeout(1500);b=frames()
            assert b>a+10,(a,b)
            # 3. Losing the first connection does not end the session: input flows over the backup.
            page.evaluate("pc.close()")
            page.wait_for_timeout(1500)
            assert page.evaluate("document.querySelector('#viewer').hidden")==False,'session ended with the backup open'
            screen=page.locator('#screen').bounding_box()
            scale=min(screen['width']/640,screen['height']/360)
            left=screen['x']+(screen['width']-640*scale)/2
            top=screen['y']+(screen['height']-360*scale)/2
            page.locator('#hideTools').click()
            page.mouse.click(left+100*scale,top+120*scale)
            deadline=time.time()+10
            while 'TEST_INPUT 3 100 120 0 1' not in host_log() and time.time()<deadline:time.sleep(0.2)
            assert 'TEST_INPUT 3 100 120 0 1' in host_log(),'click did not reach the host over the backup'
            print('BACKUP: input still reaches the host after the first connection closed',flush=True)
            page.locator('#showTools').click()
            page.locator('#disconnect').click()
            page.wait_for_selector('#home',state='visible')
            page.wait_for_timeout(1200)
            assert not errors,errors
            log=viewer_log()
            for token in ('SESSION_START client=browser','BACKUP_OFFER','BACKUP_INPUT open','MEDIA_SWITCH tcp reason=disconnected','MEDIA_SWITCHED tcp','ICE_RECOVERY_WAIT backup','MEDIA_SWITCHED udp','PATH ','STOP reason='):
                assert token in log,(token,log)
            import re
            assert not re.search(r'\b\d{1,3}(?:\.\d{1,3}){3}\b',log),'an address leaked into the viewer log'
            print('PASS: backup connection, TCP/UDP media switch, input over backup, preferences and viewer log.',flush=True)
        except Exception:
            page.screenshot(path=str(directory/'failure.png'))
            print('Failure artifacts:',directory,flush=True)
            print('--- viewer log ---\n'+viewer_log()[-3000:],flush=True)
            print('--- host log ---\n'+host_log()[-3000:],flush=True)
            raise
        finally:
            context.close()
            if os.environ.get('RDPPLUS_KEEP_FIXTURE')!='1':
                (directory/'done').write_text('done')

if __name__=='__main__':main()
