param([int]$Port = 8443)
$ErrorActionPreference = 'Stop'
$packageRoot = $PSScriptRoot
if (-not (Test-Path -LiteralPath (Join-Path $packageRoot 'rdpplus-host.exe'))) { throw 'Run the copy in output/windows after building.' }
$sessionDir = Join-Path $packageRoot ('session-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $sessionDir | Out-Null
# Windows ignores Unix-style file mode bits. Apply a private ACL before secrets are written.
$acl = Get-Acl -LiteralPath $sessionDir
$acl.SetAccessRuleProtection($true, $false)
$identity = [System.Security.Principal.WindowsIdentity]::GetCurrent().User
$rule = [System.Security.AccessControl.FileSystemAccessRule]::new($identity, 'FullControl', 'ContainerInherit,ObjectInherit', 'None', 'Allow')
$acl.AddAccessRule($rule)
Set-Acl -LiteralPath $sessionDir -AclObject $acl
$signal = Start-Process -FilePath (Join-Path $packageRoot 'rdpplus-signal.exe') -ArgumentList @('--port', $Port, '--session-dir', ('"' + $sessionDir + '"')) -WindowStyle Hidden -PassThru -RedirectStandardOutput (Join-Path $sessionDir 'signal.log') -RedirectStandardError (Join-Path $sessionDir 'signal-error.log')
try {
    $config = Join-Path $sessionDir 'host.conf'
    $deadline = (Get-Date).AddSeconds(10)
    while (-not (Test-Path -LiteralPath $config) -or -not (Test-Path -LiteralPath (Join-Path $sessionDir 'pairing.txt'))) {
        if ($signal.HasExited -or (Get-Date) -gt $deadline) { throw 'Signal service failed to start. Check the port.' }
        Start-Sleep -Milliseconds 100
    }
    Write-Host 'Copy one pairing link into RDPPlus on your tablet (choose the LAN address):'
    Get-Content -LiteralPath (Join-Path $sessionDir 'pairing.txt')
    Write-Host 'Keep this window open. Ctrl+C stops the host. Pairing links grant control of this desktop.'
    & (Join-Path $packageRoot 'rdpplus-host.exe') $config
    if ($LASTEXITCODE -ne 0) { throw "Host stopped with error $LASTEXITCODE. See the session logs." }
} finally {
    if (-not $signal.HasExited) { Stop-Process -Id $signal.Id }
    # Leave no pairing capability in the package after the process exits.
    foreach ($name in @('host.conf', 'pairing.txt')) {
        $secretFile = Join-Path $sessionDir $name
        if (Test-Path -LiteralPath $secretFile) { Remove-Item -LiteralPath $secretFile }
    }
}
