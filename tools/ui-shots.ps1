$ErrorActionPreference = 'Stop'
# Screenshots of the Windows workbench from the synthetic fixtures, for layout review.
# Output: output/ui-check/<case>/page-*.png. Never touches the installed program or real devices.
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
Set-Location $root
$exe = Join-Path $root '.cache/rust-target/x86_64-pc-windows-msvc/release/rdpplus.exe'
if (-not (Test-Path -LiteralPath $exe)) { throw "Build the Windows client first: $exe" }
$copy = Join-Path $root 'output/ui-check/RDPPlus-ui-check.exe'
New-Item -ItemType Directory -Force (Split-Path $copy) | Out-Null
Copy-Item -LiteralPath $exe -Destination $copy -Force
$env:RDPPLUS_R1_ERROR = Join-Path $root 'output/ui-check/capture-error.json'
$cases = @(
    @{ name = 'connected-1366x768-100'; fixture = 'tools/rust-r1/connected.json'; w = 1366; h = 768; scale = '1' },
    @{ name = 'connected-1100x650-150'; fixture = 'tools/rust-r1/connected.json'; w = 1100; h = 650; scale = '1.5' },
    @{ name = 'loggedout-1366x768-100'; fixture = 'tools/rust-r1/logged-out.json'; w = 1366; h = 768; scale = '1' },
    @{ name = 'narrow-720x560-100'; fixture = 'tools/rust-r1/connected.json'; w = 720; h = 560; scale = '1' }
)
foreach ($case in $cases) {
    $folder = "output/ui-check/$($case.name)"
    New-Item -ItemType Directory -Force $folder | Out-Null
    $env:SLINT_SCALE_FACTOR = $case.scale
    $process = Start-Process -FilePath $copy -ArgumentList @('--fixture', $case.fixture, '--capture-dir', $folder, '--width', $case.w, '--height', $case.h) -WindowStyle Hidden -PassThru -Wait
    if ($process.ExitCode -ne 0) { throw "Capture failed: $folder exit=$($process.ExitCode)" }
    Write-Output "$folder captured"
}
$env:SLINT_SCALE_FACTOR = $null
