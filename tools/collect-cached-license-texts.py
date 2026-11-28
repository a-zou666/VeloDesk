"""Retrieve small license texts omitted from crates, at the published VCS revision."""
import concurrent.futures,hashlib,json,tomllib,urllib.request,urllib.error
from pathlib import Path
root=Path(__file__).resolve().parents[1]
registry=root/'.cache/cargo/registry/src/rsproxy.cn-e3de039b2554c837'
cache=root/'.cache/license-texts';cache.mkdir(parents=True,exist_ok=True)
inventory=json.loads((root/'output/windows/Rust-NOTICE.inventory.json').read_text(encoding='utf-8'))
names=['LICENSE','LICENSE-MIT','LICENSE-APACHE','LICENSE.md','LICENSE.txt','LICENSE-MIT.txt','LICENSE-APACHE.txt','LICENSE-APACHE2','LICENSE-APACHE-2.0','LICENSE.BSL','COPYING','LICENCE']
def collect(package):
 directory=registry/(package['package']+'-'+package['version'])
 manifest=tomllib.loads((directory/'Cargo.toml').read_text(encoding='utf-8'))['package']
 vcs=json.loads((directory/'.cargo_vcs_info.json').read_text(encoding='utf-8'))
 revision=vcs['git']['sha1'];repository=manifest['repository'].removesuffix('.git').rstrip('/')
 assert repository.startswith('https://github.com/'),repository
 base=repository.replace('https://github.com/','https://raw.githubusercontent.com/')+'/'+revision+'/'
 output=cache/(package['package']+'-'+package['version']);output.mkdir(exist_ok=True)
 records=[]
 for name in names:
  url=base+name
  try:
   with urllib.request.urlopen(url,timeout=10)as response:body=response.read(200001)
  except urllib.error.HTTPError as e:
   if e.code==404:continue
   raise
  assert len(body)<=200000,'license file exceeds small-file limit'
  (output/name).write_bytes(body)
  records.append({'file':name,'url':url,'sha256':hashlib.sha256(body).hexdigest()})
  # One complete license suffices for OR licenses; selected text is bundled.
  if records:break
 assert records,(package['package'],revision)
 (output/'sources.json').write_text(json.dumps(records,indent=2),encoding='utf-8')
 return package['package']
missing=[p for p in inventory if not p['files']]
with concurrent.futures.ThreadPoolExecutor(max_workers=8)as executor:
 completed=list(executor.map(collect,missing))
print(json.dumps({'license_packages':completed,'cache':str(cache)},ensure_ascii=False))
