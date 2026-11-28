"""T9 Edge render matrix and user-visible interaction regressions. No live host."""
import json, mimetypes, sys, time
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'deps/test-python'))
if sys.version_info[:2]==(3,13):sys.path.insert(0,str(ROOT/'tmp/py-deps'))
from playwright.sync_api import sync_playwright
WEB=ROOT/'services/signal/desktop';OUT=ROOT/'tmp/ui-shots';OUT.mkdir(parents=True,exist_ok=True)
EDGE=Path('C:/Program Files (x86)/Microsoft/EdgeCore/152.0.4191.66/msedge.exe')
assert EDGE.exists()
checks=[]
def check(label,condition):
    checks.append({'check':label,'pass':bool(condition)})
    if not condition: raise AssertionError(label)

class Fixture:
    def __init__(self):
        self.state=dict(username='',sharing=False,canShare=False,configured=True,tray=True,device='123456789',name='办公室电脑',saved=[dict(id='987654321',name='家里台式机',grant='saved')])
        self.supported=True;self.expired=False;self.calls=[];self.fail_owned=False
    def route(self,route):
        req=route.request
        if req.method=='POST':
            data=json.loads(req.post_data);action=data['action'];self.calls.append(data)
            out={};status=200
            if action=='status':out=self.state
            elif action=='prefs':out=dict(quality='smooth',network='auto')
            elif action=='devices':out={'devices':[dict(id='555666777',name='我的笔记本',online=True)]}
            elif action=='grant-capabilities':
                if self.supported:out={'holderRevoke':True}
                else:out={'error':'未知操作 (404)'};status=400
            elif action=='grants':out={'grants':[dict(id='g1',name='小米平板',kind='android',lastConnected=1700000000,expires=int(time.time())+86400*3)]}
            elif action in ['saved','owned']:
                out={'error':'授权已过期，请重新输入验证码连接 (410)' if self.expired else '无法连接设备服务'};status=400
            elif action=='forget' or action=='grant-revoke':self.state['saved']=[]
            elif action=='share':self.state.update(sharing=True,phase='waiting',info=dict(code='482916',device='123456789',expires=int(time.time())+40,qr=True))
            elif action=='stop':self.state.update(sharing=False,phase='idle')
            route.fulfill(status=status,content_type='application/json',body=json.dumps(out));return
        path=req.url.split('://',1)[1].split('/',1)[1].split('?',1)[0] or 'index.html'
        file=WEB/path
        if not file.is_file():route.fulfill(status=404,body='');return
        route.fulfill(status=200,content_type=mimetypes.guess_type(str(file))[0] or 'text/plain',body=file.read_bytes())

with sync_playwright() as p:
    browser=p.chromium.launch(executable_path=str(EDGE),headless=True)
    shots=[]
    for width,height in [(1280,720),(1366,768),(2560,1600)]:
        for scale in [1,1.5,2]:
            aw,ah=int(width/scale),int(height/scale)
            w,h=int(min(1180,aw*.9)),int(min(860,ah*.92))
            context=browser.new_context(viewport={'width':w,'height':h},screen={'width':aw,'height':ah},device_scale_factor=scale)
            page=context.new_page();f=Fixture();errors=[];page.on('pageerror',lambda e:errors.append(str(e)))
            page.route('http://rdp.test/**',f.route);page.goto('http://rdp.test/#fixture');page.wait_for_function("document.documentElement.dataset.desktop==='true'")
            page.wait_for_function("document.querySelector('#quality').options.length===5")
            layout=page.evaluate('''() => {
                const a=document.querySelector('aside'),r=a.getBoundingClientRect();
                const ids=['quickConnect','sideShare','shareTab','savedTab','devicesTab','account'];
                return {sidebarComplete:a.scrollHeight<=a.clientHeight+1 && ids.every(id=>{const b=document.getElementById(id).getBoundingClientRect();return b.top>=r.top && b.bottom<=r.bottom+1 && b.width>0;}),
                    sidebarLeft:r.left===0 && r.height===innerHeight, horizontalOverflow:document.documentElement.scrollWidth>innerWidth,
                    cardHeights:['connectSection','shareSection'].map(id=>document.querySelector('#'+id+' .card').getBoundingClientRect().height)};
            }''')
            name=f'edge-{width}x{height}-dsf{scale}.png';page.screenshot(path=str(OUT/name))
            shots.append(dict(file=name,workarea=[width,height],scale=scale,cssViewport=[w,h],**layout))
            check(name+' sidebar complete',layout['sidebarComplete'])
            check(name+' left sidebar retained',layout['sidebarLeft'])
            check(name+' no horizontal overflow',not layout['horizontalOverflow'])
            if w>900:check(name+' balanced cards',abs(layout['cardHeights'][0]-layout['cardHeights'][1])<2)
            check(name+' no JavaScript errors',not errors)
            context.close()
    context=browser.new_context(viewport={'width':1180,'height':800});page=context.new_page();f=Fixture();errors=[]
    page.on('pageerror',lambda e:errors.append(str(e)));page.route('http://rdp.test/**',f.route)
    page.goto('http://rdp.test/#fixture');page.wait_for_function("document.querySelector('#quality').options.length===5")
    check('shared quality labels and default',page.locator('#quality').input_value()=='smooth' and page.locator('#quality').all_text_contents()==page.locator('#sessionQuality').all_text_contents())
    check('no developer first-screen copy', '不用先点导航' not in page.locator('body').inner_text() and page.locator('#pageCount').count()==0)
    check('one security chip',page.locator('body').inner_text().count('安全连接已内置')==1)
    check('secondary body text at least 12px',page.locator('.sideNote small, .options .subtle, footer, #metrics').evaluate_all('items=>items.every(e=>parseFloat(getComputedStyle(e).fontSize)>=12)'))
    check('sharing options collapsed',not page.locator('.shareOptions').evaluate('e=>e.open'))
    check('no code means no hide button',not page.locator('#toggleCode').is_visible())
    check('only one sidebar connect action',page.locator('#connectTab').count()==0 and page.locator('#quickConnect').is_visible())
    page.locator('#quickConnect').click();check('primary connect action still focuses form',page.locator('#device').evaluate('e=>e===document.activeElement'))
    page.locator('#share').click();check('login explanation', '跨网络共享需要登录账号' in page.locator('#dialog').inner_text())
    page.get_by_role('button',name='改用局域网',exact=True).click();page.wait_for_function("document.querySelector('#sharingState').textContent==='等待连接'")
    check('LAN path sends LAN share',any(c['action']=='share' and c['lan'] for c in f.calls))
    check('code visible by default',not page.locator('#myCode').evaluate("e=>e.classList.contains('masked')"))
    check('last minute expiry warning',page.locator('#expiry').evaluate("e=>e.classList.contains('urgent') && parseFloat(getComputedStyle(e).fontSize)>=12"))
    page.locator('#toggleCode').click();check('hide code',page.locator('#myCode').evaluate("e=>e.classList.contains('masked')"))
    f.state['info']['code']='918273';page.evaluate('refresh()');check('automatic code refresh notice',page.locator('#codeUpdated').is_visible())
    page.on('dialog',lambda d:d.accept());page.locator('#rotateCode').click();page.wait_for_function("document.querySelector('#myCode').textContent==='482916'")
    check('manual code rotation stops then shares',[c['action'] for c in f.calls if c['action'] in ['stop','share']][-2:]==['stop','share'])
    f.state.update(phase='connected',controller={'kind':'Android 设备','since':'12:34:56'});page.evaluate('refresh()')
    check('active controller and time visible','Android 设备' in page.locator('#controllerBanner').inner_text() and '12:34:56' in page.locator('#controllerBanner').inner_text())
    page.locator('#disconnectController').click();page.wait_for_function("document.querySelector('#controllerBanner').hidden")
    check('immediate disconnect calls stop',[c['action'] for c in f.calls if c['action'] in ['stop','share']][-1]=='stop')
    page.locator('#device').fill('123-456-789');check('device input accepts separators',page.locator('#device').input_value()=='123 456 789')
    page.locator('#code').fill('123');page.locator('#connectForm button[type=submit]').click();check('Chinese validation', '6 位验证码' in page.locator('#notice').inner_text())
    f.expired=True;page.locator('#savedList').get_by_role('button',name='连接',exact=True).click();page.wait_for_function("document.querySelector('#dialog').open")
    check('expired record fills device',page.locator('#device').input_value()=='987 654 321')
    check('expired record offers local remove','从列表移除' in page.locator('#dialog').inner_text())
    page.locator('#closeModal').click();check('saved error survives refresh',page.locator('#savedList .deviceFeedback').inner_text().startswith('授权已过期'))
    page.evaluate('refresh()');check('saved error remains',page.locator('#savedList .deviceFeedback').inner_text().startswith('授权已过期'))
    f.supported=False;page.locator('#savedList').get_by_role('button',name='管理',exact=True).click();page.wait_for_function("document.querySelector('#dialog').open")
    check('old server revocation guidance','如需彻底取消' in page.locator('#dialog').inner_text());page.locator('#closeModal').click()
    f.supported=True;page.locator('#savedList').get_by_role('button',name='管理',exact=True).click();page.wait_for_function("document.querySelector('#dialog').open")
    check('remove and revoke distinct',page.get_by_role('button',name='从列表移除',exact=True).count()==1 and page.get_by_role('button',name='撤销授权',exact=True).count()==1)
    page.get_by_role('button',name='撤销授权',exact=True).click();page.wait_for_function("!document.querySelector('#dialog').open")
    check('holder revoke used',any(c['action']=='grant-revoke' for c in f.calls))
    page.locator('#grants').click();page.wait_for_function("document.querySelector('#dialog').open")
    body=page.locator('#dialog').inner_text();check('grant management details',all(x in body for x in ['小米平板','Android','上次连接','剩余 3 天','全部撤销']))
    page.get_by_role('button',name='全部撤销',exact=True).click();page.wait_for_timeout(50);check('revoke-all submitted',any(c['action']=='revoke-all' for c in f.calls))
    page.screenshot(path=str(OUT/'edge-grant-management.png'));page.locator('#closeModal').click()
    page.evaluate('capabilities=1;send=()=>true');page.locator('#sendText').evaluate('e=>e.click()')
    page.locator('#modalBody textarea').fill('你好🙂');page.locator('#modalSubmit').click()
    check('text feedback counts Unicode characters',page.locator('#notice').inner_text()=='已发送 3 个字')
    page.evaluate('send=()=>false');page.locator('#sendText').evaluate('e=>e.click()');page.locator('#modalBody textarea').fill('test');page.locator('#modalSubmit').click()
    check('failed text send never reports success',page.locator('#dialog').evaluate('e=>e.open') and '未完整发送' in page.locator('#modalError').inner_text());page.locator('#closeModal').click()
    f.state['username']='demo';page.evaluate('refresh(true)')
    check('no font glyph icons',page.locator('body').inner_text().count('⌘')==0 and page.locator('.device svg').count()>0)
    f.expired=False;page.locator('#deviceList').get_by_role('button',name='连接',exact=True).click()
    check('owned device error stays visible near viewport bottom',page.locator('#notice').is_visible() and '检查网络' in page.locator('#notice').inner_text() and page.locator('#notice').evaluate('e=>e.getBoundingClientRect().bottom<=innerHeight'))
    check('no script errors in interaction flow',not errors)
    context.close();browser.close()
    (OUT/'matrix.json').write_text(json.dumps(shots,ensure_ascii=False,indent=2),encoding='utf-8')
    (OUT/'checks.json').write_text(json.dumps(checks,ensure_ascii=False,indent=2),encoding='utf-8')
    print(f'PASS: {len(checks)} Edge layout/interaction checks; {len(shots)} scale/workarea screenshots.')
