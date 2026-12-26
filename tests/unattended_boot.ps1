# Read-only observations inside an isolated Windows VM via PowerShell Direct
# or a non-interactive remote shell. Run once per externally prepared phase.
# This script never reboots, locks, switches users, starts, stops or installs anything.
[CmdletBinding()]
param(
    [switch]$IsolatedVM,
    [ValidateSet('PreLogin','Offline','Locked','Switched','UAC','TrayExited','Disabled','Uninstalled')]
    [string]$Phase = 'PreLogin',
    [ValidateRange(1, 600)][int]$TimeoutSeconds = 90,
    [string]$OwnerSid
)
$ErrorActionPreference = 'Stop'
foreach ($name in 'HTTP_PROXY','HTTPS_PROXY','ALL_PROXY') {
    if ([Environment]::GetEnvironmentVariable($name) -match '10808') {
        [Environment]::SetEnvironmentVariable($name,$null,'Process')
    }
}
if (-not $IsolatedVM) {
    throw 'VM-only test. Use -IsolatedVM inside an isolated Windows guest after preparing the specified phase.'
}
$model = (Get-CimInstance Win32_ComputerSystem).Model
if ($model -notmatch 'Virtual Machine|VMware|VirtualBox|KVM|QEMU|HVM|Parallels|Virtual Platform') {
    throw 'Unrecognized VM model. Refusing to run.'
}
if ($Phase -eq 'Switched' -and -not $OwnerSid) { throw 'Switched requires -OwnerSid of the enrolled account.' }
$root = Join-Path $env:ProgramData 'VeloDesk\Host'
$enrollment = Join-Path $root 'enrollment.dat'
$config = Join-Path $root 'session\host.conf'
$boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
$end = (Get-Date).AddSeconds($TimeoutSeconds)
$stable = 0
do {
    $svc = Get-CimInstance Win32_Service -Filter "Name='RDPPlusHelper'"
    $procs = @(Get-CimInstance Win32_Process -Filter "Name='rdpplus-signal.exe' OR Name='rdpplus-host.exe' OR Name='RDPPlus.exe' OR Name='LogonUI.exe' OR Name='consent.exe' OR Name='explorer.exe'")
    $agents = @($procs | Where-Object { $_.Name -eq 'rdpplus-signal.exe' -and $_.CommandLine -match '--unattended-agent\b' })
    $hosts = @($procs | Where-Object { $_.Name -eq 'rdpplus-host.exe' })
    $desktop = @($procs | Where-Object { $_.Name -eq 'explorer.exe' })
    $interactive = @(Get-CimInstance Win32_LogonSession -Filter 'LogonType=2 OR LogonType=10 OR LogonType=11' | Where-Object {
        @(Get-CimAssociatedInstance -InputObject $_ -Association Win32_LoggedOnUser -ResultClassName Win32_UserAccount).Count
    })
    $enabled = $svc -and $svc.StartMode -eq 'Auto' -and $svc.StartName -eq 'LocalSystem' -and $svc.State -eq 'Running'
    $agentOK = $enabled -and $agents.Count -eq 1 -and $agents[0].SessionId -eq 0 -and $agents[0].ParentProcessId -eq $svc.ProcessId
    $hostOK = $enabled -and $hosts.Count -eq 1 -and $hosts[0].ParentProcessId -eq $svc.ProcessId -and
        $hosts[0].CommandLine -match ("--managed-parent\s+" + $svc.ProcessId + "\b") -and
        $hosts[0].CommandLine -like "*$config*" -and (Test-Path -LiteralPath $config) -and
        (Get-Item -LiteralPath $config).LastWriteTime -ge $boot
    $enrolled = Test-Path -LiteralPath $enrollment
    $ready = $agentOK -and $hostOK -and $enrolled
    switch ($Phase) {
        'PreLogin' { $ok = $ready -and !$desktop.Count -and !$interactive.Count }
        'Offline' { $ok = $agentOK -and $enrolled -and !$hosts.Count -and !$interactive.Count }
        'Locked' { $ok = $ready -and $interactive.Count -gt 0 -and @($procs | Where-Object { $_.Name -eq 'LogonUI.exe' -and $_.SessionId -eq $hosts[0].SessionId }).Count -gt 0 }
        'UAC' { $ok = $ready -and @($procs | Where-Object { $_.Name -eq 'consent.exe' -and $_.SessionId -eq $hosts[0].SessionId }).Count -eq 1 }
        'Switched' {
            $others = @($desktop | Where-Object { (Invoke-CimMethod -InputObject $_ -MethodName GetOwnerSid).Sid -ne $OwnerSid })
            $ok = $agentOK -and $others.Count -gt 0 -and !$hosts.Count
        }
        'TrayExited' { $ok = $ready -and $interactive.Count -gt 0 -and !@($procs | Where-Object Name -eq 'RDPPlus.exe').Count }
        'Disabled' { $ok = $enabled -and !$agents.Count -and !$hosts.Count }
        'Uninstalled' { $ok = !$svc -and !$agents.Count -and !$hosts.Count -and !$enrolled -and !(Test-Path -LiteralPath $config) }
    }
    if ($ok) { $stable++ } else { $stable = 0 }
    if ($stable -ge 3) {
        [pscustomobject]@{Phase=$Phase; Boot=$boot; Supervisor=[bool]$enabled; Agents=$agents.Count; Hosts=$hosts.Count; Logons=$interactive.Count}
        return
    }
    Start-Sleep -Milliseconds 500
} while ((Get-Date) -lt $end)
throw "Phase $Phase failed. Supervisor=$enabled agents=$($agents.Count) hosts=$($hosts.Count) logons=$($interactive.Count) enrolled=$enrolled"
