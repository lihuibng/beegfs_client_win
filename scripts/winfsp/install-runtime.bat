@echo off
setlocal
rem Run as Administrator AFTER rebooting with testsigning enabled.
rem Registers the self-built WinFsp DLL and creates/starts the "WinFsp" kernel service.
set RUNTIME=%~dp0..\..\runtime\winfsp

cd /d "%RUNTIME%" || exit /b 1
if not exist winfsp-x64.dll (
    echo Missing winfsp-x64.dll
    exit /b 1
)
if not exist winfsp-x64.sys (
    echo Missing winfsp-x64.sys
    exit /b 1
)

bcdedit | findstr /i "testsigning" || (
    echo testsigning is not enabled; run enable-testsigning.bat and reboot first.
    exit /b 1
)

regsvr32 /s winfsp-x64.dll || exit /b 1
sc start WinFsp
sc query WinFsp
exit /b 0
