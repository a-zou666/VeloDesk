param([switch]$Android, [switch]$Windows, [switch]$CoreOnly, [switch]$Offline, [string]$InnoCompiler)
$ErrorActionPreference = 'Stop'
# When the build's error output is captured by a caller (tools\autobuild.ps1), progress that cargo,
# Gradle and others print on stderr reaches the caller as PowerShell error records and stops it.
# Point this process's stderr at stdout so child tools inherit one stream; exit codes are unchanged.
if ([Console]::IsErrorRedirected) {
    Add-Type -Namespace RdpPlus -Name StdHandles -MemberDefinition @'
[DllImport("kernel32.dll")] public static extern System.IntPtr GetStdHandle(int n);
[DllImport("kernel32.dll")] public static extern bool SetStdHandle(int n, System.IntPtr h);
'@
    [void][RdpPlus.StdHandles]::SetStdHandle(-12, [RdpPlus.StdHandles]::GetStdHandle(-11))
    [Console]::SetError([Console]::Out)
}
$projectRoot = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $projectRoot
if (-not $Android -and -not $Windows -and -not $CoreOnly) { $Android = $true; $Windows = $true }
function Invoke-Checked([scriptblock]$Command) { & $Command; if ($LASTEXITCODE -ne 0) { throw "Build command failed ($LASTEXITCODE)" } }
if ($Windows -or $Android) {
    $androidVersionMatch = [regex]::Match((Get-Content -LiteralPath apps/android/app/build.gradle -Raw -Encoding utf8), '(?m)^\s*versionName\s+([''"])([^''"\r\n]+)\1\s*$')
    if (-not $androidVersionMatch.Success) { throw 'Cannot read versionName from apps/android/app/build.gradle' }
    $androidVersion = $androidVersionMatch.Groups[2].Value -replace '-alpha$', ''
    $androidDebugApk = "output/android/RDPPlus-${androidVersion}-debug.apk"
    $androidReleaseApk = "output/android/RDPPlus-${androidVersion}.apk"
    $windowsVersion = (Get-Content -LiteralPath apps/windows-rust/VERSION -Raw -Encoding utf8).Trim()
    if ($windowsVersion -notmatch '^\d+\.\d+\.\d+(?:-[A-Za-z0-9.]+)?$') {throw 'Invalid Windows VERSION source'}
    $windowsSetup = "output/RDPPlus-Windows-${windowsVersion}-Setup.exe"
    $windowsPortable = "output/RDPPlus-Windows-${windowsVersion}-portable.zip"
}
$env:TEMP = Join-Path $projectRoot 'tmp'
$env:TMP = $env:TEMP
$env:GOCACHE = Join-Path $projectRoot '.cache\go-build'
$env:GOMODCACHE = Join-Path $projectRoot '.cache\go-mod'
$env:GOTMPDIR = $env:TEMP
New-Item -ItemType Directory -Force -Path $env:TEMP | Out-Null
if ($Windows) {
    $nvHeader = Join-Path $projectRoot 'deps/nvcodec/nvEncodeAPI.h'
    if (-not (Test-Path -LiteralPath $nvHeader)) {
        if ($Offline) { throw 'Missing deps/nvcodec/nvEncodeAPI.h' }
        New-Item -ItemType Directory -Force -Path (Split-Path $nvHeader) | Out-Null
        Invoke-WebRequest 'https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/n12.1.14.0/include/ffnvcodec/nvEncodeAPI.h' -OutFile $nvHeader
    }
    if ((Get-FileHash -LiteralPath $nvHeader -Algorithm SHA256).Hash -ne 'DBDAA8BCBC2B9325BD24BC68B36170A8432411518040E8D4C8421608CF217425') { throw 'NVENC header hash mismatch' }
    if (-not $Offline) {Invoke-Checked { python -u tools/bootstrap_webrtc.py }}
    $archive = Join-Path $projectRoot 'deps\libwebrtc-win-x64.7z'
    if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne '4BFCF703406E74BED4ABC11FA2F738FB9F4BE6F02267770B10B542861FC353C9') { throw 'WebRTC archive hash mismatch' }
    $webRtcRoot = Join-Path $projectRoot 'deps\webrtc'
    $stamp = Join-Path $webRtcRoot '.rdpplus-archive-sha256'
    if (-not (Test-Path -LiteralPath $stamp) -or (Get-Content -LiteralPath $stamp -Raw).Trim() -ne '4bfcf703406e74bed4abc11fa2f738fb9f4be6f02267770b10b542861fc353c9') {
        New-Item -ItemType Directory -Force -Path $webRtcRoot | Out-Null
        Invoke-Checked { tar -xf $archive -C $webRtcRoot }
        Set-Content -LiteralPath $stamp -Value '4bfcf703406e74bed4abc11fa2f738fb9f4be6f02267770b10b542861fc353c9'
    }
}
if ($CoreOnly -or $Windows) {
    if (-not (Test-Path -LiteralPath 'deps/msvc/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe')) {
        Invoke-Checked { python -u tools/bootstrap_msvc.py }
    }
    . ./tools/native-env.ps1
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vs = & $vswhere -latest -products '*' -property installationPath
    $cmake = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    $ninja = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
    $ctest = Join-Path (Split-Path $cmake) 'ctest.exe'
    $hostFlag = if ($Windows) { 'ON' } else { 'OFF' }
    Invoke-Checked { & $cmake -S . -B build/native -G Ninja "-DCMAKE_MAKE_PROGRAM=$ninja" -DCMAKE_BUILD_TYPE=Release "-DRDPPLUS_BUILD_HOST=$hostFlag" "-DWEBRTC_ROOT=$projectRoot/deps/webrtc" }
    Invoke-Checked { & $cmake --build build/native }
    Invoke-Checked { & $ctest --test-dir build/native --output-on-failure }
    Push-Location services/signal
    try { Invoke-Checked { go test ./... } } finally { Pop-Location }
}
if ($Windows) {
    New-Item -ItemType Directory -Force -Path output/windows | Out-Null
    Copy-Item -LiteralPath build/native/apps/windows-host/rdpplus-host.exe -Destination output/windows/
    # Installer only: the SYSTEM helper needs an administrator-controlled install directory.
    Copy-Item -LiteralPath build/native/apps/windows-host/rdpplus-service.exe -Destination output/windows/
    $desktopServerAsset = Join-Path $projectRoot 'services/signal/desktop/default-server.json'
    $localDesktopConfig = Join-Path $projectRoot 'default-server.local.json'
    $savedDesktopServer = $null
    if (Test-Path -LiteralPath $localDesktopConfig) {
        $savedDesktopServer = [System.IO.File]::ReadAllBytes($desktopServerAsset)
        Copy-Item -LiteralPath $localDesktopConfig -Destination $desktopServerAsset -Force
    }
    Push-Location services/signal
    try { Invoke-Checked { go build -trimpath "-ldflags=-s -w -X main.version=$windowsVersion" -o ../../output/windows/rdpplus-signal.exe . } } finally {
        Pop-Location
        if ($null -ne $savedDesktopServer) {
            [System.IO.File]::WriteAllBytes($desktopServerAsset, $savedDesktopServer)
        }
    }
    Copy-Item -LiteralPath tools/start-host.ps1 -Destination output/windows/
    Copy-Item -LiteralPath deps/webrtc/NOTICE -Destination output/windows/WebRTC-NOTICE.txt
    Get-Content -LiteralPath deps/nvcodec/nvEncodeAPI.h -TotalCount 26 | Set-Content -Encoding utf8 output/windows/NVENC-NOTICE.txt
    Invoke-Checked { python tools/collect_signal_licenses.py --output output/windows/Signal-NOTICE.txt }
    . ./tools/rust-env.ps1
    $env:CARGO_TARGET_DIR = Join-Path $projectRoot '.cache/rust-target'
    Push-Location apps/windows-rust
    try {
      Invoke-Checked {cargo build --locked --offline --release --bin rdpplus}
      Invoke-Checked {cargo test --locked --offline --release --bin rdpplus}
    } finally {Pop-Location}
    Copy-Item -LiteralPath .cache/rust-target/x86_64-pc-windows-msvc/release/rdpplus.exe -Destination output/windows/RDPPlus.exe
    Invoke-Checked {python tools/verify-r1b.py}
    # Layout screenshots for review (synthetic fixtures only); a capture problem does not fail the build.
    & powershell -NoProfile -ExecutionPolicy Bypass -File tools/ui-shots.ps1
    if ($LASTEXITCODE -ne 0) { Write-Warning "UI screenshots failed ($LASTEXITCODE)" }
    $global:LASTEXITCODE = 0
    Invoke-Checked {python tools/collect-rust-licenses.py --output output/windows/Rust-NOTICE.txt}
    # Explicit inputs exclude runtime session directories and pairing secrets.
    Compress-Archive -LiteralPath output/windows/RDPPlus.exe,output/windows/rdpplus-host.exe,output/windows/rdpplus-signal.exe,output/windows/start-host.ps1,output/windows/WebRTC-NOTICE.txt,output/windows/Signal-NOTICE.txt,output/windows/NVENC-NOTICE.txt,output/windows/Rust-NOTICE.txt -DestinationPath $windowsPortable -Force
    Copy-Item -LiteralPath $windowsPortable -Destination output/portable.zip
    if (-not $InnoCompiler) {$InnoCompiler=(Get-Command ISCC -ErrorAction Stop).Source}
    Invoke-Checked { & $InnoCompiler apps/windows-host/installer.iss }
}
if ($Android) {
    if ((Get-FileHash -LiteralPath 'deps/android/zxing-core-3.5.3.jar' -Algorithm SHA256).Hash -ne '8D8064C1636FDAEF7189DD9055C7D59950A8940A12F2293956446EC3C109FD82') { throw 'ZXing dependency hash mismatch' }
    if (-not $env:ANDROID_HOME) { $env:ANDROID_HOME = Join-Path $env:LOCALAPPDATA 'Android\Sdk' }
    $env:GRADLE_USER_HOME = Join-Path $projectRoot '.cache\gradle'
    $env:ANDROID_USER_HOME = Join-Path $projectRoot '.cache\android'
    New-Item -ItemType Directory -Force -Path $env:ANDROID_USER_HOME | Out-Null
    $gradleCommand = Get-Command gradle -ErrorAction Stop
    $defaultServerAsset = Join-Path $projectRoot 'apps/android/app/src/main/assets/default-server.json'
    $localServerConfig = Join-Path $projectRoot 'default-server.local.json'
    $savedDefaultServer = $null
    if (Test-Path -LiteralPath $localServerConfig) {
        $savedDefaultServer = [System.IO.File]::ReadAllBytes($defaultServerAsset)
        Copy-Item -LiteralPath $localServerConfig -Destination $defaultServerAsset -Force
    }
    Push-Location apps/android
    $gradleArgs = @('--no-daemon', '--max-workers=4', "-Dandroid.user.home=$env:ANDROID_USER_HOME", '-Dorg.gradle.internal.http.connectionTimeout=20000', '-Dorg.gradle.internal.http.socketTimeout=20000', ':app:testDebugUnitTest', ':app:assembleDebug', ':app:assembleRelease')
    if ($Offline) { $gradleArgs += '--offline' }
    try { Invoke-Checked { & $gradleCommand.Source @gradleArgs } } finally {
        Pop-Location
        if ($null -ne $savedDefaultServer) {
            [System.IO.File]::WriteAllBytes($defaultServerAsset, $savedDefaultServer)
        }
    }
    New-Item -ItemType Directory -Force -Path output/android | Out-Null
    Copy-Item -LiteralPath apps/android/app/build/outputs/apk/debug/app-debug.apk -Destination $androidDebugApk
    Copy-Item -LiteralPath apps/android/app/build/outputs/apk/release/app-release.apk -Destination $androidReleaseApk
    # Layout screenshots on the headless test emulator (debug-only preview screen); a problem only warns.
    if (-not $env:RDPPLUS_SKIP_ANDROID_SHOTS) {
        & powershell -NoProfile -ExecutionPolicy Bypass -File tools/android-ui-shots.ps1 -Apk $androidDebugApk
        if ($LASTEXITCODE -ne 0) { Write-Warning "Android UI screenshots failed ($LASTEXITCODE)" }
        $global:LASTEXITCODE = 0
    }
}
if ($Windows -or $Android) {
    $artifacts = @($androidReleaseApk, $windowsSetup, $windowsPortable) | Where-Object { Test-Path -LiteralPath $_ }
    Get-FileHash -LiteralPath $artifacts -Algorithm SHA256 | Select-Object Path,Hash | ConvertTo-Json | Set-Content -Encoding utf8 output/SHA256.json
}
