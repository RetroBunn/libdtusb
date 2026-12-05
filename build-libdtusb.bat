@echo off
rem Builds the library and its programs (dtsay, dtusbapp, the tests), 64-bit, in build\.
rem It first installs what it needs and does not find, after asking; add -Yes to
rem install without asking. See tools\build.ps1.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\build.ps1" libdtusb %*
set "result=%errorlevel%"
rem Started from Explorer, the window would close at once: keep it open.
echo %cmdcmdline% | find /i "%~nx0" >nul && pause
exit /b %result%
