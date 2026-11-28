"""Isolated loopback fixture exercises the real Rust HTTP bridge and UI callbacks."""
import base64
import copy
import io
import json
import os
from pathlib import Path
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / 'output/rust-r1/interaction'
OUT.mkdir(exist_ok=True)
state = json.loads((ROOT / 'tools/rust-r1/connected.json').read_text(encoding='utf-8'))
state['status']['version'] = 'R1-fixture'
grants = [{'id':'owner-grant-a','name':'测试手机','expires':2000000000,'lastConnected':1700000000},
          {'id':'owner-grant-b','name':'测试平板','expires':2000000000,'lastConnected':0}]
actions = []
bitmap = io.BytesIO()
Image.new('RGB', (32, 32), 'white').save(bitmap, format='PNG')
qr = 'data:image/png;base64,' + base64.b64encode(bitmap.getvalue()).decode()

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass  # Test server intentionally logs action names below, never request secrets.

    def do_POST(self):
        assert self.path == '/api'
        assert self.headers['Authorization'] == 'Bearer ' + 'a'*43
        assert self.headers['Origin'] == f'http://127.0.0.1:{self.server.server_port}'
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        action = request['action']
        actions.append(action)
        code, response = 200, {'ok': True}
        if action == 'status':
            response = state['status']
        elif action == 'prefs':
            if request.get('quality') == 'fast':
                code, response = 400, {'error':'夹具模拟保存失败'}
            else:
                for name in ('quality', 'network'):
                    if name in request:
                        state['prefs'][name] = request[name]
                response = state['prefs']
        elif action == 'devices':
            response = {'devices':state['devices']}
        elif action == 'grant-capabilities':
            response = {'holderRevoke':True}
        elif action == 'forget':
            state['status']['saved'] = [s for s in state['status']['saved'] if s['grant'] != request['grant']]
        elif action == 'grants':
            response = {'grants':grants}
        elif action == 'revoke':
            grants[:] = [g for g in grants if g['id'] != request['grant']]
        elif action == 'stop':
            state['status'].update(sharing=False, phase=None, info=None)
        elif action == 'share':
            state['status'].update(sharing=True, phase='waiting', info={'device':'123456789','code':'654321','expires':2000000000,'qr':True})
        elif action == 'qr':
            response = {'image':qr}
        elif action == 'logout':
            state['status'].update(username='', sharing=False, phase=None, info=None)
        elif action == 'login':
            assert request['password'] == 'fixture-password'
            state['status']['username'] = request['username']
        else:
            raise AssertionError('Unexpected fixture action: ' + action)
        data = json.dumps(response, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
    worker = threading.Thread(target=server.serve_forever, daemon=True)
    worker.start()
    window = OUT / 'window.json'
    window.write_text(json.dumps({'url':f'http://127.0.0.1:{server.server_port}/#'+'a'*43}))
    env = dict(os.environ, SLINT_SCALE_FACTOR='1.5', RDPPLUS_R1_ERROR=str(OUT/'error.json'))
    process = subprocess.run([str(ROOT/'.cache/rust-target/x86_64-pc-windows-msvc/release/rdpplus.exe'),
                              '--window-state',str(window),'--exercise-report',str(OUT/'report.json'),
                              '--width','1366','--height','768'],cwd=ROOT,env=env,timeout=50)
    server.shutdown()
    worker.join()
assert process.returncode == 0, f'R1 exit {process.returncode}'
report = json.loads((OUT/'report.json').read_text())
report['actions'] = actions
report['loopback_only'] = True
(OUT/'report.json').write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding='utf-8')
assert report['passed'], report
assert actions.count('stop') == 2 and actions.count('share') == 2, actions
print(json.dumps(report,ensure_ascii=False))
