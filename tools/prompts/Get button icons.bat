@echo off
rem NFSCVita button icons: double-click to download XtendedInput's icon file. See get_button_icons.ps1.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0get_button_icons.ps1" %*
echo.
pause
