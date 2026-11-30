@echo off
setlocal
rem Removes the boot mount and the WinFsp driver this package installed.
net session >nul 2>&1 || (echo Please run as Administrator. & exit /b 1)

rem Stop the boot mount first: its service depends on WinFsp.
sc stop BeeGFSClient >nul 2>&1
sc delete BeeGFSClient >nul 2>&1
if exist "%~dp0mount.conf" del "%~dp0mount.conf"

rem Remove the WinFsp service only if it loads this package's driver. A stock or
rem other-product WinFsp service is shared and must not be removed from here.
sc query WinFsp >nul 2>&1
if errorlevel 1 (
    echo No WinFsp service is installed.
    goto done
)
sc qc WinFsp | findstr /i /c:"%~dp0winfsp-x64.sys" >nul
if errorlevel 1 (
    echo The WinFsp service does not belong to this package; left untouched.
    goto done
)
sc stop WinFsp >nul 2>&1
regsvr32 /s /u "%~dp0winfsp-x64.dll"
echo WinFsp service unregistered.

:done
echo To undo test signing: bcdedit /set testsigning off ^& reboot
exit /b 0
