param([switch]$Offline)
$ErrorActionPreference = 'Stop'
$audioOutRoot = $PSScriptRoot
$workspaceRoot = Split-Path -Parent (Split-Path -Parent $audioOutRoot)
if (-not $env:ANDROID_HOME) { $env:ANDROID_HOME = Join-Path $env:LOCALAPPDATA 'Android\Sdk' }
$env:GRADLE_USER_HOME = Join-Path $workspaceRoot '.cache\gradle'
$env:ANDROID_USER_HOME = Join-Path $workspaceRoot '.cache\android'
$versionMatch = [regex]::Match((Get-Content -LiteralPath (Join-Path $audioOutRoot 'app/build.gradle') -Raw -Encoding utf8), '(?m)^\s*versionName\s+([''"])([^''"\r\n]+)\1\s*$')
if (-not $versionMatch.Success) { throw 'Cannot read AudioOut versionName' }
$audioOutVersion = $versionMatch.Groups[2].Value -replace '-alpha$', ''
Push-Location -LiteralPath $audioOutRoot
try {
    $gradleArgs = @('--no-daemon', '--max-workers=4', "-Dandroid.user.home=$env:ANDROID_USER_HOME", ':app:testDebugUnitTest', ':app:assembleDebug', ':app:assembleRelease')
    if ($Offline) { $gradleArgs += '--offline' }
    & gradle @gradleArgs
    if ($LASTEXITCODE -ne 0) { throw "AudioOut build failed ($LASTEXITCODE)" }
} finally { Pop-Location }
$audioOutOutput = Join-Path $workspaceRoot 'output/audio-out'
New-Item -ItemType Directory -Force -Path $audioOutOutput | Out-Null
Copy-Item -LiteralPath (Join-Path $audioOutRoot 'app/build/outputs/apk/debug/app-debug.apk') -Destination (Join-Path $audioOutOutput "AudioOut-${audioOutVersion}-debug.apk")
Copy-Item -LiteralPath (Join-Path $audioOutRoot 'app/build/outputs/apk/release/app-release.apk') -Destination (Join-Path $audioOutOutput "AudioOut-${audioOutVersion}.apk")
Get-FileHash -LiteralPath (Join-Path $audioOutOutput "AudioOut-${audioOutVersion}-debug.apk"),(Join-Path $audioOutOutput "AudioOut-${audioOutVersion}.apk") -Algorithm SHA256 |
    Select-Object Path,Hash | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $audioOutOutput 'SHA256.json') -Encoding utf8
