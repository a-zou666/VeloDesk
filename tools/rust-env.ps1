param([ValidateSet('x64','arm64')][string]$Arch = 'x64')
$ErrorActionPreference = 'Stop'
$rustProjectRoot = Split-Path -Parent $PSScriptRoot
if (-not $env:RUSTUP_HOME) {
    $defaultRustup = Join-Path $env:USERPROFILE '.rustup'
    if (Test-Path -LiteralPath $defaultRustup) { $env:RUSTUP_HOME = $defaultRustup }
}
if (-not $env:CARGO_HOME) { $env:CARGO_HOME = Join-Path $rustProjectRoot '.cache\cargo' }
if (-not $env:RUSTUP_TOOLCHAIN) { $env:RUSTUP_TOOLCHAIN = 'stable-x86_64-pc-windows-msvc' }
$defaultCargoBin = Join-Path $env:USERPROFILE '.cargo\bin'
if ((Test-Path -LiteralPath $defaultCargoBin) -and ($env:PATH -notlike "*$defaultCargoBin*")) {
    $env:PATH = $defaultCargoBin + ';' + $env:PATH
}
. (Join-Path $PSScriptRoot 'native-env.ps1') -Arch $Arch
if ($Arch -eq 'arm64') {
    $env:CARGO_TARGET_AARCH64_PC_WINDOWS_MSVC_LINKER = Join-Path $rustProjectRoot 'deps\msvc\VC\Tools\MSVC\14.44.35207\bin\Hostx64\arm64\link.exe'
}
