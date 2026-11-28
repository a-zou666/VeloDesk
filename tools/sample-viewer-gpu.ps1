param([int]$ProcessId,[int]$Seconds=1800,[string]$Output='output/rust-r2/gpu-stability.csv')
$ErrorActionPreference='Stop'
if($ProcessId -le 0){throw 'Explicit fixture process ID required'}
"elapsed_ms,dedicated_bytes,shared_bytes,committed_bytes" | Set-Content -LiteralPath $Output
$watch=[Diagnostics.Stopwatch]::StartNew()
while($watch.Elapsed.TotalSeconds -lt $Seconds){
 if(-not (Get-Process -Id $ProcessId -ErrorAction SilentlyContinue)){break}
 $instances=@(Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUProcessMemory | Where-Object{$_.Name -like "pid_${ProcessId}_*"})
 $dedicated=($instances | Measure-Object DedicatedUsage -Sum).Sum
 $shared=($instances | Measure-Object SharedUsage -Sum).Sum
 $committed=($instances | Measure-Object TotalCommitted -Sum).Sum
 "$($watch.ElapsedMilliseconds),$dedicated,$shared,$committed" | Add-Content -LiteralPath $Output
 Start-Sleep -Seconds 15
}
