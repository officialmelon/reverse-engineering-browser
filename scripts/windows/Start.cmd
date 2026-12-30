@echo off
rem Double-click to start. Start.cmd -Setup adds shortcuts.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0start.ps1" %*
