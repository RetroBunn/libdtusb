@echo off
rem Builds the NVDA add-on, build\dtusbemu-<version>.nvda-addon.
rem It first installs what it needs and does not find, after asking; add -Yes to
rem install without asking. See tools\build.ps1.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\build.ps1" nvda %*
set "result=%errorlevel%"
rem Started from Explorer, the window would close at once: keep it open.
echo %cmdcmdline% | find /i "%~nx0" >nul && pause
exit /b %result%
