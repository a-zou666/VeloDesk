param([string]$PublicIP = '', [switch]$Initialize)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $projectRoot
$env:GOCACHE = Join-Path $projectRoot '.cache/go-build'
$env:GOMODCACHE = Join-Path $projectRoot '.cache/go-mod'
$env:GOTMPDIR = Join-Path $projectRoot 'tmp'
$env:GOPROXY = 'https://goproxy.cn,https://proxy.golang.org,direct'
$outputDir = Join-Path $projectRoot 'output/server'
New-Item -ItemType Directory -Force -Path $outputDir | Out-Null
$ownerSid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value
& icacls.exe $outputDir /grant:r "*${ownerSid}:(OI)(CI)F" /inheritance:r | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Cannot protect server output directory' }
$oldOS = $env:GOOS; $oldArch = $env:GOARCH; $oldCgo = $env:CGO_ENABLED
Push-Location services/signal
try {
    go test ./...
    if ($LASTEXITCODE -ne 0) { throw 'Signal tests failed' }
    $env:GOOS = 'linux'; $env:GOARCH = 'amd64'; $env:CGO_ENABLED = '0'
    go build -trimpath '-ldflags=-s -w' -o "$outputDir/rdpplus-public" .
    if ($LASTEXITCODE -ne 0) { throw 'Linux cross compilation failed' }
} finally {
    $env:GOOS = $oldOS; $env:GOARCH = $oldArch; $env:CGO_ENABLED = $oldCgo
    Pop-Location
}
if ($Initialize) {
    if (-not $PublicIP) { throw 'Pass -PublicIP <your-server-ipv4> when using -Initialize' }
    & ./output/windows/rdpplus-signal.exe --init-public $outputDir --public-ip $PublicIP
    if ($LASTEXITCODE -ne 0) { throw 'Public initialization failed; existing keys are never overwritten' }
}
python tools/collect_signal_licenses.py --output output/server/Signal-NOTICE.txt
if ($LASTEXITCODE -ne 0) { throw 'License collection failed' }
Get-FileHash -Algorithm SHA256 -LiteralPath "$outputDir/rdpplus-public" | Select-Object Path,Hash
