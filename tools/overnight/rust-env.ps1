$ErrorActionPreference = 'Stop'
$taskRoot = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$taskToolchain = Join-Path $taskRoot '.cache/rust-overnight/toolchain'
$env:CARGO_HOME = Join-Path $taskRoot '.cache/cargo'
$env:CARGO_TARGET_DIR = Join-Path $taskRoot '.cache/rust-target'
$env:RUSTC = Join-Path $taskToolchain 'bin/rustc.exe'
$env:RUSTDOC = Join-Path $taskToolchain 'bin/rustdoc.exe'
$env:TEMP = Join-Path $taskRoot 'tmp'
$env:TMP = $env:TEMP
$env:PATH = (Join-Path $taskToolchain 'bin') + ';' + $env:PATH
. (Join-Path $taskRoot 'tools/native-env.ps1')
$env:CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_LINKER = Join-Path $taskRoot 'deps/msvc/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/link.exe'
$env:CC = Join-Path $taskRoot 'deps/msvc/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe'
$env:CXX = $env:CC
