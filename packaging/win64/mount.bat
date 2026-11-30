@echo off
if "%~2"=="" (
    echo usage: mount.bat ^<drive:^> ^<mgmtd-host^> [mgmtd-port]
    exit /b 1
)
"%~dp0beegfs_mount.exe" %*
