@echo off
rem Speaks one sentence through the DECtalk USB DLL, as a program would.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0kit.ps1" -Action say
echo.
echo The report is in say-report.txt, in this folder.
pause
