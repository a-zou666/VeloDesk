"""Fetch the pinned Windows dependency with bounded, resumable range requests."""
import argparse
import concurrent.futures
import hashlib
import json
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ARCH_SPECS = {
    'x64': {
        'version': '144.7559.12.0',
        'asset_api': 'https://api.github.com/repos/crow-misia/libwebrtc-bin/releases/assets/478765811',
        'size': 126519545,
        'sha256': '4bfcf703406e74bed4abc11fa2f738fb9f4be6f02267770b10b542861fc353c9',
        'target': 'deps/libwebrtc-win-x64.7z',
        'lock': 'deps/webrtc-lock.json',
        'cache': '.cache/webrtc-download',
    },
    'arm64': {
        'version': 'm144.7559.2.2',
        'asset_api': 'https://api.github.com/repos/shiguredo-webrtc-build/webrtc-build/releases/assets/345943306',
        'size': 687663576,
        'sha256': '8536883a1b533f3fced4a69d588dfc34773b242df8437879b59599be073041c3',
        'target': 'deps/libwebrtc-win-arm64.zip',
        'lock': 'deps/webrtc-arm64-lock.json',
        'cache': '.cache/webrtc-arm64-download',
    },
}
VERSION = ARCH_SPECS['x64']['version']
ASSET_API = ARCH_SPECS['x64']['asset_api']
SIZE = ARCH_SPECS['x64']['size']
SHA256 = ARCH_SPECS['x64']['sha256']
BLOCK = 2 * 1024 * 1024
CACHE = ROOT / '.cache' / 'webrtc-download'
CACHE.mkdir(parents=True, exist_ok=True)


def resolve_asset(asset_api=None):
    # Redirect is public, expiring access to a public release asset. Do not log it.
    req = urllib.request.Request((asset_api or ASSET_API) + '?download=1', headers={
        'Accept': 'application/octet-stream', 'User-Agent': 'RDPPlus-build/0.1', 'Range': 'bytes=0-0'})
    with urllib.request.urlopen(req, timeout=30) as response:
        if 'application/octet-stream' not in response.headers.get('Content-Type', ''):
            raise RuntimeError('GitHub returned metadata instead of the release asset')
        return response.url


def fetch_block(url, start, end):
    path = CACHE / f'{start}-{end}.part'
    expected = end - start + 1
    for attempt in range(5):
        offset = path.stat().st_size if path.exists() else 0
        if offset == expected:
            return path
        if offset > expected:
            raise RuntimeError(f'Invalid cached range: {path.name}')
        req = urllib.request.Request(url, headers={'Range': f'bytes={start+offset}-{end}', 'User-Agent': 'RDPPlus-build/0.1'})
        try:
            with urllib.request.urlopen(req, timeout=20) as response:
                wanted = f'bytes {start+offset}-{end}/{SIZE}'
                if response.status != 206 or response.headers.get('Content-Range') != wanted:
                    raise RuntimeError('Server did not honor requested range')
                with path.open('ab') as output:
                    while data := response.read(min(65536, expected-offset)):
                        output.write(data); output.flush(); offset += len(data)
                        if offset == expected:
                            return path
        except Exception:
            if attempt == 4:
                raise
            time.sleep(1 + attempt)
    raise RuntimeError(f'Incomplete range {start}-{end}')


def main():
    global VERSION, ASSET_API, SIZE, SHA256, CACHE
    parser = argparse.ArgumentParser()
    parser.add_argument('--arch', choices=['x64', 'arm64'], default='x64')
    args = parser.parse_args()
    spec = ARCH_SPECS[args.arch]
    VERSION = spec['version']
    ASSET_API = spec['asset_api']
    SIZE = spec['size']
    SHA256 = spec['sha256']
    CACHE = ROOT / spec['cache']
    CACHE.mkdir(parents=True, exist_ok=True)

    target = ROOT / spec['target']
    if target.exists() and hashlib.sha256(target.read_bytes()).hexdigest() == SHA256:
        print('Verified dependency already present', flush=True)
        return
    url = resolve_asset(ASSET_API)
    ranges = [(start, min(start+BLOCK-1, SIZE-1)) for start in range(0, SIZE, BLOCK)]
    # Reuse verified byte ranges from prior interrupted curl downloads. Whole-file
    # SHA-256 below remains the authority; range cache alone is never trusted.
    if args.arch == 'x64':
        prior = [(0, ROOT/'tmp/libwebrtc-win-x64.7z')]
        prior += [(start, ROOT/f'tmp/webrtc-part-{i}.bin') for i,start in enumerate([34909508,58909508,82909508,106909508])]
        for start,end in ranges:
            part=CACHE/f'{start}-{end}.part'
            if part.exists():
                continue
            for base,path in prior:
                if path.exists() and base <= start and end < base + path.stat().st_size:
                    with path.open('rb') as source:
                        source.seek(start-base); part.write_bytes(source.read(end-start+1))
                    break
    completed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        futures = [pool.submit(fetch_block, url, start, end) for start,end in ranges]
        for future in concurrent.futures.as_completed(futures):
            future.result();completed += 1
            if completed % 8 == 0 or completed == len(ranges):
                print(f'WebRTC ranges {completed}/{len(ranges)}', flush=True)
    target.parent.mkdir(exist_ok=True)
    staging = target.with_name(target.name + '.part')
    digest = hashlib.sha256()
    with staging.open('wb') as output:
        for start,end in ranges:
            data=(CACHE/f'{start}-{end}.part').read_bytes()
            if len(data)!=end-start+1:
                raise RuntimeError('Cached range changed during assembly')
            digest.update(data);output.write(data)
    if digest.hexdigest()!=SHA256:
        raise RuntimeError('WebRTC archive SHA-256 mismatch; do not extract')
    staging.replace(target)
    (ROOT / spec['lock']).write_text(json.dumps({'version':VERSION,'sha256':SHA256,'asset_url':ASSET_API,'bytes':SIZE},indent=2)+'\n')
    print('WebRTC archive SHA-256 verified', flush=True)


if __name__ == '__main__':
    main()
