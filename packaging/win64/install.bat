@echo off
setlocal
rem Installs the bundled self-built WinFsp driver. Run as Administrator.
net session >nul 2>&1 || (echo Please run as Administrator. & exit /b 1)
if not exist "%~dp0winfsp-x64.sys" (echo Missing winfsp-x64.sys & exit /b 1)

certutil -addstore -f Root "%~dp0winfsp-x64.cer" || exit /b 1
certutil -addstore -f TrustedPublisher "%~dp0winfsp-x64.cer" || exit /b 1
bcdedit /set testsigning on || exit /b 1

rem The bundled driver carries the cache-purge patch. Never fall back to another copy:
rem a stock driver works but leaves mapped pages stale after a remote change.
sc query WinFsp >nul 2>&1
if errorlevel 1 goto register
sc qc WinFsp | findstr /i /c:"%~dp0winfsp-x64.sys" >nul
if errorlevel 1 (
    echo.
    echo A different WinFsp driver is already registered:
    sc qc WinFsp | findstr /i "BINARY_PATH_NAME"
    echo This package ships a patched driver and refuses to use that one.
    echo Remove the existing WinFsp first, or switch it with fsptool unload/copy/load.
    exit /b 3
)
echo The bundled WinFsp driver is already registered.
goto start

:register
regsvr32 /s "%~dp0winfsp-x64.dll" || exit /b 1

:start
sc config WinFsp start= auto >nul 2>&1
sc start WinFsp >nul 2>&1
sc query WinFsp | findstr /i "RUNNING" >nul
if errorlevel 1 (
    echo.
    echo The WinFsp service is not running yet.
    echo Reboot Windows once (testsigning), then run install.bat again.
    exit /b 2
)
echo WinFsp driver is installed and running.
exit /b 0
