"""Extract a pinned Microsoft C++ toolchain locally; no machine-wide installation."""
import argparse
import concurrent.futures
import hashlib
import json
import zipfile
import urllib.request
from pathlib import Path
import bootstrap_webrtc as download

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--arch', choices=['x64', 'arm64'], default='x64')
    args = parser.parse_args()
    lock_name = 'tools/msvc-arm64-packages.lock.json' if args.arch == 'arm64' else 'tools/msvc-packages.lock.json'
    lock=json.loads((ROOT/lock_name).read_text(encoding='utf-8'))
    destination=ROOT/'deps/msvc'
    for package in lock['packages']:
        for asset in package['payloads']:
            name=asset['fileName']; sha=asset['sha256']
            # VS manifest size is an estimate for some VSIX payloads. The signed
            # content hash is authoritative; obtain transfer size from the CDN.
            req=urllib.request.Request(asset['url'],headers={'Range':'bytes=0-0'})
            with urllib.request.urlopen(req,timeout=30) as response:
                span=response.headers.get('Content-Range','')
                size=int(span.rsplit('/',1)[1]) if '/' in span else int(response.headers['Content-Length'])
            archive=ROOT/'.cache/msvc-download'/name
            download.CACHE=archive.parent/name.removesuffix('.vsix')
            download.CACHE.mkdir(parents=True,exist_ok=True)
            download.SIZE=size
            if not archive.exists() or hashlib.sha256(archive.read_bytes()).hexdigest()!=sha:
                ranges=[(s,min(s+download.BLOCK-1,size-1)) for s in range(0,size,download.BLOCK)]
                with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                    futures=[pool.submit(download.fetch_block,asset['url'],s,e) for s,e in ranges]
                    for f in concurrent.futures.as_completed(futures):f.result()
                with archive.open('wb') as out:
                    for s,e in ranges:out.write((download.CACHE/f'{s}-{e}.part').read_bytes())
            if hashlib.sha256(archive.read_bytes()).hexdigest()!=sha:raise RuntimeError('MSVC package hash mismatch')
            with zipfile.ZipFile(archive) as z:
                for item in z.infolist():
                    name=item.filename.replace('\\','/')
                    if not name.startswith('Contents/') or item.is_dir():continue
                    target=destination/name.removeprefix('Contents/')
                    if not target.resolve().is_relative_to(destination.resolve()):raise RuntimeError('Unsafe archive path')
                    target.parent.mkdir(parents=True,exist_ok=True)
                    contents=z.read(item)
                    if not target.exists() or hashlib.sha256(target.read_bytes()).digest()!=hashlib.sha256(contents).digest():
                        target.write_bytes(contents)
            print('Verified and extracted',package['id'],flush=True)
    print('Portable toolchain:',destination,flush=True)


if __name__=='__main__':main()
