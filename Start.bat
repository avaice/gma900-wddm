@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "GMA9_FROM_START=1"
echo gma9 0.4.0 - starting...
pushd "%~dp0" || goto missing
if not exist ".\Build.cmd" goto missing
"%SystemRoot%\System32\cmd.exe" /d /c .\Build.cmd
if errorlevel 1 goto stopped
popd
exit /b 0
:missing
echo Extract the entire ZIP to a writable folder first.
:stopped
echo Build did not complete. See Build.log if present.
pause
exit /b 1
