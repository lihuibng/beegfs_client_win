@echo off
setlocal
rem Installs the Windows service that mounts BeeGFS at boot. Run as Administrator.
rem usage: install-service.bat <drive:> <mgmtd-host> [port]
net session >nul 2>&1 || (echo Please run as Administrator. & exit /b 1)
if "%~2"=="" (echo usage: install-service.bat ^<drive:^> ^<mgmtd-host^> [port] & exit /b 1)

sc query WinFsp | findstr /i "RUNNING" >nul
if errorlevel 1 (
    echo WinFsp driver is not running. Run install.bat first.
    exit /b 1
)

if not "%~3"=="" goto withport
> "%~dp0mount.conf" echo mount=%1
>> "%~dp0mount.conf" echo host=%2
>> "%~dp0mount.conf" echo port=8008
goto writeconfigdone
:withport
> "%~dp0mount.conf" echo mount=%1
>> "%~dp0mount.conf" echo host=%2
>> "%~dp0mount.conf" echo port=%3
:writeconfigdone

sc create BeeGFSClient binPath= "\"%~dp0beegfs_mount.exe\"" start= auto depend= WinFsp DisplayName= "BeeGFS Client"
sc description BeeGFSClient "Mounts BeeGFS via WinFsp (mount.conf)"
rem Restart on crash: 5 s, then 10 s, then 30 s; reset the counter after one day.
sc failure BeeGFSClient reset= 86400 actions= restart/5000/restart/10000/restart/30000
sc failureflag BeeGFSClient 1
sc start BeeGFSClient
sc query BeeGFSClient | findstr /i "RUNNING" >nul
if errorlevel 1 (echo Service did not start; check the event log. & exit /b 2)
echo BeeGFSClient service installed using mount.conf
