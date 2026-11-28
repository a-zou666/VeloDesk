"""Smoke-check the deployed account store with an isolated disposable login."""
import hashlib
import importlib.util
import json
from pathlib import Path
import secrets
from urllib.parse import urlsplit

ROOT=Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('publiccheck',ROOT/'tools/verify-public.py')
module=importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
config=json.loads((ROOT/'output/server/public-server.json').read_text(encoding='utf-8-sig'))
endpoint=urlsplit(config['server'])
def call(action,fields=None,token='',expected=200):
    c=module.Pinned(endpoint,config['pin'])
    try:
        c.request('POST','/v2/action',json.dumps(dict(fields or {},action=action)),{'Authorization':'Bearer '+token,'Content-Type':'application/json'})
        r=c.getresponse();b=r.read(262144)
        assert r.status==expected,(action,r.status)
        return json.loads(b) if expected==200 else None
    finally:c.close()
username='release_check_'+secrets.token_hex(5)
salt=secrets.token_hex(32)
key=hashlib.pbkdf2_hmac('sha256',secrets.token_bytes(32),bytes.fromhex(salt),210000,64)[:32].hex()
session=call('register',{'username':username,'password':key,'salt':salt})['token']
assert call('salt',{'username':username})['salt']==salt
assert call('devices',token=session)['devices']==[]
call('logout',token=session)
call('devices',token=session,expected=401)
session=call('login',{'username':username,'password':key})['token']
call('logout',token=session)
print('PASS: deployed pinned account API, persistent registration/login, empty ownership, revoked login rejection; no credentials logged.')
