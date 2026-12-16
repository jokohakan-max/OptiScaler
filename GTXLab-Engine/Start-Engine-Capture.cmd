@echo off
setlocal
cd /d "%~dp0"
where powershell.exe >nul 2>&1 || (echo PowerShell not found. & pause & exit /b 1)
powershell.exe -NoLogo -NoProfile -ExecutionPolicy RemoteSigned -File "%~dp0Capture-Engine.ps1"
pause
