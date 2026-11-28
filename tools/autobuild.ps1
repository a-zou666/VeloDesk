# RDPPlus automatic build runner.
#
#   tools\autobuild-watch.cmd   start once and leave the window open (watch mode)
#   tools\autobuild.ps1         run one full build now
#
# Watch mode polls autobuild\request.txt every 3 s. The request may only name a fixed target
# (windows / android / core / all); nothing in the file is executed as a command. Each run calls
# the standard tools\build.ps1 -Offline and writes:
#   autobuild\logs\<id>.log   full output (UTF-8)
#   autobuild\status.json     state, exit code and the last 120 lines
# Processed requests are moved to autobuild\processed\ (never deleted).
param([switch]$Watch, [string]$Target = 'all')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$dir = Join-Path $root 'autobuild'
$logs = Join-Path $dir 'logs'
$processed = Join-Path $dir 'processed'
$request = Join-Path $dir 'request.txt'
$statusFile = Join-Path $dir 'status.json'
New-Item -ItemType Directory -Force -Path $dir, $logs, $processed | Out-Null

function Write-Status($state) {
    $state | ConvertTo-Json -Depth 4 | Out-File -FilePath $statusFile -Encoding utf8
}

function Find-Inno {
    $cmd = Get-Command ISCC -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($p in @("${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe", "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe")) {
        if ($p -and (Test-Path -LiteralPath $p)) { return $p }
    }
    $cached = Get-ChildItem -LiteralPath (Join-Path $root '.cache') -Recurse -Filter ISCC.exe -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cached) { return $cached.FullName }
    return $null
}

function Invoke-Build([string]$target, [string]$id) {
    $log = Join-Path $logs "$id.log"
    $started = Get-Date
    Write-Status @{ id = $id; target = $target; state = 'running'; started = $started.ToString('s'); log = "autobuild/logs/$id.log" }
    # Known environment issues (see .workbuddy/memory/2026-11-12.md):
    # duplicate HTTP_PROXY/http_proxy breaks the tray check; keep only the lowercase form.
    foreach ($name in 'HTTP_PROXY', 'HTTPS_PROXY') {
        $value = [Environment]::GetEnvironmentVariable($name, 'Process')
        if ($value) { [Environment]::SetEnvironmentVariable($name, $null, 'Process'); [Environment]::SetEnvironmentVariable($name.ToLower(), $value, 'Process') }
    }
    $steps = switch ($target) {
        'windows' { ,@('-Windows') }
        'android' { ,@('-Android') }
        'core'    { ,@('-CoreOnly') }
        default   { @(@('-Windows'), @('-Android')) }
    }
    $exit = 0
    foreach ($step in $steps) {
        $buildArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $root 'tools\build.ps1')) + $step + @('-Offline')
        if ($step -contains '-Windows') {
            # Compress-Archive -Force over an existing zip is refused by the local safe-delete guard; move it aside.
            $version = (Get-Content -LiteralPath (Join-Path $root 'apps\windows-rust\VERSION') -Raw).Trim()
            $zip = Join-Path $root "output\RDPPlus-Windows-$version-portable.zip"
            if (Test-Path -LiteralPath $zip) {
                $backup = Join-Path $root "tmp\autobuild-backup-$id"
                New-Item -ItemType Directory -Force -Path $backup | Out-Null
                Move-Item -LiteralPath $zip -Destination $backup
            }
            $inno = Find-Inno
            if ($inno) { $buildArgs += @('-InnoCompiler', $inno) }
        }
        "=== $(Get-Date -Format s) build.ps1 $($step -join ' ') -Offline ===" | Add-Content -LiteralPath $log -Encoding UTF8
        # Tools print progress on stderr; that is not a failure. Only the exit code decides.
        $ErrorActionPreference = 'Continue'
        & powershell @buildArgs 2>&1 | ForEach-Object { $line = "$_"; Write-Host $line; Add-Content -LiteralPath $log -Value $line -Encoding UTF8 }
        $exit = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        "=== exit $exit ===" | Add-Content -LiteralPath $log -Encoding UTF8
        if ($exit -ne 0) { break }
    }
    $tail = @(Get-Content -LiteralPath $log -Encoding UTF8 -Tail 120 | ForEach-Object { [string]$_ })
    Write-Status @{ id = $id; target = $target; state = 'finished'; ok = ($exit -eq 0); exit = $exit; started = $started.ToString('s'); finished = (Get-Date).ToString('s'); log = "autobuild/logs/$id.log"; tail = $tail }
    Write-Host "Build $id finished: exit $exit"
}

if (-not $Watch) { Invoke-Build $Target (Get-Date -Format 'yyyyMMdd-HHmmss'); exit 0 }

# status.json keeps the last build result; watcher.json only says the watcher is alive.
$watcherFile = Join-Path $dir 'watcher.json'
Write-Host "RDPPlus autobuild watching $request (Ctrl+C to stop)"
while ($true) {
    @{ pid = $PID; alive = (Get-Date).ToString('s') } | ConvertTo-Json | Out-File -FilePath $watcherFile -Encoding utf8
    if (Test-Path -LiteralPath $request) {
        $lines = @(Get-Content -LiteralPath $request -Encoding UTF8)
        $id = Get-Date -Format 'yyyyMMdd-HHmmss'
        Move-Item -LiteralPath $request -Destination (Join-Path $processed "request-$id.txt")
        $target = if ($lines.Count -gt 0) { $lines[0].Trim().ToLower() } else { 'all' }
        if ($target -notin @('windows', 'android', 'core', 'all')) {
            Write-Status @{ id = $id; state = 'rejected'; reason = "unknown target '$target'" }
        } else {
            try { Invoke-Build $target $id } catch { Write-Status @{ id = $id; target = $target; state = 'error'; error = "$_" } }
        }
    }
    Start-Sleep -Seconds 3
}
