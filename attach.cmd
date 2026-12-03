@echo off
rem Plugs the emulated DECtalk USB in, with usbip-win2's usbip.exe.
rem Start dtusbip first: it switches the unit on.
setlocal
set "USBIP=%ProgramFiles%\USBip\usbip.exe"
if not exist "%USBIP%" set "USBIP=usbip.exe"

"%USBIP%" port 2>nul | find "127.0.0.1:3240/1-1" >nul
if not errorlevel 1 (
    echo The DECtalk USB is already plugged in.
    goto end
)

"%USBIP%" attach -r 127.0.0.1 -b 1-1
if errorlevel 1 (
    echo.
    echo The DECtalk USB was not plugged in.
    echo If it cannot connect, start dtusbip first.
    echo If access is denied, run this file as administrator.
)

:end
echo.
pause
