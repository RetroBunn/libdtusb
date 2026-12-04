@echo off
rem Unplugs the emulated DECtalk USB, with usbip-win2's usbip.exe.
rem It stays switched on until dtusbapp closes, like the real unit.
setlocal EnableDelayedExpansion
set "USBIP=%ProgramFiles%\USBip\usbip.exe"
if not exist "%USBIP%" set "USBIP=usbip.exe"

rem find the port it is on: "Port 01: ..." comes before its address
set "CUR="
set "PORT="
for /f "delims=" %%l in ('""%USBIP%" port"') do (
    set "LINE=%%l"
    for /f "tokens=1,2 delims=: " %%a in ("%%l") do if "%%a"=="Port" set "CUR=%%b"
    if not "!LINE:127.0.0.1:3240/1-1=!"=="!LINE!" set "PORT=!CUR!"
)
if not defined PORT (
    echo The DECtalk USB is not plugged in.
    goto end
)

rem "Port 09" must be given as 9: usbip.exe reads a leading 0 as octal
for /f "tokens=* delims=0" %%n in ("%PORT%") do set "PORT=%%n"
"%USBIP%" detach -p %PORT%

:end
echo.
pause
