param([switch]$Fixture)
$ErrorActionPreference='Stop'
$viewerRoot=(Resolve-Path (Join-Path $PSScriptRoot '..')).Path
. (Join-Path $viewerRoot 'tools/native-env.ps1')
Push-Location $viewerRoot
try {
 New-Item -ItemType Directory -Force '.cache/viewer-core' | Out-Null
 $arguments=@('/nologo','/std:c++20','/MT','/O2','/Zi','/Fd.cache/viewer-core/core.pdb','/EHsc','/bigobj','/Zc:__cplusplus','/utf-8','/DNDEBUG','/DWEBRTC_WIN','/DNOMINMAX','/DWIN32_LEAN_AND_MEAN','/D_CRT_SECURE_NO_WARNINGS','/Icore/include','/Ideps/webrtc/include','/Ideps/webrtc/include/third_party/abseil-cpp','/Ideps/webrtc/include/third_party/libyuv/include','/c','apps/windows-rust/viewer-core/viewer.cpp','/Fo.cache/viewer-core/viewer.obj')
 & cl.exe @arguments
 if($LASTEXITCODE -ne 0){throw 'viewer core compilation failed'}
 & lib.exe /nologo /OUT:.cache/viewer-core/rdpplus_viewer.lib .cache/viewer-core/viewer.obj
 if($LASTEXITCODE -ne 0){throw 'viewer core archive failed'}
} finally {Pop-Location}
