@echo off
rem Start once and leave this window open: the assistant drops a request file, this runs the build.
cd /d "%~dp0.."
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0autobuild.ps1" -Watch
pause
