@echo off
rem Builds the SAPI 5 voices' installer, build\dtusb-sapi-<version>-setup.exe.
rem It first installs what it needs and does not find, after asking; add -Yes to
rem install without asking. See tools\build.ps1.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\build.ps1" sapi %*
set "result=%errorlevel%"
rem Started from Explorer, the window would close at once: keep it open.
echo %cmdcmdline% | find /i "%~nx0" >nul && pause
exit /b %result%
