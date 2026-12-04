@echo off
rem One-click flasher for the ESP32-S3 round-screen media player.
rem Keep this file ASCII-only; all messages come from flash.py.
setlocal
title ESP32-S3 Media Player Flasher
set "PY=%USERPROFILE%\.platformio\penv\Scripts\python.exe"
if not exist "%PY%" set "PY=python"
"%PY%" "%~dp0flash.py" %*
if errorlevel 9009 (
  echo.
  echo Python was not found. Install Python, then run:  pip install esptool
)
echo.
pause
