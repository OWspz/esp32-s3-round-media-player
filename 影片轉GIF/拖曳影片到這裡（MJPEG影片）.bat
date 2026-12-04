@echo off
rem Drop video files onto this file to convert them to round 360x360 MJPEG AVI videos with sound (play from SD card).
rem Usage: select video files in Explorer and drop them onto this file. See README.md.
rem Keep this file ASCII-only and free of "if ( ... )" blocks: a dropped path that
rem contains parentheses but no spaces arrives unquoted and would break such a block.
chcp 65001 >nul
set PYTHONUTF8=1
set PYTHONIOENCODING=utf-8
python "%~dp0video2gif.py" --format avi --ask %*
if errorlevel 9009 echo Python was not found. Install Python 3 from https://www.python.org/downloads/ (tick "Add python.exe to PATH"), then run:  pip install imageio-ffmpeg
echo.
pause
