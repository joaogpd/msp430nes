@echo off
setlocal
set "BAUD=0"
set "MODE=auto"
set "NATIVE="

for %%A in (%*) do (
    if /I "%%~A"=="inline" (
        set "MODE=inline"
    ) else if /I "%%~A"=="putty" (
        set "MODE=putty"
    ) else if /I "%%~A"=="native" (
        set "NATIVE=-Native"
    ) else (
        set "BAUD=%%~A"
    )
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\launch_terminal.ps1" -Baud %BAUD% -Mode %MODE% %NATIVE%
if errorlevel 1 pause
