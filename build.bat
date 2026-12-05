@echo off
rem Builds all of libdtusb: the library and its programs, the drop-in DLLs, the NVDA
rem add-on and the SAPI voices' installer. The build-*.bat files build one part each.
rem It first installs what it needs and does not find, after asking; add -Yes to
rem install without asking. See tools\build.ps1.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\build.ps1" all %*
set "result=%errorlevel%"
rem Started from Explorer, the window would close at once: keep it open.
echo %cmdcmdline% | find /i "%~nx0" >nul && pause
exit /b %result%
