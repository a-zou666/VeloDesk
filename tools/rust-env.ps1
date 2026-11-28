$ErrorActionPreference = 'Stop'
$rustProjectRoot = Split-Path -Parent $PSScriptRoot
$env:RUSTUP_HOME = 'B:\school\huanjin\rust\rustup'
$env:CARGO_HOME = Join-Path $rustProjectRoot '.cache\cargo'
$env:RUSTUP_TOOLCHAIN = 'stable-x86_64-pc-windows-msvc'
$env:PATH = 'B:\school\huanjin\rust\cargo\bin;' + $env:PATH
. (Join-Path $PSScriptRoot 'native-env.ps1')
