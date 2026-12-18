@echo off
setlocal
set "OUT=%~dp0gma9-log-%RANDOM%.txt"
call "%~dp0collect.cmd" > "%OUT%" 2>&1
if errorlevel 1 echo Check the output for errors.
if exist "%OUT%" (start "" notepad.exe "%OUT%") else (echo Cannot save log. Extract to a writable folder first. & pause)
