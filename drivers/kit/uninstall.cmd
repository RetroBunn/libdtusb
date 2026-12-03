@echo off
rem Removes them and puts back anything they replaced. Windows asks for administrator rights.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0kit.ps1" -Action uninstall
echo.
echo The report is in uninstall-report.txt, in this folder.
pause
