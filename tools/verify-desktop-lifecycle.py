"""Headless view lifecycle checks; all shared media comes from the synthetic host."""
import json
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'deps/test-python'))
from playwright.sync_api import sync_playwright

fixture = json.loads((ROOT / 'tmp/browser-fixture.json').read_text())
directory = Path(fixture['dir']).resolve()
assert directory.is_relative_to(ROOT / 'tmp')
errors = []
with sync_playwright() as p:
    context = p.chromium.launch_persistent_context(
        str(directory / 'browser'), headless=True, bypass_csp=True,
        executable_path=str(Path(os.environ['ProgramFiles']) / 'Google/Chrome/Application/chrome.exe'),
        viewport={'width': 1280, 'height': 950}, args=['--disable-extensions', '--no-first-run', '--mute-audio'])
    try:
        page = context.pages[0]
        page.on('pageerror', lambda e: errors.append(str(e)))
        page.goto(fixture['url'])
        page.locator('#trayHint').wait_for(state='visible')
        page.locator('#account').click()
        page.get_by_label('账号', exact=True).fill('tray-view-test')
        page.get_by_label('密码（至少 10 位）', exact=True).fill('fixture-password-123')
        page.get_by_text('没有账号？注册', exact=True).click()
        page.locator('#modalSubmit').click()
        page.wait_for_function("document.querySelector('#username').textContent==='tray-view-test'")
        page.locator('#shareTab').click()  # sidebar tab scrolls to the section; controls are always visible
        page.locator('#share').click()
        page.wait_for_function("document.querySelector('#myCode').textContent.match(/^\\d{6}$/)", timeout=40000)
        before = page.evaluate("api('status')")
        assert before['tray'] and before['sharing']
        page.close()
        page = context.new_page()
        page.on('pageerror', lambda e: errors.append(str(e)))
        page.goto(fixture['url'])
        page.locator('#trayHint').wait_for(state='visible')
        page.locator('#shareTab').click()
        page.wait_for_function("document.querySelector('#share').textContent==='停止共享'")
        after = page.evaluate("api('status')")
        assert after['sharing'] and before['info']['code'] == after['info']['code']
        # Hide test credentials from the visual artifact.
        page.screenshot(path=str(directory / 'tray-home.png'), full_page=True,
                        mask=[page.locator('#myDevice'), page.locator('#myCode')])
        page.evaluate("api('stop')")
        page.evaluate("refresh()")
        assert page.locator('#share').inner_text() == '允许连接'
        page.evaluate("api('shutdown')")
        page.evaluate("refresh()")
        assert page.locator('#share').is_disabled()
        assert page.locator('#notice').inner_text() == 'RDPPlus 正在退出'
        assert not errors, errors
        print('PASS: tray hint; closing/reopening preserves sharing; stop updates view; shutdown disables actions without refresh recursion')
        print('Preview:', directory / 'tray-home.png')
    finally:
        context.close()
        (directory / 'done').write_text('done')
