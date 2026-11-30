@echo off
setlocal
net session >nul 2>&1 || (echo Please run as Administrator. & exit /b 1)
sc stop BeeGFSClient >nul 2>&1
sc delete BeeGFSClient
if exist "%~dp0mount.conf" del "%~dp0mount.conf"
echo BeeGFSClient service removed.
