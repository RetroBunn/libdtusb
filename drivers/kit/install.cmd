@echo off
rem Installs the drop-in DLLs and speech modules. Windows asks for administrator rights.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0kit.ps1" -Action install
echo.
echo The report is in install-report.txt, in this folder.
pause
