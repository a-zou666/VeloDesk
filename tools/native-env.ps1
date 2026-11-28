$projectRoot = Split-Path -Parent $PSScriptRoot
$toolset = Join-Path $projectRoot 'deps\msvc\VC\Tools\MSVC\14.44.35207'
if (-not (Test-Path -LiteralPath (Join-Path $toolset 'bin\Hostx64\x64\cl.exe'))) { throw 'Run python tools/bootstrap_msvc.py first.' }
$sdkRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10'
$sdkVersion = Get-ChildItem -LiteralPath (Join-Path $sdkRoot 'Include') -Directory | Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
$env:PATH = (Join-Path $toolset 'bin\Hostx64\x64') + ';' + (Join-Path $sdkRoot "bin\$sdkVersion\x64") + ';' + $env:PATH
$env:INCLUDE = (Join-Path $toolset 'include') + ';' + (Join-Path $sdkRoot "Include\$sdkVersion\ucrt") + ';' + (Join-Path $sdkRoot "Include\$sdkVersion\shared") + ';' + (Join-Path $sdkRoot "Include\$sdkVersion\um") + ';' + (Join-Path $sdkRoot "Include\$sdkVersion\winrt")
$env:LIB = (Join-Path $toolset 'lib\x64') + ';' + (Join-Path $sdkRoot "Lib\$sdkVersion\ucrt\x64") + ';' + (Join-Path $sdkRoot "Lib\$sdkVersion\um\x64")
