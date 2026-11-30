@echo off
setlocal
rem Run as Administrator. Enables test signing and trusts the WDK test certificate.
rem Takes effect only after a reboot.
set RUNTIME=%~dp0..\..\runtime\winfsp

if not exist "%RUNTIME%\winfsp-x64.cer" (
    echo Missing %RUNTIME%\winfsp-x64.cer
    exit /b 1
)

certutil -addstore -f Root "%RUNTIME%\winfsp-x64.cer" || exit /b 1
certutil -addstore -f TrustedPublisher "%RUNTIME%\winfsp-x64.cer" || exit /b 1
bcdedit /set testsigning on || exit /b 1

echo.
echo Test signing enabled. Reboot required before loading the self-built driver.
exit /b 0
