@echo off
rem Removes Frame Home and everything it made from the Steam Frame, and gives SteamVR its own environment back.
rem Asks whether to keep the environments installed on the headset.
setlocal
set "HOSTFILE=%APPDATA%\FrameStudio\frame-host.txt"
set "FRAMEHOST="
if exist "%HOSTFILE%" set /p FRAMEHOST=<"%HOSTFILE%"
if "%FRAMEHOST%"=="" set "FRAMEHOST=frame"
set /p ENTERED=Steam Frame address [%FRAMEHOST%]:
if not "%ENTERED%"=="" set "FRAMEHOST=%ENTERED%"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install-frame-home.ps1" -HostName "%FRAMEHOST%" -Uninstall %*
if errorlevel 1 (echo. & echo Frame Home was NOT removed: see the messages above.) else (echo. & echo Done.)
pause
