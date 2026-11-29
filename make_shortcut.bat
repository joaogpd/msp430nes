@echo off
rem Usage: make_shortcut.bat [play.bat arguments]
rem   e.g. make_shortcut.bat              (shortcut runs plain play.bat)
rem        make_shortcut.bat COM7 921600  (shortcut always uses COM7 @ 921600)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\create_shortcut.ps1" -Arguments "%*"
pause
