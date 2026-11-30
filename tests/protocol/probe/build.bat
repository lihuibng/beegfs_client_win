@echo off
setlocal
cd /d "%~dp0"
where cl >nul 2>&1 || (echo Run this from a Developer Command Prompt. & exit /b 1)
cl /nologo /std:c++20 /EHsc /W4 /O2 probe.cpp /Fe:probe.exe ws2_32.lib bcrypt.lib
