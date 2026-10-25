@echo off
REM Update a Desk Pod you already use: plug it in by USB, double-click this file.
REM Writes only the program, so its Wi-Fi settings and theme are kept. (flash_unit.bat erases everything.)
cd /d "%~dp0"
echo.
echo  Desk Pod - updating the firmware (settings are kept)
echo  If it says "Connecting......" for more than 5 seconds, hold the BOOT button on the board until it starts.
echo.
esptool.exe --chip esp32 --baud 460800 write_flash 0x10000 DeskPod-app.bin
if errorlevel 1 goto fail
echo.
echo  DONE. The Desk Pod restarts by itself.
pause
exit /b 0
:fail
echo  FAILED. Check the USB cable (it must carry data) and hold BOOT while "Connecting" shows.
pause
exit /b 1
