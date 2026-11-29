<#
.SYNOPSIS
    Create (or refresh) a Desktop shortcut that launches the NES emulator terminal via play.bat.
.DESCRIPTION
    Anything passed in -Arguments is forwarded to play.bat every time the shortcut runs,
    e.g. "COM7 921600" for an external USB-serial adapter.
.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\tools\create_shortcut.ps1
    powershell -ExecutionPolicy Bypass -File .\tools\create_shortcut.ps1 -Arguments "COM7 921600"
#>
param(
    [string]$Arguments = "",
    [string]$Name = "NES (MSP430)"
)

$projectDir = Split-Path -Parent $PSScriptRoot
$desktop    = [Environment]::GetFolderPath("Desktop")   # follows OneDrive-redirected Desktops
$lnkPath    = Join-Path $desktop "$Name.lnk"

$shell = New-Object -ComObject WScript.Shell
$lnk = $shell.CreateShortcut($lnkPath)
$lnk.TargetPath       = Join-Path $projectDir "play.bat"
$lnk.Arguments        = $Arguments.Trim()
$lnk.WorkingDirectory = $projectDir
$lnk.IconLocation     = (Join-Path $PSScriptRoot "nes.ico") + ",0"
$lnk.Description      = "Open the MSP430FR5994 NES emulator UART terminal"
$lnk.Save()

$shown = if ($lnk.Arguments) { " (play.bat $($lnk.Arguments))" } else { "" }
Write-Host "Shortcut created: $lnkPath$shown" -ForegroundColor Green
