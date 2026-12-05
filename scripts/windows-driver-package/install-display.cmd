@echo off
rem PaneCast virtual display driver: runs install-display.ps1 with the execution policy bypassed
rem for this one call (no system setting changes). Start it with "Run as administrator".
rem Arguments are passed through: install-display.cmd -Uninstall
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install-display.ps1" %*
echo.
pause
