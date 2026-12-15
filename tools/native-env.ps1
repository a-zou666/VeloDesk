param([ValidateSet('x64','arm64')][string]$Arch = 'x64')
$projectRoot = Split-Path -Parent $PSScriptRoot
$toolset = Join-Path $projectRoot 'deps\msvc\VC\Tools\MSVC\14.44.35207'
$clRel = if ($Arch -eq 'arm64') { 'bin\Hostx64\arm64\cl.exe' } else { 'bin\Hostx64\x64\cl.exe' }
if (-not (Test-Path -LiteralPath (Join-Path $toolset $clRel))) {
    $hint = if ($Arch -eq 'arm64') { 'Run python tools/bootstrap_msvc.py --arch arm64 first.' } else { 'Run python tools/bootstrap_msvc.py first.' }
    throw $hint
}
$sdkRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10'
$sdkVersion = Get-ChildItem -LiteralPath (Join-Path $sdkRoot 'Include') -Directory | Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
if ($Arch -eq 'arm64') {
    $env:PATH = (Join-Path $toolset 'bin\Hostx64\arm64') + ';' + (Join-Path $toolset 'bin\Hostx64\x64') + ';' + (Join-Path $sdkRoot "bin\$sdkVersion\x64") + ';' + $env:PATH
} else {
    $env:PATH = (Join-Path $toolset 'bin\Hostx64\x64') + ';' + (Join-Path $sdkRoot "bin\$sdkVersion\x64") + ';' + $env:PATH
}
$env:INCLUDE = (Join-Path $toolset 'include') + ';' + (Join-Path $sdkRoot "Include\$sdkVersion\ucrt") + ';' + (Join-Path $sdkRoot "Include\$sdkVersion\shared") + ';' + (Join-Path $sdkRoot "Include\$sdkVersion\um") + ';' + (Join-Path $sdkRoot "Include\$sdkVersion\winrt")
$env:LIB = (Join-Path $toolset "lib\$Arch") + ';' + (Join-Path $sdkRoot "Lib\$sdkVersion\ucrt\$Arch") + ';' + (Join-Path $sdkRoot "Lib\$sdkVersion\um\$Arch")
