# Android layout screenshots for review (P2-1): boots the headless test AVD (.cache/android/avd/rdpplus-ui),
# installs the debug APK and captures the home page, the settings page and the session toolbar
# (debug-only UiPreviewActivity, no connection needed) at tablet and phone sizes into
# output/ui-check/android/<size>-<case>.png. Called after the Android build; failures only warn.
param([string]$Apk, [int]$Port = 5580, [int]$BootSeconds = 300)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $root
if (-not $Apk) { $Apk = (Get-ChildItem output/android -Filter '*-debug.apk' | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName }
if (-not $Apk -or -not (Test-Path -LiteralPath $Apk)) { throw 'No debug APK' }
$sdk = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } else { Join-Path $env:LOCALAPPDATA 'Android\Sdk' }
$adb = Join-Path $sdk 'platform-tools\adb.exe'
$emulator = Join-Path $sdk 'emulator\emulator.exe'
$env:ANDROID_AVD_HOME = Join-Path $root '.cache\android\avd'
$serial = "emulator-$Port"
$out = Join-Path $root 'output\ui-check\android'
New-Item -ItemType Directory -Force -Path $out | Out-Null
# adb reports progress on stderr; only its text output matters here.
function Adb { $ErrorActionPreference = 'Continue'; (& $adb -s $serial @args 2>&1 | ForEach-Object { "$_" }) -join "`n" }
$process = Start-Process -FilePath $emulator -ArgumentList @('-avd', 'rdpplus-ui', '-port', "$Port", '-no-window', '-no-audio', '-no-boot-anim', '-no-snapshot', '-read-only', '-gpu', 'swiftshader_indirect') -PassThru -WindowStyle Hidden
try {
    $deadline = (Get-Date).AddSeconds($BootSeconds)
    do {
        Start-Sleep -Seconds 3
        $booted = (Adb shell getprop sys.boot_completed).Trim()
        if ($process.HasExited) { throw "Emulator exited ($($process.ExitCode))" }
    } while ($booted -ne '1' -and (Get-Date) -lt $deadline)
    if ($booted -ne '1') { throw 'Emulator did not boot in time' }
    Adb shell wm dismiss-keyguard | Out-Null
    Adb shell settings put global window_animation_scale 0 | Out-Null
    Adb shell settings put global transition_animation_scale 0 | Out-Null
    $install = Adb install -r -t $Apk
    if ($install -notmatch 'Success') { throw "Install failed: $install" }
    $package = 'dev.rdpplus.client'
    $sizes = @(
        @{ name = 'tablet'; size = '2560x1600'; density = '320' },
        @{ name = 'phone'; size = '1080x2400'; density = '440' }
    )
    $cases = @(
        @{ name = 'home'; start = @('-n', "$package/.DashboardActivity", '--ei', 'page', '0') },
        @{ name = 'settings'; start = @('-n', "$package/.DashboardActivity", '--ei', 'page', '1') },
        @{ name = 'session-keyboard-mouse'; start = @('-n', "$package/.UiPreviewActivity", '--ez', 'mouse', 'true', '--ez', 'keyboard', 'true', '--ez', 'tools', 'true') },
        @{ name = 'session-touch'; start = @('-n', "$package/.UiPreviewActivity", '--ez', 'mouse', 'false', '--ez', 'keyboard', 'false', '--ez', 'tools', 'true') },
        @{ name = 'session-floating-mouse'; start = @('-n', "$package/.UiPreviewActivity", '--ez', 'mouse', 'false', '--ez', 'keyboard', 'false', '--ez', 'tools', 'false', '--ez', 'touchpad', 'true', '--ez', 'floatingMouse', 'true') },
        @{ name = 'session-status'; start = @('-n', "$package/.UiPreviewActivity", '--ez', 'mouse', 'true', '--ez', 'keyboard', 'true', '--ez', 'tools', 'false', '--ez', 'status', 'true') },
        @{ name = 'session-more'; start = @('-n', "$package/.UiPreviewActivity", '--ez', 'mouse', 'false', '--ez', 'keyboard', 'false', '--ez', 'tools', 'true', '--ez', 'more', 'true') }
    )
    $shots = 0
    foreach ($s in $sizes) {
        Adb shell wm size $s.size | Out-Null
        Adb shell wm density $s.density | Out-Null
        foreach ($c in $cases) {
            Adb shell am force-stop $package | Out-Null
            $started = Adb shell am start -W @($c.start)
            if ($started -match 'Error') { Write-Warning "$($s.name)-$($c.name): $started"; continue }
            Start-Sleep -Milliseconds 2500   # first frame; tool panels auto-hide after 6 s
            $remote = "/sdcard/rdpplus-$($s.name)-$($c.name).png"
            Adb shell screencap -p $remote | Out-Null
            $file = Join-Path $out "$($s.name)-$($c.name).png"
            Adb pull $remote $file | Out-Null
            if (Test-Path -LiteralPath $file) { $shots++; Write-Host "UI_SHOT $file" }
        }
    }
    Adb shell wm size reset | Out-Null
    Adb shell wm density reset | Out-Null
    Write-Host "ANDROID_UI_SHOTS $shots"
    if ($shots -eq 0) { exit 1 }
} finally {
    & $adb -s $serial emu kill 2>&1 | Out-Null
    Start-Sleep -Seconds 2
    if (-not $process.HasExited) { Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue }
    # The adb server this started would keep the caller's output pipe open.
    $ErrorActionPreference = 'Continue'; & $adb kill-server 2>&1 | Out-Null
}
