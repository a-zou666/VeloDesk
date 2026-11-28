"""Exercise the Windows web client against the opt-in synthetic Go fixture."""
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
            if os.environ.get('RDPPLUS_VERIFY_ADMIN') == '1':
                page.locator('#adminControl').check()
            page.locator('#share').click()
            page.wait_for_function("document.querySelector('#myCode').textContent.match(/^\\d{6}$/)",timeout=40000)
            page.screenshot(path=str(directory/'windows-home.png'),full_page=True)
            dev=page.locator('#myDevice').inner_text().replace(' ','')
            code=page.locator('#myCode').text_content()
            page.locator('#qrButton').click()
            page.wait_for_selector('#modalBody img')
            page.screenshot(path=str(directory/'windows-qr.png'))
            page.locator('#closeModal').click()
            page.locator('#connectTab').click()
            page.locator('#device').fill(dev)
            page.locator('#code').fill(code)
            page.locator('#remember').check()
            page.locator('#connectForm button[type=submit]').click()
            page.wait_for_function("document.querySelector('#video').videoWidth===640 && document.querySelector('#metrics').textContent.includes('FPS') && !document.querySelector('#metrics').textContent.includes('— FPS')",timeout=70000)
            page.wait_for_timeout(4000)
            metrics=page.locator('#metrics').inner_text()
            assert '输入往返' in metrics and '缓冲' in metrics and '解码' in metrics,metrics
            print('FAST120:',metrics,flush=True)
            assert '640×360' in metrics
            import re
            fps=int(re.search(r'(\d+) FPS',metrics).group(1))
            assert 90<=fps<=145,metrics
            audio=page.evaluate("async()=>{const stats=await pc.getStats();return Array.from(stats.values()).find(s=>s.type==='inbound-rtp'&&s.kind==='audio')}")
            assert audio and audio.get('totalSamplesReceived',0)>0,audio
            assert audio.get('totalAudioEnergy',0)>0,audio
            print('AUDIO: received Opus samples and nonzero energy',flush=True)
            page.wait_for_function("clipboardDC?.readyState==='open'")
            page.evaluate("api('clipboard-set',{handle,text:'Local clipboard 测试'})")
            page.wait_for_timeout(800)
            state=page.evaluate("api('status')")
            assert 'server' not in state and 'pin' not in state and 'links' not in state,state.keys()
            assert page.locator('#pairLink,#copyLink,#settings').count()==0
            # Click all four video corners in the actual CSS letterbox geometry.
            screen=page.locator('#screen').bounding_box()
            width,height=screen['width'],screen['height']
            scale=min(width/640,height/360)
            left=screen['x']+(width-640*scale)/2
            top=screen['y']+(height-360*scale)/2
            page.locator('#hideTools').click()
            for x,y in ((0,0),(639,0),(0,359),(639,359)):
                page.mouse.click(left+x*scale,top+y*scale)
            page.keyboard.press('Control+KeyC')
            page.keyboard.press('KeyA')
            page.locator('#showTools').click()
            page.locator('#sendText').click()
            page.get_by_label('发送文字').fill('你好🙂')
            page.locator('#modalSubmit').click()
            page.screenshot(path=str(directory/'windows-viewer.png'))
            page.locator('#sessionQuality').select_option('fast')
            page.wait_for_function("document.querySelector('#video').videoWidth===640 && /(?:1[2-6][0-9]) FPS/.test(document.querySelector('#metrics').textContent)",timeout=70000)
            print('ULTRA144:',page.locator('#metrics').inner_text(),flush=True)
            page.locator('#disconnect').click()
            page.wait_for_selector('#home',state='visible')
            page.locator('#devicesTab').click()
            page.locator('#savedList').get_by_role('button',name='连接',exact=True).click()
            page.wait_for_function("document.querySelector('#video').videoWidth===640",timeout=70000)
            page.locator('#disconnect').click()
            page.wait_for_selector('#home',state='visible')
            page.locator('#shareTab').click()
            page.locator('#grants').click()
            page.get_by_role('button',name='撤销',exact=True).click()
            page.wait_for_function("document.querySelector('#share').textContent==='开启远程协助'",timeout=20000)
            assert not errors,errors
            log_name='rdpplus-host.exe.log' if os.environ.get('RDPPLUS_VERIFY_ADMIN') == '1' else 'rdpplus-media-test-host.exe.log'
            logs='\n'.join(f.read_text(encoding='utf-8',errors='replace') for f in directory.glob('session-*/'+log_name))
            for x,y in ((0,0),(639,0),(0,359),(639,359)):
                assert f'TEST_INPUT 3 {x} {y} 0 1' in logs, f'missing corner {x},{y}'
            assert 'TEST_KEY 29 1' in logs and 'TEST_KEY 29 0' in logs
            assert 'TEST_TEXT units=4' in logs
            assert 'TEST_CLIPBOARD units=18' in logs
            assert 'ENCODER NVIDIA NVENC H264' in logs
            assert ' 120 fps, ' in logs and ' 144 fps, ' in logs
            print('PASS: account, device code, QR, saved grant, real video/stats, corner input, keyboard/text, quality reconnect, revocation; no OS input injected.',flush=True)
        except Exception:
            page.screenshot(path=str(directory/'failure.png'))
            (directory/'errors.json').write_text(json.dumps(errors),encoding='utf-8')
            print('Failure artifacts:',directory,flush=True)
            print('Visible status:',page.locator('#notice').inner_text(),page.locator('#metrics').inner_text(),flush=True)
            raise
        finally:
            context.close()
            if os.environ.get('RDPPLUS_KEEP_FIXTURE')!='1':
                (directory/'done').write_text('done')

if __name__=='__main__':main()
