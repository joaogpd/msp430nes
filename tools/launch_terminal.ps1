<#
.SYNOPSIS
    Launch a UTF-8 ANSI terminal connected to the MSP430FR5994 LaunchPad running the NES emulator.
.DESCRIPTION
    Adapted from mspgame/tools/launch_terminal.ps1. Differences for the NES project:
      * The firmware draws with UTF-8 upper-half blocks (U+2580) and 16-colour ANSI,
        so the inline terminal decodes the serial stream as UTF-8 (stateful, so multi-byte
        sequences split across reads are not corrupted).
      * The picture is 64 x 30 character cells, so PuTTY is started from a saved session
        ("MSP430 NES") with a 64x32 window and UTF-8 translation, and the inline console
        is enlarged to at least 32 rows when possible.
    Controls (sent as raw keys): W/A/S/D = D-pad, J = A, K = B, Enter = Start, Space = Select.
.EXAMPLE
    .\tools\launch_terminal.ps1
    .\tools\launch_terminal.ps1 -Mode inline
    .\tools\launch_terminal.ps1 -Port COM5
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [ValidateSet(9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600)]
    [int]$Baud = 115200,

    [Parameter(Position = 1)]
    [ValidateSet("auto", "putty", "inline")]
    [string]$Mode = "auto",

    [string]$Port = ""
)

$ErrorActionPreference = "Stop"

$TermCols = 64
$TermRows = 32          # 30 picture rows + status/spare lines
$PuttySessionName = "MSP430 NES"
# Font with Braille (status bar) and block glyphs; Courier New/Consolas lack Braille. Cascadia Mono ships with Windows Terminal.
$FontName = "Cascadia Mono PL"   # per-user install of Cascadia Code 2407.24: has the Unicode octants (U+1CD00..)
$LogDir  = Join-Path (Split-Path $PSScriptRoot -Parent) "capture"
$LogPath = Join-Path $LogDir "terminal.log"   # raw terminal output for tools/capture.py
if (-not (Test-Path $LogDir)) { New-Item -ItemType Directory -Path $LogDir | Out-Null }

function Find-MspUartPort {
    $devices = Get-CimInstance Win32_PnPEntity -Filter "Name LIKE '%(COM%'" -ErrorAction SilentlyContinue
    if (-not $devices) { return $null }

    # Primary match: TI eZ-FET Backchannel UART friendly name
    $match = $devices | Where-Object { $_.Name -match 'MSP Application UART1' } | Select-Object -First 1
    if (-not $match) {
        # Fallback match: TI LaunchPad composite USB VID_2047&PID_0013 interface 02
        $match = $devices | Where-Object { $_.DeviceID -match 'VID_2047&PID_0013&MI_02' } | Select-Object -First 1
    }

    if ($match -and ($match.Name -match '\((COM\d+)\)')) {
        return $Matches[1]
    }
    return $null
}

function Find-PuttyExe {
    $cmd = Get-Command putty -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }

    $candidates = @(
        "${env:ProgramFiles}\PuTTY\putty.exe",
        "${env:ProgramFiles(x86)}\PuTTY\putty.exe"
    )
    foreach ($path in $candidates) {
        if (Test-Path $path) { return $path }
    }
    return $null
}

function Set-PuttyNesSession([string]$ComPort, [int]$BaudRate) {
    # PuTTY stores sessions in HKCU with spaces URL-encoded as %20.
    $key = "HKCU:\Software\SimonTatham\PuTTY\Sessions\" + ($PuttySessionName -replace ' ', '%20')
    if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }

    $strings = @{
        Protocol     = "serial"
        SerialLine   = $ComPort
        LineCodePage = "UTF-8"
        WinTitle     = "NES on MSP430FR5994 ($ComPort)"
        LogFileName  = $LogPath     # raw session output, read by tools/capture.py
        Font         = $FontName    # needs Braille (status bar) and block glyphs
    }
    $dwords = @{
        SerialSpeed        = $BaudRate
        SerialDataBits     = 8
        SerialStopHalfbits = 2      # 1 stop bit
        SerialParity       = 0      # none
        SerialFlowControl  = 0      # none
        TermWidth          = $TermCols
        TermHeight         = $TermRows
        LocalEcho          = 2      # force off
        LocalEdit          = 2      # force off
        WarnOnClose        = 0
        ScrollbackLines    = 0
        LogType            = 2      # all session output (raw bytes)
        LogFileClash       = 0      # overwrite the log on each start
        LogFlush           = 1      # flush often, so the log is current
        LogHeader          = 0      # no "PuTTY log" header line
        FontHeight         = 12
        FontIsBold         = 0
        FontCharSet        = 0
    }
    foreach ($k in $strings.Keys) { Set-ItemProperty -Path $key -Name $k -Value $strings[$k] -Type String }
    foreach ($k in $dwords.Keys)  { Set-ItemProperty -Path $key -Name $k -Value $dwords[$k]  -Type DWord }
}

function Enable-ConsoleAnsi {
    $sig = @"
using System;
using System.Runtime.InteropServices;
public static class Win32Console {
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern IntPtr GetStdHandle(int nStdHandle);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool GetConsoleMode(IntPtr hConsoleHandle, out uint lpMode);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool SetConsoleMode(IntPtr hConsoleHandle, uint dwMode);
}
"@
    Add-Type -TypeDefinition $sig -ErrorAction SilentlyContinue | Out-Null
    $handle = [Win32Console]::GetStdHandle(-11) # STD_OUTPUT_HANDLE
    [uint32]$mode = 0
    if ([Win32Console]::GetConsoleMode($handle, [ref]$mode)) {
        [void][Win32Console]::SetConsoleMode($handle, ($mode -bor 0x0004)) # ENABLE_VIRTUAL_TERMINAL_PROCESSING
    }
}

function Set-ConsoleMinSize {
    # Works in classic conhost; silently ignored in Windows Terminal (which manages its own size).
    try {
        $rawUi = $Host.UI.RawUI
        $buf = $rawUi.BufferSize
        $win = $rawUi.WindowSize
        $w = [Math]::Max($win.Width, $TermCols)
        $h = [Math]::Max($win.Height, $TermRows)
        if ($buf.Width -lt $w -or $buf.Height -lt $h) {
            $rawUi.BufferSize = New-Object Management.Automation.Host.Size ([Math]::Max($buf.Width, $w)), ([Math]::Max($buf.Height, $h))
        }
        $rawUi.WindowSize = New-Object Management.Automation.Host.Size $w, $h
    } catch { }
}

function Start-InlineTerminal([string]$ComPort, [int]$BaudRate) {
    Enable-ConsoleAnsi
    Set-ConsoleMinSize
    $prevOutEnc = [Console]::OutputEncoding
    [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)

    $serial = New-Object System.IO.Ports.SerialPort($ComPort, $BaudRate, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
    $serial.Handshake = [System.IO.Ports.Handshake]::None
    $serial.ReadTimeout = 20
    $serial.WriteTimeout = 500
    $serial.ReadBufferSize = 65536

    $prevTreatCtrlC = [Console]::TreatControlCAsInput
    [Console]::TreatControlCAsInput = $true

    try {
        $serial.Open()
        [Console]::Write("$([char]27)[2J$([char]27)[H")
        Write-Host "Connected to $ComPort @ ${BaudRate} 8N1 - WASD move, J=A, K=B, Enter=Start, Space=Select, Ctrl+] exit" -ForegroundColor DarkGray

        $buf = New-Object byte[] 4096
        $chars = New-Object char[] 4096
        $decoder = [System.Text.Encoding]::UTF8.GetDecoder()   # stateful: keeps partial UTF-8 sequences
        $stdout = [Console]::Out
        $log = [System.IO.File]::Open($LogPath, [System.IO.FileMode]::Create, [System.IO.FileAccess]::Write, [System.IO.FileShare]::ReadWrite)

        while ($true) {
            while ($serial.BytesToRead -gt 0) {
                $count = $serial.Read($buf, 0, [Math]::Min($buf.Length, $serial.BytesToRead))
                if ($count -gt 0) {
                    $log.Write($buf, 0, $count)
                    $log.Flush()
                    $n = $decoder.GetChars($buf, 0, $count, $chars, 0)
                    if ($n -gt 0) { $stdout.Write($chars, 0, $n) }
                }
            }
            $stdout.Flush()

            while ([Console]::KeyAvailable) {
                $key = [Console]::ReadKey($true)
                # Ctrl+] (0x1D) exits cleanly
                if ([int]$key.KeyChar -eq 29) {
                    return
                }

                if ($key.KeyChar -ne [char]0) {
                    $b = [byte]([int]$key.KeyChar -band 0xFF)
                    $serial.Write([byte[]]@($b), 0, 1)
                }
                else {
                    # Arrow keys -> WASD so they work as the D-pad too
                    $alias = switch ($key.Key) {
                        'UpArrow'    { [byte][char]'w' }
                        'DownArrow'  { [byte][char]'s' }
                        'RightArrow' { [byte][char]'d' }
                        'LeftArrow'  { [byte][char]'a' }
                        default      { $null }
                    }
                    if ($null -ne $alias) { $serial.Write([byte[]]@($alias), 0, 1) }
                }
            }

            Start-Sleep -Milliseconds 2
        }
    }
    finally {
        [Console]::TreatControlCAsInput = $prevTreatCtrlC
        if ($log) { $log.Dispose() }
        if ($serial.IsOpen) { $serial.Close() }
        $serial.Dispose()
        [Console]::Write("$([char]27)[?25h$([char]27)[0m`r`n")
        [Console]::OutputEncoding = $prevOutEnc
    }
}

if ([string]::IsNullOrWhiteSpace($Port)) {
    $Port = Find-MspUartPort
}

if ([string]::IsNullOrWhiteSpace($Port)) {
    Write-Error "Could not find 'MSP Application UART1'. Check USB connection and eZ-FET jumpers, or pass -Port COMx."
    exit 1
}

$puttyPath = Find-PuttyExe
if ($Mode -eq "auto") {
    $Mode = if ($puttyPath) { "putty" } else { "inline" }
}

if ($Mode -eq "putty") {
    if (-not $puttyPath) {
        Write-Error "PuTTY was not found. Re-run with -Mode inline to use the built-in terminal."
        exit 1
    }
    Set-PuttyNesSession -ComPort $Port -BaudRate $Baud
    Write-Host "Launching PuTTY ('$PuttySessionName') on $Port @ $Baud 8N1, ${TermCols}x${TermRows}, UTF-8..." -ForegroundColor Green
    Start-Process -FilePath $puttyPath -ArgumentList "-load", "`"$PuttySessionName`""
}
else {
    Start-InlineTerminal -ComPort $Port -BaudRate $Baud
}
