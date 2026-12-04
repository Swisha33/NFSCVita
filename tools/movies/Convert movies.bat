@echo off
rem NFSCVita movie converter: double-click, choose the Need for Speed Carbon folder, wait. See convert_movies.ps1.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0convert_movies.ps1" %*
echo.
pause
