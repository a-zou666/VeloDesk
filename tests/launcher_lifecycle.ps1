$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$package = Join-Path $projectRoot 'output\windows'
$testDir = Join-Path $projectRoot ('tmp\launcher-test-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $testDir | Out-Null
$acl = Get-Acl -LiteralPath $testDir
$acl.SetAccessRuleProtection($true, $false)
$acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new(
    [System.Security.Principal.WindowsIdentity]::GetCurrent().User,
    'FullControl', 'ContainerInherit,ObjectInherit', 'None', 'Allow'))
Set-Acl -LiteralPath $testDir -AclObject $acl

function Start-HiddenProcess([string]$File, [string]$Arguments, [hashtable]$Variables) {
    $info = [System.Diagnostics.ProcessStartInfo]::new($File, $Arguments)
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.WorkingDirectory = $testDir
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    foreach ($key in $Variables.Keys) { $info.EnvironmentVariables[$key] = $Variables[$key] }
    return [System.Diagnostics.Process]::Start($info)
}
function Wait-For([scriptblock]$Condition, [string]$Description) {
    $limit = [DateTime]::UtcNow.AddSeconds(15)
    while (-not (& $Condition)) {
        if ([DateTime]::UtcNow -gt $limit) { throw "Timed out: $Description" }
        Start-Sleep -Milliseconds 100
    }
}

$signalProcess = $null
$hostProcess = $null
$parentProcess = $null
$stopEvent = $null
try {
    $listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
    $listener.Start(); $testPort = $listener.LocalEndpoint.Port; $listener.Stop()
    $signalProcess = Start-HiddenProcess (Join-Path $package 'rdpplus-signal.exe') "--port $testPort --session-dir `"$testDir`"" @{}
    $hostConfig = Join-Path $testDir 'host.conf'
    Wait-For { (Test-Path -LiteralPath $hostConfig) -and (Test-Path -LiteralPath (Join-Path $testDir 'pairing.txt')) } 'signal startup'
    foreach ($mode in @('stop-event','parent-exit')) {
        $statusPath = Join-Path $testDir "$mode-status.txt"
        $eventName = 'Local\RDPPlus-test-' + [guid]::NewGuid().ToString('N')
        $stopEvent = [System.Threading.EventWaitHandle]::new($false, [System.Threading.EventResetMode]::ManualReset, $eventName)
        $ownerId = $PID
        if ($mode -eq 'parent-exit') {
            $parentProcess = Start-HiddenProcess (Get-Command python).Source '-c "import time; time.sleep(30)"' @{}
            $ownerId = $parentProcess.Id
        }
        $hostProcess = Start-HiddenProcess (Join-Path $package 'rdpplus-host.exe') "`"$hostConfig`"" @{
            RDPPLUS_STOP_EVENT = $eventName
            RDPPLUS_PARENT_PID = "$ownerId"
            RDPPLUS_STATUS_FILE = $statusPath
        }
        Wait-For { (Test-Path -LiteralPath $statusPath) -and (Get-Content -LiteralPath $statusPath -Raw).Trim() -eq 'waiting' } "$mode host ready"
        if ($mode -eq 'stop-event') { $stopEvent.Set() | Out-Null }
        else { $parentProcess.Kill(); $parentProcess.WaitForExit(); $parentProcess.Dispose(); $parentProcess = $null }
        Wait-For { $hostProcess.HasExited } "$mode native graceful shutdown"
        if ($hostProcess.ExitCode -ne 0) { throw "Native host exited with $($hostProcess.ExitCode)" }
        if ((Get-Content -LiteralPath $statusPath -Raw).Trim() -ne 'stopped') { throw 'Missing graceful stopped status' }
        Write-Output "PASS: $mode -> native host graceful shutdown"
        $hostProcess.Dispose(); $hostProcess = $null
        $stopEvent.Dispose(); $stopEvent = $null
    }
} finally {
    if ($stopEvent) { $stopEvent.Set() | Out-Null }
    foreach ($process in @($hostProcess,$parentProcess,$signalProcess)) {
        if ($process) {
            if (-not $process.HasExited -and -not $process.WaitForExit(5000)) { $process.Kill(); $process.WaitForExit() }
            $process.Dispose()
        }
    }
    if ($stopEvent) { $stopEvent.Dispose() }
    # Only known ephemeral secrets inside this test's workspace directory.
    foreach ($name in @('host.conf','pairing.txt')) {
        $file = Join-Path $testDir $name
        if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
    }
}
