"""Sharing UI/lifetime regression with a synthetic, non-elevated consent fixture."""
import json,os,sys
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
sys.stdout.reconfigure(encoding='utf-8')
sys.path.insert(0,str(ROOT/'deps/test-python'))
from playwright.sync_api import sync_playwright
fixture=json.loads((ROOT/'tmp/browser-fixture.json').read_text())
directory=Path(fixture['dir']).resolve();assert directory.is_relative_to(ROOT/'tmp')
with sync_playwright() as p:
    context=p.chromium.launch_persistent_context(str(directory/'admin-browser'),executable_path=str(Path(os.environ['ProgramFiles'])/'Google/Chrome/Application/chrome.exe'),headless=True,viewport={'width':1280,'height':960})
    try:
        page=context.pages[0];page.goto(fixture['url'])
        page.wait_for_function("()=>typeof api==='function'")
        page.evaluate("api('register',{username:'admin-fixture',password:'fixture-pass-123'})")
        page.evaluate('refresh()')
        page.locator('#adminControl').check()
        assert page.locator('#adminHint').is_visible()
        (directory/'cancel-admin').write_text('simulate user declining consent')
        page.locator('#share').click()
        page.wait_for_function("()=>!shareBusy && document.querySelector('#notice').textContent.includes('未启用管理员控制')",timeout=40000)
        state=page.evaluate("api('status')")
        assert not state['sharing'] and not state['adminSharing']
        assert page.locator('#share').is_enabled() and page.locator('#adminControl').is_enabled()
        (directory/'cancel-admin').unlink()
        (directory/'fail-admin').write_text('simulate native startup failure')
        page.locator('#share').click()
        page.wait_for_function("()=>!shareBusy && document.querySelector('#notice').textContent.includes('被控端未能就绪')",timeout=40000)
        state=page.evaluate("api('status')")
        assert not state['sharing'] and not state['adminSharing']
        assert page.locator('#share').is_enabled() and page.locator('#adminControl').is_enabled()
        (directory/'fail-admin').unlink()
        page.locator('#share').click()
        page.wait_for_function("()=>!shareBusy && state.sharing && state.adminSharing",timeout=40000)
        assert page.locator('#adminControl').is_disabled()
        assert page.locator('#shareHint').inner_text()=='已允许控制管理员窗口'
        assert page.locator('#notice').is_hidden()
        page.screenshot(path=str(directory/'admin-sharing.png'),full_page=True,mask=[page.locator('#myDevice'),page.locator('#myCode')])
        # The managed native entry point must create status and watch its stop file.
        session=max(directory.glob('session-*'),key=lambda s:s.stat().st_mtime_ns)
        assert (session/'host-status.txt').read_text().strip()=='waiting'
        assert 'TEST FIXTURE:' in (session/'rdpplus-host.exe.log').read_text()
        page.locator('#share').click()
        page.wait_for_function('()=>!shareBusy && !state.sharing',timeout=30000)
        assert (session/'host-status.txt').read_text().strip()=='stopped'
        assert not page.evaluate("api('status')")['adminSharing']
        page.locator('#adminControl').uncheck()
        page.locator('#share').click()
        page.wait_for_function('()=>!shareBusy && state.sharing && !state.adminSharing',timeout=40000)
        page.locator('#share').click()
        page.wait_for_function('()=>!shareBusy && !state.sharing',timeout=30000)
        page.locator('#adminControl').check()
        page.locator('#share').click()
        page.wait_for_function('()=>!shareBusy && state.sharing && state.adminSharing',timeout=40000)
        session=max(directory.glob('session-*'),key=lambda s:s.stat().st_mtime_ns)
        page.close()
        page=context.new_page();page.goto(fixture['url'])
        page.wait_for_function('()=>state.sharing && state.adminSharing')
        assert page.locator('#adminControl').is_checked()
        page.evaluate("api('shutdown')")
        assert (session/'host-status.txt').read_text().strip()=='stopped'
        print('PASS: consent cancellation and native startup failure restore controls; managed host ready/logging/stop; ordinary sharing; closing and reopening preserves admin sharing; shutdown stops host. No actual elevation tested.')
    finally:
        context.close();(directory/'done').write_text('done')
