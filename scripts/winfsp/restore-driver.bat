@echo off
rem Restores the last known-good self-built WinFsp driver from build\driver-backup.
rem Run as Administrator when no BeeGFS mount is active (or after a crash reboot).
setlocal
net session >nul 2>&1 || (echo Please run as Administrator. & exit /b 1)

set "ROOT=%~dp0..\.."
set "BACKUP=%ROOT%\build\driver-backup"
set "TARGET=%ROOT%\runtime\winfsp"

if not exist "%BACKUP%\winfsp-x64.sys" (
    echo Backup not found: %BACKUP%\winfsp-x64.sys
    exit /b 2
)

rem The WinFsp service denies SERVICE_STOP to everyone by design. Unload the driver through
rem fsptool (the supported path) so the loaded .sys can be replaced without a reboot.
if exist "%TARGET%\fsptool-x64.exe" (
    "%TARGET%\fsptool-x64.exe" unload >nul 2>&1
) else (
    echo fsptool-x64.exe not found in %TARGET%; reboot after the copy if the service is running.
)
timeout /t 3 /nobreak >nul

copy /y "%BACKUP%\winfsp-x64.sys" "%TARGET%\winfsp-x64.sys" || exit /b 3
copy /y "%BACKUP%\winfsp-x64.dll" "%TARGET%\winfsp-x64.dll" || exit /b 3
copy /y "%BACKUP%\winfsp-x64.cer" "%TARGET%\winfsp-x64.cer" || exit /b 3

if exist "%TARGET%\fsptool-x64.exe" (
    "%TARGET%\fsptool-x64.exe" load >nul 2>&1
) else (
    sc start WinFsp >nul 2>&1
)
sc query WinFsp | findstr /i "RUNNING" >nul
if errorlevel 1 (
    echo Driver copied, but the WinFsp service did not start. Reboot and retry.
    exit /b 4
)
echo Known-good WinFsp driver restored.
exit /b 0
