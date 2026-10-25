@echo off
REM Builds the customer installer:  installer\Output\DeskPod-Setup.exe
REM Needs: Python 3.11 with  pip install pywebview pyinstaller pillow numpy yt-dlp   and Inno Setup 6 (https://jrsoftware.org/isinfo.php)
cd /d "%~dp0..\pc_agent"
python -m PyInstaller --noconfirm --onefile --noconsole --icon "%cd%\DeskPod.ico" --name DeskPod --distpath "..\installer\dist" --workpath "..\installer\work" --specpath "..\installer" --add-data "%cd%\static;static" --add-data "%cd%\tools;tools" --paths "%cd%" --hidden-import webview --collect-submodules webview --hidden-import cast --hidden-import music --collect-submodules yt_dlp agent.py
if errorlevel 1 goto fail
cd /d "%~dp0"
set ISCC=%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe
if not exist "%ISCC%" set ISCC=%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe
"%ISCC%" DeskPod.iss
if errorlevel 1 goto fail
echo.
echo Built: %~dp0Output\DeskPod-Setup.exe
pause
exit /b 0
:fail
echo BUILD FAILED
pause
exit /b 1
