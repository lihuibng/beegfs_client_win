@echo off
rem Mounts the BeeGFS drive, exercises basic I/O and unmounts. Run as Administrator.
rem usage: mount-smoke.bat <drive:> <mgmtd-host> [port]
setlocal
if "%~2"=="" (echo usage: mount-smoke.bat ^<drive:^> ^<mgmtd-host^> [port] & exit /b 1)
set EXE=%~dp0..\..\out\build\release\Release\beegfs_mount.exe
if not exist "%EXE%" set EXE=%~dp0..\..\out\build\tests\Debug\beegfs_mount.exe

start "" /b "%EXE%" %1 %2 %3
timeout /t 3 /nobreak >nul
type %1\win-test\hello.txt || (taskkill /f /im beegfs_mount.exe >nul 2>&1 & exit /b 1)
echo smoke-data > %1\win-mut\mount-smoke.txt || (taskkill /f /im beegfs_mount.exe >nul 2>&1 & exit /b 1)
type %1\win-mut\mount-smoke.txt
del %1\win-mut\mount-smoke.txt
taskkill /f /im beegfs_mount.exe >nul 2>&1
echo mount smoke OK
