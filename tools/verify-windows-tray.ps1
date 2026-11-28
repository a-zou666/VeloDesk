$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $projectRoot
$env:TEMP=Join-Path $projectRoot 'tmp'
$env:TMP=$env:TEMP
$testRoot=Join-Path $projectRoot ('tmp\tray-test-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $testRoot | Out-Null
function Checked([scriptblock]$Command) { & $Command; if($LASTEXITCODE -ne 0){throw "Tray check failed ($LASTEXITCODE)"} }
$csharp=Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
Checked { & $csharp /nologo /target:exe /platform:x64 "/out:$testRoot\rdpplus-signal.exe" /reference:System.Web.Extensions.dll 'tests\tray_backend_fixture.cs' }
Copy-Item -LiteralPath output/windows/RDPPlus.exe -Destination $testRoot
Checked { & $csharp /nologo /target:exe /platform:x64 /main:WindowsTrayLifecycle '/out:tmp\windows-tray-lifecycle.exe' '/win32manifest:apps\windows-host\launcher.manifest' /reference:System.Windows.Forms.dll /reference:System.Drawing.dll /reference:System.Web.Extensions.dll /reference:System.Management.dll '/resource:apps\windows-host\RDPPlus.ico,RDPPlus.ico' 'apps\windows-host\TrayApplication.cs' 'tests\windows_tray_lifecycle.cs' }
Checked { & './tmp/windows-tray-lifecycle.exe' $testRoot output/windows/rdpplus-signal.exe }
Write-Output "Tray fixture: $testRoot"
