@echo off
title DLSS bridge test
cd /d "%~dp0"
echo cmd started %time% > dlss_test_result.txt
if not exist dlss_test.ps1 goto missing
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0dlss_test.ps1" "%~1" 2> dlss_test_error.txt
set code=%errorlevel%
echo cmd finished %time% code %code% >> dlss_test_result.txt
type dlss_test_error.txt >> dlss_test_result.txt
del dlss_test_error.txt
goto end
:missing
echo dlss_test.ps1 is not in this folder, extract the whole zip first.
echo dlss_test.ps1 missing >> dlss_test_result.txt
:end
echo.
echo Press any key to close this window.
pause > nul < con
