@echo off
REM Pre-flash one Desk Pod: plug it in by USB, double-click this file.
REM Erases the board (so no old Wi-Fi/pairing data is left) and writes the current firmware.
cd /d "%~dp0"
echo.
echo  Desk Pod - flashing a new unit
echo  ------------------------------
echo  If it says "Connecting......" for more than 5 seconds, hold the BOOT button on the board until it starts.
echo.
esptool.exe --chip esp32 --baud 460800 erase_flash
if errorlevel 1 goto fail
esptool.exe --chip esp32 --baud 460800 write_flash 0x0 DeskPod-firmware.bin
if errorlevel 1 goto fail
echo.
echo  DONE. Unplug and plug it back in: the logo plays, then it asks for Wi-Fi.
echo.
pause
exit /b 0
:fail
echo.
echo  FAILED. Check the USB cable (it must carry data), try another USB port, and hold BOOT while "Connecting" shows.
echo.
pause
exit /b 1
