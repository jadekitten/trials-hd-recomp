@echo off
rem Opens the Trials HD installer window (tools\installer\Installer.ps1).
rem Options are passed through, e.g.  Install.bat -Auto -Package "<package file>" -Dest "<folder>"
start "" powershell.exe -NoProfile -ExecutionPolicy Bypass -STA -WindowStyle Hidden -File "%~dp0tools\installer\Installer.ps1" %*
