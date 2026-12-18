@echo off
setlocal EnableExtensions DisableDelayedExpansion
title gma9 0.4.0 - Desktop graphics test
powershell.exe -NoProfile -Command "$id=[Security.Principal.WindowsIdentity]::GetCurrent(); $p=New-Object Security.Principal.WindowsPrincipal -ArgumentList $id; if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {exit 1}"
if errorlevel 1 (
 echo Right-click Check3D.cmd and choose Run as administrator.
 pause
 exit /b 1
)
set "OUT=%~dp0gma9-3D-%RANDOM%.txt"
> "%OUT%" echo gma9 0.4.0 - %DATE% %TIME%
if errorlevel 1 (
 echo Extract the folder to a writable location first.
 pause
 exit /b 1
)
if exist "%~dp0package\gma9info.exe" "%~dp0package\gma9info.exe" >> "%OUT%" 2>&1
if exist "%~dp0gma9info.exe" "%~dp0gma9info.exe" >> "%OUT%" 2>&1
echo Testing desktop composition for 5 seconds...
"%SystemRoot%\System32\WinSAT.exe" dwm -time 5 -width 1024 -height 768 -normalw 3 -v >> "%OUT%" 2>&1
set "RESULT=%ERRORLEVEL%"
>> "%OUT%" echo WinSAT exit code %RESULT%
if exist "%~dp0package\gma9info.exe" "%~dp0package\gma9info.exe" >> "%OUT%" 2>&1
if exist "%~dp0gma9info.exe" "%~dp0gma9info.exe" >> "%OUT%" 2>&1
call "%~dp0collect.cmd" >> "%OUT%" 2>&1
start "" notepad.exe "%OUT%"
exit /b %RESULT%
