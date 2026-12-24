param([switch]$SkipManifest)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$version = (Get-Content -LiteralPath (Join-Path $projectRoot 'apps/windows-rust/VERSION') -Raw).Trim()
if ($version -notmatch '^\d+\.\d+\.\d+(-[0-9A-Za-z.-]+)?$') { throw "Invalid release version '$version'" }
$outputDir = Join-Path $projectRoot 'output/linux-server'
$tempRoot = Join-Path $projectRoot 'tmp'
$stage = Join-Path $tempRoot ('linux-server-' + [guid]::NewGuid().ToString('N'))

# Python is also used by collect_signal_licenses.py. Set tar permissions ourselves
# as the Windows filesystem has no Linux executable bit. No host paths or timestamps.
$package = @'
import gzip, io, pathlib, sys, tarfile

stage, root, arch, version = sys.argv[1:]
stage = pathlib.Path(stage)
binary = stage / ('velodesk-server-linux-' + arch)
data = binary.read_bytes()
machine = int.from_bytes(data[18:20], 'little')
if data[:7] != b'\x7fELF\x02\x01\x01' or machine != {'amd64': 62, 'arm64': 183}[arch]:
    sys.exit(f'Expected a little-endian linux/{arch} ELF64 binary, machine={machine}')
if version.encode() + b'\0' not in data:
    sys.exit(f'Missing embedded version {version} in {binary}')
print(f'ELF verified: linux/{arch}, machine={machine}, version={version}')
archive = stage / f'{binary.name}-{version}.tar.gz'
files = {
    'velodesk-server': data,
    'VERSION.txt': (version + '\n').encode(),
    'LICENSE': (pathlib.Path(root) / 'LICENSE').read_bytes(),
    'Signal-NOTICE.txt': (stage / 'Signal-NOTICE.txt').read_bytes()
}
with archive.open('wb') as dest, gzip.GzipFile(filename='', fileobj=dest, mode='wb', mtime=0) as gz:
    with tarfile.open(fileobj=gz, mode='w', format=tarfile.USTAR_FORMAT) as tar:
        for name, payload in files.items():
            entry = tarfile.TarInfo(name)
            entry.size = len(payload)
            entry.mode = 0o755 if name == 'velodesk-server' else 0o644
            tar.addfile(entry, io.BytesIO(payload))
with tarfile.open(archive, 'r:gz') as tar:
    if tar.getnames() != list(files) or tar.getmember('velodesk-server').mode != 0o755:
        sys.exit(f'Unexpected files or permissions in {archive}')
    for name, payload in files.items():
        if tar.extractfile(name).read() != payload:
            sys.exit(f'{name} differs in {archive}')
'@

$previous = @{}
foreach ($key in @('GOCACHE', 'GOMODCACHE', 'GOTMPDIR', 'GOOS', 'GOARCH', 'CGO_ENABLED')) {
    $previous[$key] = [Environment]::GetEnvironmentVariable($key, 'Process')
}
New-Item -ItemType Directory -Path $stage, $outputDir -Force | Out-Null
try {
    $env:GOCACHE = Join-Path $projectRoot '.cache/go-build'
    $env:GOMODCACHE = Join-Path $projectRoot '.cache/go-mod'
    $env:GOTMPDIR = $tempRoot
    $env:GOOS = $null
    $env:GOARCH = $null
    $env:CGO_ENABLED = '0'
    Push-Location -LiteralPath (Join-Path $projectRoot 'services/signal')
    try {
        & go test -mod=readonly ./...
        if ($LASTEXITCODE -ne 0) { throw "Signal tests failed ($LASTEXITCODE)" }
        $env:GOOS = 'linux'
        $artifacts = foreach ($arch in @('amd64', 'arm64')) {
            $env:GOARCH = $arch
            $binary = "velodesk-server-linux-$arch"
            & go build -mod=readonly -trimpath -buildvcs=false "-ldflags=-s -w -buildid= -X main.version=$version" -o (Join-Path $stage $binary) .
            if ($LASTEXITCODE -ne 0) { throw "Linux $arch build failed ($LASTEXITCODE)" }
            & python (Join-Path $projectRoot 'tools/collect_signal_licenses.py') --output (Join-Path $stage 'Signal-NOTICE.txt') | Out-Host
            if ($LASTEXITCODE -ne 0) { throw "License collection failed for $arch ($LASTEXITCODE)" }
            $package | & python - $stage $projectRoot $arch $version | Out-Host
            if ($LASTEXITCODE -ne 0) { throw "Linux $arch verification or packaging failed ($LASTEXITCODE)" }
            $binary
            "$binary-$version.tar.gz"
        }
    } finally {
        Pop-Location
    }

    # Publish only after both tarballs pass validation. Use LF for Linux sha256sum.
    $lines = foreach ($name in $artifacts) {
        $source = Join-Path $stage $name
        $hash = (Get-FileHash -Algorithm SHA256 -LiteralPath $source).Hash.ToLowerInvariant()
        Copy-Item -LiteralPath $source -Destination $outputDir -Force
        "$hash  $name"
    }
    $manifest = Join-Path $outputDir 'SHA256SUMS.txt'
    [IO.File]::WriteAllText($manifest, ($lines -join "`n") + "`n", [Text.Encoding]::ASCII)
    $checksums = Get-Content -LiteralPath $manifest
    if ($checksums.Count -ne 4) { throw 'Incomplete SHA256 manifest' }
    foreach ($line in $checksums) {
        if ($line -notmatch '^([0-9a-f]{64})  (.+)$' -or $Matches[2] -notin $artifacts) {
            throw "Invalid manifest entry $line"
        }
        $hash = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $outputDir $Matches[2])).Hash
        if ($hash -ne $Matches[1]) { throw "Checksum verification failed for $($Matches[2])" }
        Write-Output $line
    }
    Write-Output "Verified $manifest"
    if (-not $SkipManifest) {
        & (Join-Path $PSScriptRoot 'write-release-manifest.ps1')
    }
} finally {
    foreach ($key in $previous.Keys) {
        [Environment]::SetEnvironmentVariable($key, $previous[$key], 'Process')
    }
    $resolved = (Resolve-Path -LiteralPath $stage).Path
    if ((Split-Path -Parent $resolved) -ne (Resolve-Path -LiteralPath $tempRoot).Path -or
        (Split-Path -Leaf $resolved) -notmatch '^linux-server-[a-f0-9]{32}$') {
        throw "Unexpected staging path $resolved"
    }
    Remove-Item -LiteralPath $resolved -Recurse -Force
}
