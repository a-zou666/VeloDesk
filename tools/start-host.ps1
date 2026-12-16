param([string]$PublicConfig = (Join-Path $PSScriptRoot 'public-server.json'), [string]$Profile)
$ErrorActionPreference = 'Stop'
$packageRoot = $PSScriptRoot
if (-not (Test-Path -LiteralPath (Join-Path $packageRoot 'rdpplus-host.exe'))) { throw 'Run the copy in output/windows after building.' }
if (-not (Test-Path -LiteralPath $PublicConfig -PathType Leaf)) { throw 'A server relay configuration is required. Pass -PublicConfig with the public-server.json path.' }
if ($PublicConfig.Contains('"') -or ($Profile -and $Profile.Contains('"'))) { throw 'Configuration and profile paths cannot contain a quotation mark.' }
$PublicConfig = (Resolve-Path -LiteralPath $PublicConfig).Path
$sessionDir = Join-Path $packageRoot ('session-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $sessionDir | Out-Null
# Windows ignores Unix-style file mode bits. Apply a private ACL before secrets are written.
$acl = Get-Acl -LiteralPath $sessionDir
$acl.SetAccessRuleProtection($true, $false)
$identity = [System.Security.Principal.WindowsIdentity]::GetCurrent().User
$rule = [System.Security.AccessControl.FileSystemAccessRule]::new($identity, 'FullControl', 'ContainerInherit,ObjectInherit', 'None', 'Allow')
$acl.AddAccessRule($rule)
Set-Acl -LiteralPath $sessionDir -AclObject $acl
$signalArgs = @('--public-config', ('"' + $PublicConfig + '"'), '--session-dir', ('"' + $sessionDir + '"'))
if ($Profile) { $signalArgs += @('--profile', ('"' + $Profile + '"')) }
$signal = Start-Process -FilePath (Join-Path $packageRoot 'rdpplus-signal.exe') -ArgumentList $signalArgs -WindowStyle Hidden -PassThru -RedirectStandardOutput (Join-Path $sessionDir 'signal.log') -RedirectStandardError (Join-Path $sessionDir 'signal-error.log')
try {
    $config = Join-Path $sessionDir 'host.conf'
    $deadline = (Get-Date).AddSeconds(30)
    while (-not (Test-Path -LiteralPath $config) -or -not (Test-Path -LiteralPath (Join-Path $sessionDir 'pairing.txt'))) {
        if ($signal.HasExited -or (Get-Date) -gt $deadline) { throw 'Signal service failed to connect to the configured server relay. Check the session logs.' }
        Start-Sleep -Milliseconds 100
    }
    Write-Host 'Copy the server pairing link into VeloDesk on your controlling device.'
    Get-Content -LiteralPath (Join-Path $sessionDir 'pairing.txt')
    Write-Host 'Keep this window open. Ctrl+C stops the host. Pairing links grant control of this desktop.'
    & (Join-Path $packageRoot 'rdpplus-host.exe') $config
    if ($LASTEXITCODE -ne 0) { throw "Host stopped with error $LASTEXITCODE. See the session logs." }
} finally {
    if (-not $signal.HasExited) { Stop-Process -Id $signal.Id }
    # Leave no pairing capability in the package after the process exits.
    foreach ($name in @('host.conf', 'pairing.txt', 'sharing.json')) {
        $secretFile = Join-Path $sessionDir $name
        if (Test-Path -LiteralPath $secretFile) { Remove-Item -LiteralPath $secretFile }
    }
}
