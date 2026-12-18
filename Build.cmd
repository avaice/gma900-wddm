@echo off
setlocal EnableExtensions DisableDelayedExpansion
title gma9 0.4.0 - Win7 x86
if /i "%~1"=="--worker" goto worker
echo gma9 0.4.0 - preparing the build...
pushd "%~dp0" || goto folder
if not exist "src\dirs" goto folder
if not exist "src\tools\package.cmd" goto folder
set "GMA9_LOG=Build.log"
> "%GMA9_LOG%" echo gma9 0.4.0 - %DATE% %TIME%
if errorlevel 1 goto readonly
echo Building. Output is being saved to Build.log in this folder.
echo Keep this window open until the package folder or the log appears.
"%SystemRoot%\System32\cmd.exe" /d /c .\Build.cmd --worker >> "%GMA9_LOG%" 2>&1
set "GMA9_RC=%ERRORLEVEL%"
if not "%GMA9_RC%"=="255" goto checkresult
"%SystemRoot%\System32\findstr.exe" /b /l /c:"[2/4]" "%GMA9_LOG%" >nul
if not errorlevel 1 goto failed
echo Retrying WDK setup with a minimal PATH...
>> "%GMA9_LOG%" echo WDK initialization returned 255. Retrying with a minimal PATH.
"%SystemRoot%\System32\cmd.exe" /d /e:on /v:off /c .\Build.cmd --worker clean >> "%GMA9_LOG%" 2>&1
set "GMA9_RC=%ERRORLEVEL%"
:checkresult
if not "%GMA9_RC%"=="0" goto failed
"%SystemRoot%\System32\findstr.exe" /x /l /c:"GMA9_PACKAGE_OK" "%GMA9_LOG%" >nul
if errorlevel 1 goto failed
echo Build complete. No driver has been installed.
start "" "%SystemRoot%\explorer.exe" "%CD%\package"
popd
exit /b 0
:failed
>> "%GMA9_LOG%" echo Build failed or interrupted. Exit code %GMA9_RC%. Do not install this package.
type "%GMA9_LOG%"
start "" "%SystemRoot%\System32\notepad.exe" "%CD%\Build.log"
popd
goto stop
:readonly
echo Cannot write Build.log. Extract the ZIP to a writable local folder.
goto stop
:folder
echo Missing source files. Extract the entire ZIP before starting Build.cmd.
:stop
if not defined GMA9_FROM_START pause
exit /b 1

:worker
for %%P in ("%~dp0.") do set "GMA9_PROJECT=%%~fsP\"
set GMA9_PROJECT | "%SystemRoot%\System32\findstr.exe" /l /c:"(" /c:")" /c:" " >nul
if errorlevel 1 goto pathok
echo Move the extracted folder to C:\gma9-0_3_5 and run Build.cmd again.
exit /b 2
:pathok
echo [1/4] Looking for WDK 7.1
if /i "%DDK_TARGET_OS%"=="Win7" if /i "%_BUILDARCH%"=="x86" if /i "%DDKBUILDENV%"=="fre" goto ready
set "GMA9_KIT=%GMA9_WDK%"
if defined GMA9_KIT goto setup
if defined BASEDIR if exist "%BASEDIR%\bin\setenv.bat" set "GMA9_KIT=%BASEDIR%"
if defined GMA9_KIT goto setup
for %%D in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do if not defined GMA9_KIT if exist "%%D:\WinDDK\7600.16385.1\bin\setenv.bat" set "GMA9_KIT=%%D:\WinDDK\7600.16385.1"
if not defined GMA9_KIT goto missing
:setup
if not exist "%GMA9_KIT%\bin\setenv.bat" goto missing
pushd "%GMA9_KIT%" || goto missing
if /i "%~2"=="clean" set "PATH=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\Wbem;%SystemRoot%\System32\WindowsPowerShell\v1.0"
rem WDK 7.1 expects the unquoted kit root with a trailing backslash.
rem Use the installed directory verbatim on standard drive layouts.
set "GMA9_WDKROOT=%CD%"
if /i "%CD:~2%"=="\WinDDK\7600.16385.1" goto loadkit
for %%K in (".") do set "GMA9_WDKROOT=%%~fsK"
:initialize
set GMA9_WDKROOT | "%SystemRoot%\System32\findstr.exe" /r /x /i /c:"GMA9_WDKROOT=[a-z]:[a-z0-9_.~\\-]*" >nul
if errorlevel 1 goto badpath
:loadkit
echo Loading WDK from "%GMA9_WDKROOT%"
call %GMA9_WDKROOT%\bin\setenv.bat %GMA9_WDKROOT%\ fre x86 WIN7
@echo off
echo WDK setup exit code %errorlevel%
popd
:ready
pushd "%GMA9_PROJECT%src" || exit /b 2
echo Target="%DDK_TARGET_OS%" Arch="%_BUILDARCH%" Build="%DDKBUILDENV%"
if defined _BUILDARCH if /i not "%_BUILDARCH%"=="x86" goto wrong
if defined DDKBUILDENV if /i not "%DDKBUILDENV%"=="fre" goto wrong
if defined DDK_TARGET_OS if /i not "%DDK_TARGET_OS%"=="Win7" goto wrong
for %%F in (build.exe) do set "GMA9_BUILD=%%~$PATH:F"
if not defined GMA9_BUILD goto missing
echo [2/4] Compiling with "%GMA9_BUILD%"
"%GMA9_BUILD%" -cZ
if errorlevel 1 goto compileerror
if exist buildfre_win7_x86.err for %%F in (buildfre_win7_x86.err) do if %%~zF GTR 0 goto compileerror
echo [3/4] Checking both driver versions
powershell.exe -NoProfile -Command "$ErrorActionPreference='Stop'; $v=(Get-Item 'kmd\objfre_win7_x86\i386\gma9kmd.sys').VersionInfo.FileVersion; if ($v -ne '0.4.0.0') { throw ('Wrong driver version: '+$v) }"
if errorlevel 1 exit /b 4
powershell.exe -NoProfile -Command "$ErrorActionPreference='Stop'; $v=(Get-Item 'umd\objfre_win7_x86\i386\gma9umd.dll').VersionInfo.FileVersion; if ($v -ne '0.4.0.0') { throw ('Wrong UMD version: '+$v) }"
if errorlevel 1 exit /b 4
echo [4/4] Packaging and signing
call tools\package.cmd
if errorlevel 1 exit /b 5
for %%F in (gma9kmd.sys gma9umd.dll gma9.inf gma9.cat gma9info.exe gma9test.cer) do if not exist "..\package\%%F" exit /b 6
echo GMA9_PACKAGE_OK
exit /b 0
:compileerror
echo Compiler failed.
if exist buildfre_win7_x86.err type buildfre_win7_x86.err
exit /b 3
:wrong
echo Expected Windows 7 x86 Free Build Environment.
exit /b 2
:missing
echo WDK 7.1 or build.exe not found. Check WinDDK\7600.16385.1 or set GMA9_WDK.
exit /b 2

:badpath
echo WDK directory must have a simple path or a DOS short name.
echo Use the WDK x86 Free Build Environment for Windows 7.
exit /b 2
