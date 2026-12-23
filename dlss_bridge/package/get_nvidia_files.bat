@echo off
title NVIDIA files for the DLSS bridge
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0get_nvidia_files.ps1"
echo.
echo Press any key to close this window.
pause > nul < con
