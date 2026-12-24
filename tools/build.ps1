param([switch]$Android, [switch]$Windows, [switch]$CoreOnly, [switch]$Offline, [switch]$PublicRelease, [switch]$SkipManifest, [string]$InnoCompiler, [ValidateSet('x64','arm64')][string]$Arch = 'x64')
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
if ($PublicRelease) {
    foreach ($asset in @('services/signal/desktop/default-server.json', 'apps/android/app/src/main/assets/default-server.json')) {
        $defaultConfig = Get-Content -LiteralPath $asset -Raw | ConvertFrom-Json
        $configFields = @($defaultConfig.PSObject.Properties.Name)
        if ($configFields.Count -ne 2 -or 'server' -notin $configFields -or 'pin' -notin $configFields -or
            $defaultConfig.server -cne '' -or $defaultConfig.pin -cne '') {
            throw "Public releases require an empty server and pin in $asset"
        }
    }
    Write-Output 'Public release uses empty server configuration and excludes default-server.local.json'
}
if (-not $Android -and -not $Windows -and -not $CoreOnly) { $Android = $true; $Windows = $true }
function Invoke-Checked([scriptblock]$Command) { & $Command; if ($LASTEXITCODE -ne 0) { throw "Build command failed ($LASTEXITCODE)" } }
if ($Windows -or $Android) {
    $androidVersionMatch = [regex]::Match((Get-Content -LiteralPath apps/android/app/build.gradle -Raw -Encoding utf8), '(?m)^\s*versionName\s+([''"])([^''"\r\n]+)\1\s*$')
    if (-not $androidVersionMatch.Success) { throw 'Cannot read versionName from apps/android/app/build.gradle' }
    $androidVersion = $androidVersionMatch.Groups[2].Value -replace '-alpha$', ''
    $androidDebugApk = "output/android/VeloDesk-Android-${androidVersion}-debug.apk"
    $androidReleaseApk = "output/android/VeloDesk-Android-${androidVersion}.apk"
    $windowsVersion = (Get-Content -LiteralPath apps/windows-rust/VERSION -Raw -Encoding utf8).Trim()
    if ($windowsVersion -notmatch '^\d+\.\d+\.\d+(?:-[A-Za-z0-9.]+)?$') {throw 'Invalid Windows VERSION source'}
    $windowsSetup = if ($Arch -eq 'arm64') { "output/VeloDesk-Windows-${windowsVersion}-arm64-Setup.exe" } else { "output/VeloDesk-Windows-${windowsVersion}-Setup.exe" }
    $windowsPortable = if ($Arch -eq 'arm64') { "output/VeloDesk-Windows-${windowsVersion}-arm64-portable.zip" } else { "output/VeloDesk-Windows-${windowsVersion}-portable.zip" }
    $windowsOutDir = if ($Arch -eq 'arm64') { 'output/windows-arm64' } else { 'output/windows' }
    $nativeBuildDir = if ($Arch -eq 'arm64') { 'build/native-arm64' } else { 'build/native' }
    $webRtcRoot = if ($Arch -eq 'arm64') { Join-Path $projectRoot 'deps\webrtc-arm64' } else { Join-Path $projectRoot 'deps\webrtc' }
    $rustTarget = if ($Arch -eq 'arm64') { 'aarch64-pc-windows-msvc' } else { 'x86_64-pc-windows-msvc' }
}
$installArtifacts = [System.Collections.Generic.List[object]]::new()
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
    if (-not $Offline) {Invoke-Checked { python -u tools/bootstrap_webrtc.py --arch $Arch }}
    if ($Arch -eq 'arm64') {
        $archive = Join-Path $projectRoot 'deps\libwebrtc-win-arm64.zip'
        $expectedWebRtcHash = '8536883a1b533f3fced4a69d588dfc34773b242df8437879b59599be073041c3'
    } else {
        $archive = Join-Path $projectRoot 'deps\libwebrtc-win-x64.7z'
        $expectedWebRtcHash = '4bfcf703406e74bed4abc11fa2f738fb9f4be6f02267770b10b542861fc353c9'
    }
    if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $expectedWebRtcHash.ToUpperInvariant()) { throw 'WebRTC archive hash mismatch' }
    $stamp = Join-Path $webRtcRoot '.rdpplus-archive-sha256'
    if (-not (Test-Path -LiteralPath $stamp) -or (Get-Content -LiteralPath $stamp -Raw).Trim() -ne $expectedWebRtcHash) {
        New-Item -ItemType Directory -Force -Path $webRtcRoot | Out-Null
        if ($Arch -eq 'arm64') {
            Invoke-Checked { tar --strip-components=1 -xf $archive -C $webRtcRoot }
        } else {
            Invoke-Checked { tar -xf $archive -C $webRtcRoot }
        }
        Set-Content -LiteralPath $stamp -Value $expectedWebRtcHash
    }
}
if ($CoreOnly -or $Windows) {
    $expectedCl = if ($Arch -eq 'arm64') { 'deps/msvc/VC/Tools/MSVC/14.44.35207/bin/Hostx64/arm64/cl.exe' } else { 'deps/msvc/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe' }
    if (-not (Test-Path -LiteralPath $expectedCl)) {
        Invoke-Checked { python -u tools/bootstrap_msvc.py --arch $Arch }
    }
    . ./tools/native-env.ps1 -Arch $Arch
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vs = & $vswhere -latest -products '*' -property installationPath
    $cmake = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    $ninja = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
    $ctest = Join-Path (Split-Path $cmake) 'ctest.exe'
    $hostFlag = if ($Windows) { 'ON' } else { 'OFF' }
    $cmakeArgs = @('-S', '.', '-B', $nativeBuildDir, '-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$ninja", '-DCMAKE_BUILD_TYPE=Release', "-DRDPPLUS_BUILD_HOST=$hostFlag", "-DWEBRTC_ROOT=$webRtcRoot")
    if ($Arch -eq 'arm64') {
        $cmakeArgs += @('-DCMAKE_SYSTEM_NAME=Windows', '-DCMAKE_SYSTEM_PROCESSOR=ARM64', '-DCMAKE_C_COMPILER=cl.exe', '-DCMAKE_CXX_COMPILER=cl.exe', '-DCMAKE_TRY_COMPILE_CONFIGURATION=Release', '-DBUILD_TESTING=OFF')
    }
    Invoke-Checked { & $cmake @cmakeArgs }
    Invoke-Checked { & $cmake --build $nativeBuildDir }
    if ($Arch -eq 'x64') {
        Invoke-Checked { & $ctest --test-dir $nativeBuildDir --output-on-failure }
        Push-Location services/signal
        try { Invoke-Checked { go test ./... } } finally { Pop-Location }
    }
}
if ($Windows) {
    New-Item -ItemType Directory -Force -Path $windowsOutDir | Out-Null
    Copy-Item -LiteralPath "$nativeBuildDir/apps/windows-host/rdpplus-host.exe" -Destination "$windowsOutDir/"
    # Installer only: the SYSTEM helper needs an administrator-controlled install directory.
    Copy-Item -LiteralPath "$nativeBuildDir/apps/windows-host/rdpplus-service.exe" -Destination "$windowsOutDir/"
    $desktopServerAsset = Join-Path $projectRoot 'services/signal/desktop/default-server.json'
    $localDesktopConfig = Join-Path $projectRoot 'default-server.local.json'
    $goOverlayPath = $null
    $goOverlayArgs = @()
    if (-not $PublicRelease -and (Test-Path -LiteralPath $localDesktopConfig)) {
        $goOverlayPath = Join-Path $env:TEMP "velodesk-go-overlay-$Arch-$PID.json"
        $overlay = @{ Replace = @{ ([System.IO.Path]::GetFullPath($desktopServerAsset)) = ([System.IO.Path]::GetFullPath($localDesktopConfig)) } }
        [System.IO.File]::WriteAllText($goOverlayPath, ($overlay | ConvertTo-Json -Compress), [Text.UTF8Encoding]::new($false))
        $goOverlayArgs = @("-overlay=$goOverlayPath")
    }
    $oldGoOs = $env:GOOS; $oldGoArch = $env:GOARCH; $oldCgo = $env:CGO_ENABLED
    Push-Location services/signal
    try {
        $env:GOOS = 'windows'
        $env:GOARCH = if ($Arch -eq 'arm64') { 'arm64' } else { 'amd64' }
        if ($Arch -eq 'arm64') { $env:CGO_ENABLED = '0' }
        Invoke-Checked { go build @goOverlayArgs -trimpath "-ldflags=-s -w -X main.version=$windowsVersion" -o "../../$windowsOutDir/rdpplus-signal.exe" . }
    } finally {
        $env:GOOS = $oldGoOs; $env:GOARCH = $oldGoArch; $env:CGO_ENABLED = $oldCgo
        Pop-Location
        if ($null -ne $goOverlayPath -and (Test-Path -LiteralPath $goOverlayPath)) {
            Remove-Item -LiteralPath $goOverlayPath -Force -ErrorAction SilentlyContinue
        }
    }
    Copy-Item -LiteralPath tools/start-host.ps1 -Destination "$windowsOutDir/"
    Copy-Item -LiteralPath (Join-Path $webRtcRoot 'NOTICE') -Destination "$windowsOutDir/WebRTC-NOTICE.txt"
    Get-Content -LiteralPath deps/nvcodec/nvEncodeAPI.h -TotalCount 26 | Set-Content -Encoding utf8 "$windowsOutDir/NVENC-NOTICE.txt"
    Invoke-Checked { python tools/collect_signal_licenses.py --output "$windowsOutDir/Signal-NOTICE.txt" }
    . ./tools/rust-env.ps1 -Arch $Arch
    $env:CARGO_TARGET_DIR = Join-Path $projectRoot $(if ($Arch -eq 'arm64') { '.cache/rust-target-arm64' } else { '.cache/rust-target' })
    # Remove the machine-specific checkout path from Rust and MSVC source locations embedded in the viewer.
    $pathMap = "$projectRoot=."
    $env:RUSTFLAGS = (@($env:RUSTFLAGS, "--remap-path-prefix=$pathMap") | Where-Object { $_ }) -join ' '
    $env:CXXFLAGS = (@($env:CXXFLAGS, '/experimental:deterministic', "/pathmap:$pathMap") | Where-Object { $_ }) -join ' '
    Push-Location apps/windows-rust
    try {
      $cargoArgs = @('build', '--locked')
      if ($Offline -or ($Arch -eq 'x64')) { $cargoArgs += '--offline' }
      $cargoArgs += @('--release', '--target', $rustTarget, '--bin', 'rdpplus')
      Invoke-Checked { & cargo @cargoArgs }
      if ($Arch -eq 'x64') {
          Invoke-Checked { cargo test --locked --offline --release --bin rdpplus }
      }
    } finally {Pop-Location}
    Copy-Item -LiteralPath "$env:CARGO_TARGET_DIR/$rustTarget/release/rdpplus.exe" -Destination "$windowsOutDir/RDPPlus.exe"
    if ($Arch -eq 'x64') {
        Invoke-Checked {python tools/verify-r1b.py}
        # Layout screenshots for review (synthetic fixtures only); a capture problem does not fail the build.
        & powershell -NoProfile -ExecutionPolicy Bypass -File tools/ui-shots.ps1
        if ($LASTEXITCODE -ne 0) { Write-Warning "UI screenshots failed ($LASTEXITCODE)" }
        $global:LASTEXITCODE = 0
    }
    Invoke-Checked {python tools/collect-rust-licenses.py --output "$windowsOutDir/Rust-NOTICE.txt" --target $rustTarget}
    # Explicit inputs exclude runtime session directories and pairing secrets.
    Compress-Archive -LiteralPath "$windowsOutDir/RDPPlus.exe","$windowsOutDir/rdpplus-host.exe","$windowsOutDir/rdpplus-signal.exe","$windowsOutDir/start-host.ps1","$windowsOutDir/WebRTC-NOTICE.txt","$windowsOutDir/Signal-NOTICE.txt","$windowsOutDir/NVENC-NOTICE.txt","$windowsOutDir/Rust-NOTICE.txt" -DestinationPath $windowsPortable -Force
    if ($Arch -eq 'x64') {
        Copy-Item -LiteralPath $windowsPortable -Destination output/portable.zip
    }
    if (-not $InnoCompiler) {$InnoCompiler=(Get-Command ISCC -ErrorAction Stop).Source}
    Invoke-Checked { & $InnoCompiler "/DArch=$Arch" apps/windows-host/installer.iss }
    if (-not (Test-Path -LiteralPath $windowsSetup -PathType Leaf)) { throw "Missing Windows installer $windowsSetup" }
    Write-Host "Windows $Arch installer  $windowsSetup"
    foreach ($package in @(@{ Path = $windowsSetup; Kind = 'installer' }, @{ Path = $windowsPortable; Kind = 'portable' })) {
        if (-not (Test-Path -LiteralPath $package.Path -PathType Leaf)) { throw "Windows $($package.Kind) package was not produced: $($package.Path)" }
        $installArtifacts.Add([pscustomobject]@{ platform = 'Windows'; version = $windowsVersion; architecture = $Arch; packageType = $package.Kind; file = $package.Path.Replace('\', '/'); sizeBytes = (Get-Item -LiteralPath $package.Path).Length; sha256 = (Get-FileHash -LiteralPath $package.Path -Algorithm SHA256).Hash.ToLowerInvariant() })
    }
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
    if (-not $PublicRelease -and (Test-Path -LiteralPath $localServerConfig)) {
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
    Write-Host "Android release APK  $androidReleaseApk"
    if (-not (Test-Path -LiteralPath $androidReleaseApk -PathType Leaf)) { throw "Android release package was not produced: $androidReleaseApk" }
    $installArtifacts.Add([pscustomobject]@{ platform = 'Android'; version = $androidVersion; architecture = 'universal'; packageType = 'release-apk'; file = $androidReleaseApk.Replace('\', '/'); sizeBytes = (Get-Item -LiteralPath $androidReleaseApk).Length; sha256 = (Get-FileHash -LiteralPath $androidReleaseApk -Algorithm SHA256).Hash.ToLowerInvariant() })
    # Layout screenshots on the headless test emulator (debug-only preview screen); a problem only warns.
    if (-not $env:RDPPLUS_SKIP_ANDROID_SHOTS) {
        & powershell -NoProfile -ExecutionPolicy Bypass -File tools/android-ui-shots.ps1 -Apk $androidDebugApk
        if ($LASTEXITCODE -ne 0) { Write-Warning "Android UI screenshots failed ($LASTEXITCODE)" }
        $global:LASTEXITCODE = 0
    }
}
if ($Windows -or $Android) {
    if ($installArtifacts.Count -eq 0) { throw 'No install packages were produced for the selected build targets' }
    if (-not $SkipManifest) {
        & (Join-Path $PSScriptRoot 'write-release-manifest.ps1')
    }
}
