@echo off
rem Looks at JAWS and any DECtalk USB files on this computer. Changes nothing.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0kit.ps1" -Action check
echo.
echo The report is in check-report.txt, in this folder.
pause
