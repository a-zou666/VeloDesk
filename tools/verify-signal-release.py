"""Pinned release checks using disposable accounts/devices; never print credentials.
The manifest contains only test account names/IDs, for scoped offline cleanup.
"""
import argparse,base64,hashlib,hmac,importlib.util,json,secrets,time
from pathlib import Path
from urllib.parse import urlsplit,urlencode
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
ROOT=Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('publiccheck',ROOT/'tools/verify-public.py')
public=importlib.util.module_from_spec(spec);spec.loader.exec_module(public)
def enc(b):return base64.urlsafe_b64encode(b).decode().rstrip('=')
def dec(s):return base64.urlsafe_b64decode(s+'='*(-len(s)%4))
def secret():return enc(secrets.token_bytes(32))
def seal(key,text):
    nonce=secrets.token_bytes(12);return enc(nonce+AESGCM(key).encrypt(nonce,text.encode(),b'rdpplus-device-v1'))
def openbox(key,box):
    b=dec(box);return AESGCM(key).decrypt(b[:12],b[12:],b'rdpplus-device-v1').decode()
def signed(key,kind,nonce,sdp):return 'rp1:'+nonce+':'+enc(hmac.new(key.encode(),(kind+'\n'+nonce+'\n'+sdp).encode(),hashlib.sha256).digest())+'\n'+sdp
def unseal(key,kind,nonce,text):
    header,sdp=text.split('\n',1);assert header==signed(key,kind,nonce,sdp).split('\n',1)[0],'signature mismatch';return sdp

class ReleaseCheck:
    def __init__(self,config,manifest):
        self.config=config;self.endpoint=urlsplit(config['server']);self.manifest=Path(manifest)
        self.record={'prefix':'t10_'+secrets.token_hex(6)+'_','accounts':[],'devices':[],'grants':[]}
        self.checks=[];self.rooms=[];self.save()
    def save(self):self.manifest.write_text(json.dumps(self.record),encoding='utf-8')
    def call(self,method,path,token='',body='',status=200):
        c=public.Pinned(self.endpoint,self.config['pin'])
        try:
            c.request(method,path,body,{'Authorization':'Bearer '+token,'Content-Type':'application/json'})
            r=c.getresponse();data=r.read(262145)
            if r.status!=status or len(data)>262144:raise RuntimeError(f'{method} {path.split("?")[0]} expected {status}, got {r.status}')
            return data.decode()
        finally:c.close()
    def api(self,action,fields=None,token='',status=200):
        text=self.call('POST','/v2/action',token,json.dumps(dict(fields or {},action=action)),status)
        return json.loads(text) if status==200 else None
    def account(self,suffix):
        name=self.record['prefix']+suffix;self.record['accounts'].append(name);self.save()
        salt=secrets.token_hex(32);password=secret();keys=hashlib.pbkdf2_hmac('sha256',password.encode(),bytes.fromhex(salt),210000,64)
        token=self.api('register',{'username':name,'salt':salt,'password':keys[:32].hex()})['token']
        assert self.api('salt',{'username':name})['salt']==salt
        return dict(name=name,token=token,password=keys[:32].hex(),vault=keys[32:])
    def new_room(self,owner,pair):
        reg=json.loads(self.call('POST','/v1/register',owner['token'],json.dumps({'clientToken':hashlib.sha256(pair.encode()).hexdigest()}),201))
        self.rooms.append(reg);return reg
    def publish(self,owner,device,reg,pair,grant=None):
        code=''.join(str(secrets.randbelow(10)) for _ in range(6));salt=secrets.token_hex(32)
        key=hashlib.pbkdf2_hmac('sha256',code.encode(),bytes.fromhex(salt),100000,32)
        link='rdpplus://pair?'+urlencode(dict(host=self.endpoint.hostname,port=self.endpoint.port,pin=self.config['pin'],room=reg['room'],key=pair))
        fields=dict(device=device['device'],room=reg['room'],revision=device['revision'],box=seal(owner['vault'],link),guestBox=seal(key,link),salt=salt,proof=hashlib.sha256((salt+code).encode()).hexdigest(),codeUntil=int(time.time())+600,grantBoxes={})
        if grant:fields['grantBoxes'][grant['grant']]=seal(dec(grant['grantKey']),link)
        self.api('publish',fields,device['deviceToken'])
        return fields,code,key,link
    def connect_wire(self,reg,pair,quality,takeover):
        query='?room='+reg['room'];client=hashlib.sha256(pair.encode()).hexdigest()
        sdp='v=0\r\ns=T10 synthetic SDP\r\na=x-rdpplus-client:android\r\na=x-rdpplus-quality:'+quality+'\r\n'
        self.call('POST','/v1/offer'+query,'wrong',signed(pair,'offer',secret(),sdp),401)
        self.call('POST','/v1/offer'+query,client,sdp,400)
        exchange=self.call('POST','/v1/offer'+query,client,signed(pair,'offer',secret(),sdp),201)
        def answer(exchange):
            pending=self.call('GET','/h/v1/pending'+query,reg['hostToken'])
            assert pending.startswith(exchange+'\n')
            envelope=pending.split('\n',1)[1];nonce=envelope.split(':',2)[1];assert unseal(pair,'offer',nonce,envelope)==sdp
            self.call('PUT','/h/v1/answer'+query+'&id='+exchange,reg['hostToken'],signed(pair,'answer',exchange,sdp),204)
            assert unseal(pair,'answer',exchange,self.call('GET','/v1/answer'+query+'&id='+exchange,client))==sdp
        answer(exchange)
        ice=json.loads(self.call('GET','/v1/ice'+query,client));assert len(ice['urls'])>=2 and ice['username'] and ice['password']
        if takeover:
            time.sleep(1.05) # Existing one-offer-per-second limit remains in force.
            self.call('POST','/v1/offer'+query,'wrong',signed(pair,'offer',secret(),sdp),401)
            next_id=self.call('POST','/v1/offer'+query,client,signed(pair,'offer',secret(),sdp),201)
            assert next_id!=exchange
            self.call('DELETE','/v1/session'+query+'&id='+exchange,client,status=409)
            exchange=next_id;answer(exchange)
            self.checks.append('authenticated takeover 201; unauthorized 401; stale ID 409')
        self.call('DELETE','/v1/session'+query+'&id='+exchange,client,status=204)
    def session(self,owner,other,kind,extended):
        device=self.api('bind',{'name':'T10 disposable '+(kind or 'legacy')},owner['token'])
        self.record['devices'].append(device['device']);self.save()
        pair=secret();reg=self.new_room(owner,pair)
        fields,code,key,link=self.publish(owner,device,reg,pair)
        self.api('grants',{'device':device['device']},other['token'],403)
        args={'device':device['device'],'code':code,'remember':True,'name':'T10 Android contract'}
        if kind:args['kind']=kind
        grant=self.api('resolve',args)
        self.record['grants'].append(grant['grant']);self.save()
        assert openbox(key,grant['box'])==link
        fields['grantBoxes'][grant['grant']]=seal(dec(grant['grantKey']),link)
        self.api('publish',fields,device['deviceToken'])
        restored=self.api('grant-connect',{'grant':grant['grant'],'grantToken':grant['grantToken']})
        assert openbox(dec(grant['grantKey']),restored['box'])==link
        self.connect_wire(reg,pair,'smooth' if kind else 'fast',extended)
        if extended:
            assert self.api('grant-capabilities')['holderRevoke']
            items=self.api('grants',{'device':device['device']},owner['token'])['grants'];assert len(items)==1
            assert items[0]['kind']==(kind or 'unknown') and items[0]['lastConnected']>0 and items[0]['expires']>time.time()
            self.api('grant-revoke',{'grant':grant['grant'],'grantToken':secret()},other['token'],403)
            self.api('grant-revoke',{'grant':grant['grant']},owner['token'],403)
            self.api('grant-revoke',{'grant':grant['grant'],'grantToken':grant['grantToken']})
            assert self.api('grants',{'device':device['device']},owner['token'])['grants']==[]
            self.api('grant-connect',{'grant':grant['grant'],'grantToken':grant['grantToken']},status=403)
            self.checks.append('holder revoke; other credentials denied; revoked grant rejected; metadata present')
        self.checks.append(('new Android fields' if kind else 'legacy Android fields')+' registration/pairing/signed offer-answer/grant reconnect')
        return dict(owner=owner,device=device,grant=grant,pair=pair)
    def resume_saved(self,seed,metadata=False):
        owner,device,grant=seed['owner'],seed['device'],seed['grant']
        owner['token']=self.api('login',{'username':owner['name'],'password':owner['password']})['token']
        items=self.api('grants',{'device':device['device']},owner['token'])['grants'];assert any(g['id']==grant['grant'] for g in items)
        pair=secret();reg=self.new_room(owner,pair);_,_,_,link=self.publish(owner,device,reg,pair,grant)
        restored=self.api('grant-connect',{'grant':grant['grant'],'grantToken':grant['grantToken']})
        assert openbox(dec(grant['grantKey']),restored['box'])==link
        if metadata:
            item=self.api('grants',{'device':device['device']},owner['token'])['grants'][0]
            assert item['lastConnected']>0
        self.connect_wire(reg,pair,'fast',False)
    def cleanup_rooms(self):
        for reg in self.rooms:
            # A grant revoke intentionally invalidates its room before cleanup.
            c=public.Pinned(self.endpoint,self.config['pin'])
            try:
                c.request('DELETE','/h/v1/unregister?room='+reg['room'],headers={'Authorization':'Bearer '+reg['hostToken']})
                response=c.getresponse();response.read();assert response.status in (204,404)
            finally:c.close()
        self.rooms=[]
    def run(self):
        assert self.call('GET','/healthz')=='rdpplus-public-v1'
        owner=self.account('owner');other=self.account('other')
        self.api('logout',token=other['token']);self.api('devices',token=other['token'],status=401)
        other['token']=self.api('login',{'username':other['name'],'password':other['password']})['token']
        try:
            self.session(owner,other,'',True);self.session(owner,other,'android',True)
        finally:self.cleanup_rooms()
        print('PASS: pinned registration/login, old/new Android request contracts, signed exchanges, takeover, holder revocation and metadata; disposable records recorded for cleanup.')
        return self.checks

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--config',required=True);parser.add_argument('--manifest',required=True);args=parser.parse_args()
    c=ReleaseCheck(json.loads(Path(args.config).read_text(encoding='utf-8-sig')),args.manifest)
    c.run()
if __name__=='__main__':main()
