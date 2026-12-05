@echo off
rem Double-click to install the R2 Clock sync task (starts at boot).
rem Extra arguments are passed on, e.g.:  install_task.cmd --24h
rem                                       install_task.cmd -Mode Logon
rem                                       install_task.cmd -Uninstall
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install_task.ps1" %*
if "%~1"=="" pause
