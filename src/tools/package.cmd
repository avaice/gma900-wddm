@echo off
rem Run from src\ inside the WDK 7.1.0 "x86 Free Build Environment" (Windows 7)
rem after "build -cZ". Collects the driver into ..\package and test-signs it.
rem Usage: tools\package.cmd            (free build)
rem        tools\package.cmd chk        (checked build: more debug output)

setlocal
set FLAVOR=fre
if /i "%1"=="chk" set FLAVOR=chk
set OUT=..\package
if not exist %OUT% mkdir %OUT%

copy /y kmd\obj%FLAVOR%_win7_x86\i386\gma9kmd.sys %OUT%\ || goto :err
copy /y umd\obj%FLAVOR%_win7_x86\i386\gma9umd.dll %OUT%\ || goto :err
copy /y tools\obj%FLAVOR%_win7_x86\i386\gma9info.exe %OUT%\ || goto :err
copy /y inf\gma9.inf %OUT%\ || goto :err

rem Test certificate: made once and kept as ..\package\gma9test.cer.
if not exist %OUT%\gma9test.cer (
  rem Reuse the certificate from an earlier build, so the 915 machine
  rem does not have to trust a new one.
  certutil -user -store gma9Test "gma9 test" %OUT%\gma9test.cer >nul 2>&1
)
if not exist %OUT%\gma9test.cer (
  makecert -r -pe -ss gma9Test -n "CN=gma9 test" %OUT%\gma9test.cer || goto :err
)

rem Sign binary files before computing catalog member hashes.
call :sign %OUT%\gma9kmd.sys %OUT%\gma9umd.dll
if errorlevel 1 goto :err
inf2cat /driver:%OUT% /os:7_X86 || goto :err
call :sign %OUT%\gma9.cat
if errorlevel 1 goto :err
echo.
for %%F in (Restore2D.reg Enable3D.reg) do (
  copy /y "..\%%F" "%OUT%\" >nul || goto :err
)
rem diagnostics (see docs\TROUBLESHOOTING.md)
for %%F in (Aero.cmd Probe3D.cmd Check3D.cmd SaveLog.cmd collect.cmd) do (
  copy /y "..\debug\%%F" "%OUT%\" >nul || goto :err
)
echo Package ready in %OUT%. Copy it with gma9test.cer to the 915 machine.
exit /b 0
:sign
if /i "%GMA9_OFFLINE%"=="1" goto :local
signtool sign /v /s gma9Test /n "gma9 test" /t http://timestamp.digicert.com %*
if not errorlevel 1 exit /b 0
:local
signtool sign /v /s gma9Test /n "gma9 test" %*
if errorlevel 1 exit /b 1
exit /b 0
:err
echo Packaging failed.
exit /b 1
