$ErrorActionPreference='Stop'
$r1Root=(Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
Set-Location $r1Root
Copy-Item -LiteralPath .cache/rust-target/x86_64-pc-windows-msvc/release/rdpplus.exe -Destination output/rust-r1/RDPPlus-R1.exe
$env:RDPPLUS_R1_ERROR=Join-Path $r1Root 'output/rust-r1/capture-error.json'
foreach($size in @(@(1280,720),@(1366,768),@(2560,1600))){
    foreach($scale in @('1','1.5','2')){
        $percent=[int]([double]$scale*100)
        $folder="output/rust-r1/$($size[0])x$($size[1])-$percent"
        New-Item -ItemType Directory -Force $folder | Out-Null
        $env:SLINT_SCALE_FACTOR=$scale
        $process=Start-Process -FilePath (Join-Path $r1Root 'output/rust-r1/RDPPlus-R1.exe') -ArgumentList @('--fixture','tools/rust-r1/connected.json','--capture-dir',$folder,'--width',$size[0],'--height',$size[1]) -WindowStyle Hidden -PassThru -Wait
        if($process.ExitCode -ne 0){throw "Capture failed: $folder exit=$($process.ExitCode)"}
        $report=Get-Content -LiteralPath "$folder/report.json" -Raw | ConvertFrom-Json
        if($report.error){throw $report.error}
        foreach($capture in $report.captures){if($capture.width -ne $size[0] -or $capture.height -ne $size[1]){throw "Capture dimensions differ: $folder"}}
        Write-Output "$folder : 4 captures"
    }
}
$env:SLINT_SCALE_FACTOR=$null
$folder='output/rust-r1/native-dpi'
New-Item -ItemType Directory -Force $folder | Out-Null
$process=Start-Process -FilePath (Join-Path $r1Root 'output/rust-r1/RDPPlus-R1.exe') -ArgumentList @('--fixture','tools/rust-r1/connected.json','--capture-dir',$folder,'--width',1366,'--height',768) -WindowStyle Hidden -PassThru -Wait
if($process.ExitCode -ne 0){throw 'Native DPI capture failed'}
Write-Output 'native system DPI : 4 captures'
$env:SLINT_SCALE_FACTOR='2'
$folder='output/rust-r1/logged-out-200'
New-Item -ItemType Directory -Force $folder | Out-Null
$process=Start-Process -FilePath (Join-Path $r1Root 'output/rust-r1/RDPPlus-R1.exe') -ArgumentList @('--fixture','tools/rust-r1/logged-out.json','--capture-dir',$folder,'--width',1280,'--height',720) -WindowStyle Hidden -PassThru -Wait
if($process.ExitCode -ne 0){throw 'Logged-out capture failed'}
Write-Output 'logged out : 4 captures'
