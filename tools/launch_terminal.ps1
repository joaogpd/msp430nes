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
    Controls: W/A/S/D or arrows = D-pad, J = A, K = B, Enter = Start, Space = Select.
    The inline terminal reads the real key state (GetAsyncKeyState, only while its window has focus)
    and sends pad packets (0x1E, 0x40|low nibble, 0x50|high nibble of the NES button mask) on every
    change and about every 100 ms, so held and simultaneous keys are exact. PuTTY can only send
    key-press bytes, which the firmware turns into holds with timing heuristics.
.EXAMPLE
    .\tools\launch_terminal.ps1
    .\tools\launch_terminal.ps1 -Mode inline
    .\tools\launch_terminal.ps1 -Port COM5
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [ValidateSet(0, 9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1000000, 2000000)]
    [int]$Baud = 0,    # 0 = auto: 1000000 on an FTDI port, 115200 on the LaunchPad's own port

    [Parameter(Position = 1)]
    [ValidateSet("auto", "putty", "inline")]
    [string]$Mode = "auto",

    [string]$Port = "",

    # Native 256x240 picture (firmware DISPLAY_NATIVE_DEFAULT 1, or Ctrl+N): 128 x 60 cells, so a 128x62 window with a small font
    [switch]$Native
)

$ErrorActionPreference = "Stop"

$TermCols = 64
$TermRows = 32          # 30 picture rows + status/spare lines
$FontHeight = 12
if ($Native) { $TermCols = 128; $TermRows = 62; $FontHeight = 7 }   # 60 picture rows; tune $FontHeight to your screen
$PuttySessionName = "MSP430 NES"
# Font with Braille (status bar) and block glyphs; Courier New/Consolas lack Braille. Cascadia Mono ships with Windows Terminal.
$FontName = "Cascadia Mono PL"   # per-user install of Cascadia Code 2407.24: has the Unicode octants (U+1CD00..)
$LogDir  = Join-Path (Split-Path $PSScriptRoot -Parent) "capture"
$LogPath = Join-Path $LogDir "terminal.log"   # raw terminal output for tools/capture.py
if (-not (Test-Path $LogDir)) { New-Item -ItemType Directory -Path $LogDir | Out-Null }

# FTDI USB-serial module (VID 0403) wired to UCA0 (P2.0/P2.1): the 1 Mbaud link (firmware UART_BAUD, nes/link_config.h)
function Find-FtdiPort {
    $devices = Get-CimInstance Win32_PnPEntity -Filter "Name LIKE '%(COM%'" -ErrorAction SilentlyContinue
    $match = $devices | Where-Object { $_.DeviceID -match 'VID_0403' } | Select-Object -First 1
    if ($match -and ($match.Name -match '\((COM\d+)\)')) { return $Matches[1] }
    return $null
}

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
        FontHeight         = $FontHeight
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

function Add-KeyState {
    $sig = @"
using System;
using System.Runtime.InteropServices;
public static class KeyState {
    [DllImport("user32.dll")] public static extern short GetAsyncKeyState(int vKey);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("kernel32.dll")] public static extern IntPtr GetConsoleWindow();
}
"@
    Add-Type -TypeDefinition $sig -ErrorAction SilentlyContinue | Out-Null
}

# PIDs of this process and its ancestors: the foreground window belongs to one of them when our
# console (conhost, or the Windows Terminal host) has focus.
function Get-AncestorPids {
    $set = New-Object 'System.Collections.Generic.HashSet[uint32]'
    $id = [uint32]$PID
    for ($i = 0; $i -lt 6 -and $id -gt 0; $i++) {
        [void]$set.Add($id)
        $proc = Get-CimInstance Win32_Process -Filter "ProcessId=$id" -ErrorAction SilentlyContinue
        if (-not $proc) { break }
        $id = [uint32]$proc.ParentProcessId
    }
    return ,$set
}

# NES_BTN_*: A 1, B 2, Select 4, Start 8, Up 16, Down 32, Left 64, Right 128
$PadKeys = @(
    @(0x4A, 1), @(0x4B, 2), @(0x20, 4), @(0x0D, 8),
    @(0x57, 16), @(0x26, 16), @(0x53, 32), @(0x28, 32),
    @(0x41, 64), @(0x25, 64), @(0x44, 128), @(0x27, 128)
)
# Keys the pad packets already cover: not forwarded as bytes (ReadKey would double them)
$GameChars = 'wasdjkWASDJK '

# Windows Terminal profiles "NES on MSP430" and "NES on MSP430 native" (small font, 128x60 picture): no scrollback,
# no padding, so the picture fits exactly
$NativeFontSize = 7      # points, Windows Terminal native profile
function Set-WtFragment {
    $dir = Join-Path $env:LOCALAPPDATA "Microsoft\Windows Terminal\Fragments\msp430nes"
    if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
    $json = @'
{
  "profiles": [
    {
      "name": "NES on MSP430",
      "commandline": "powershell.exe",
      "historySize": 0,
      "padding": "0",
      "scrollbarState": "hidden",
      "cursorShape": "vintage"
    },
    {
      "name": "NES on MSP430 native",
      "commandline": "powershell.exe",
      "historySize": 0,
      "padding": "0",
      "scrollbarState": "hidden",
      "cursorShape": "vintage",
      "font": { "size": __FONT__ }
    }
  ]
}
'@
    $json = $json.Replace("__FONT__", [string]$NativeFontSize)
    [System.IO.File]::WriteAllText((Join-Path $dir "nes.json"), $json, (New-Object System.Text.UTF8Encoding($false)))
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

    Add-KeyState
    $ancestors = Get-AncestorPids
    $conWnd = [KeyState]::GetConsoleWindow()
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $lastPoll = 0; $lastSend = -1000; $lastMask = -1

    $prevTreatCtrlC = [Console]::TreatControlCAsInput
    [Console]::TreatControlCAsInput = $true

    try {
        $serial.Open()
        [Console]::Write("$([char]27)[2J$([char]27)[H")
        # No banner line: it would sit on a picture row. The title says it instead (the firmware replaces it every second).
        [Console]::Write("$([char]27)]0;NES on $ComPort @ $BaudRate - WASD/arrows, J=A, K=B, Enter=Start, Space=Select, F5/F9 save/load, Ctrl+] exit$([char]7)")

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

            # Real key state, about 60 Hz, only while this console has focus
            $nowMs = $sw.ElapsedMilliseconds
            if ($nowMs - $lastPoll -ge 16) {
                $lastPoll = $nowMs
                $mask = 0
                $fg = [KeyState]::GetForegroundWindow()
                [uint32]$fgPid = 0
                [void][KeyState]::GetWindowThreadProcessId($fg, [ref]$fgPid)
                if ($fg -eq $conWnd -or $ancestors.Contains($fgPid)) {
                    foreach ($pk in $PadKeys) {
                        if (([KeyState]::GetAsyncKeyState($pk[0]) -band 0x8000) -ne 0) { $mask = $mask -bor $pk[1] }
                    }
                }
                if ($mask -ne $lastMask -or ($nowMs - $lastSend) -ge 100) {
                    $serial.Write([byte[]]@(0x1E, (0x40 -bor ($mask -band 15)), (0x50 -bor ($mask -shr 4))), 0, 3)
                    $lastMask = $mask; $lastSend = $nowMs
                }
            }

            while ([Console]::KeyAvailable) {
                $key = [Console]::ReadKey($true)
                # Ctrl+] (0x1D) exits cleanly
                if ([int]$key.KeyChar -eq 29) {
                    return
                }

                if ($key.KeyChar -ne [char]0 -and $GameChars.IndexOf($key.KeyChar) -ge 0) { continue }
                if ($key.KeyChar -eq [char]13) { continue }    # Enter = Start, from the key state
                if ($key.KeyChar -ne [char]0) {
                    $b = [byte]([int]$key.KeyChar -band 0xFF)
                    $serial.Write([byte[]]@($b), 0, 1)
                }
                else {
                    # F5 / F9: save / load state (arrows are in the key state)
                    $seq = switch ($key.Key) {
                        'F5' { [byte[]]@(0x1B, 0x5B, 0x31, 0x35, 0x7E) }
                        'F9' { [byte[]]@(0x1B, 0x5B, 0x32, 0x30, 0x7E) }
                        default { $null }
                    }
                    if ($null -ne $seq) { $serial.Write($seq, 0, $seq.Length) }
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
    $Port = Find-FtdiPort
    if ($Port) {
        if ($Baud -eq 0) { $Baud = 1000000 }
        Write-Host "FTDI port $Port @ $Baud (firmware: UART_BAUD in nes/link_config.h, J101 RXD/TXD jumpers removed)." -ForegroundColor Green
    }
    else {
        $Port = Find-MspUartPort
        if ($Port -and $Baud -eq 0) {
            $Baud = 115200
            Write-Warning "No FTDI port: using the LaunchPad's own port at 115200. The firmware's UART_BAUD (nes/link_config.h) must be 115200 too, and the J101 RXD/TXD jumpers fitted."
        }
    }
}
if ($Baud -eq 0) { $Baud = if ($Port -and (Find-FtdiPort) -eq $Port) { 1000000 } else { 115200 } }

if ([string]::IsNullOrWhiteSpace($Port)) {
    Write-Error "Could not find an FTDI port or 'MSP Application UART1'. Check USB connection and eZ-FET jumpers, or pass -Port COMx."
    exit 1
}

$puttyPath = Find-PuttyExe
if ($Mode -eq "auto") {
    # Inline gives exact held/simultaneous keys, but the octant picture needs Windows Terminal:
    # the classic console (conhost) can't draw characters outside the BMP. Without wt, use PuTTY.
    $haveWt = [bool](Get-Command wt -ErrorAction SilentlyContinue) -or [bool]$env:WT_SESSION
    $Mode = if ($haveWt -or -not $puttyPath) { "inline" } else { "putty" }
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
    # Windows Terminal (if installed) draws the octants with its own Cascadia; classic conhost often can't
    $wt = Get-Command wt -ErrorAction SilentlyContinue
    if ($wt -and -not $env:WT_SESSION) {
        Write-Host "Opening the inline terminal in Windows Terminal..." -ForegroundColor Green
        $ps = (Get-Process -Id $PID).Path
        Set-WtFragment
        $wtArgs = @("--size", "$TermCols,$TermRows", "new-tab", "-p", $(if ($Native) { "`"NES on MSP430 native`"" } else { "`"NES on MSP430`"" }), "`"$ps`"", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-Baud", $Baud, "-Mode", "inline", "-Port", $Port)
        if ($Native) { $wtArgs += "-Native" }
        Start-Process -FilePath $wt.Source -ArgumentList $wtArgs
    }
    else {
        Start-InlineTerminal -ComPort $Port -BaudRate $Baud
    }
}
