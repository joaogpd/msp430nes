# msp430nes

An NES emulator that runs on a **TI MSP430FR5994 LaunchPad**: a 16 MHz, 16-bit microcontroller with 8 KB of SRAM and 256 KB of FRAM.

The board does everything: 6502 CPU, picture processing, rendering and input. It sends the picture over the LaunchPad's UART to a terminal (PuTTY) as coloured ANSI half-block characters (64×60 pixels, xterm 256-colour palette, nearest-colour map of the NES palette; `ANSI_256=0` in `render_ansi.c` goes back to 16) and reads the keyboard back over the same UART. No PC-side software is needed beyond a terminal.

> **No game data is included.** You need a ROM you have dumped yourself (see [ROM](#rom)).

## Status

Work in progress. Mapper 0 (NROM) games only; tested with one game so far.

| | |
|---|---|
| CPU | hand-written MSP430X assembly core (`nes/cpu6502_asm.asm`, about 30 MSP430 cycles per 6502 instruction) with the 6502 registers kept in MSP430 registers; a few rare opcodes fall back to the C core (`nes/cpu6502.c`), which can also be selected as a whole with `CPU_ASM 0` in `nes/cpu_config.h`; unofficial opcodes are NOPs of the right length |
| Picture | incremental (only changed rows are redrawn): background with scroll (in 4-pixel steps) and a status-bar split at sprite 0, sprites (8×8 and 8×16, flips, priority) at 2-pixel resolution. Each terminal cell is a Unicode octant (2×4 dots of 2×2 NES pixels, the two most frequent colours of the cell; the other dots snap to the nearer), 256-colour palette. `DISPLAY_OCTANTS 0` in `nes/display.h` goes back to half blocks (64×60, Braille status bar). Glyph table: `tools/gen_octants.py` -> `nes/octants.h` |
| Native mode | `DISPLAY_NATIVE` (nes/display.h): the full NES picture, 256×240 pixels in 128×60 terminal cells (one pixel per octant sub-block, 2 colours per 2×4-pixel cell, background scroll in 2-pixel steps, sprites at pixel resolution). **Ctrl+N** switches between it and the 128×120 picture at run time (full repaint); `DISPLAY_NATIVE_DEFAULT` picks the mode at boot. Needs a 128×62 terminal with a small font: `play.bat native`. Measured: 74–79% speed, 22 pictures/s (128×120: 91–100%), so it is opt-in; see [ROADMAP.md](ROADMAP.md) (Phase 7). |
| Output | only changed cells are sent; rows are shifted with Delete/Insert Character when the playfield scrolls |
| Input | keyboard over UART with hold timing and toggle keys; LaunchPad buttons S1 = Start, S2 = A |
| Sound | not yet (planned, see [ROADMAP.md](ROADMAP.md)) |
| Speed | 94–100% of real speed while running right in 1-1 (a few seconds at 85% at the level start), 28–36 pictures per second over the 1 Mbaud FTDI link (adaptive picture rate: a picture is taken when it fits in the time left before the next frame, at least every 2nd frame); 100% on the title screen |

Measured numbers, the architecture and the plan are in [ROADMAP.md](ROADMAP.md).

## Hardware

- MSP-EXP430FR5994 LaunchPad, connected by USB. The on-board debugger provides flashing (and, at 115200, the "MSP Application UART1" COM port).
- **For 1 Mbaud (default):** an FTDI USB-serial module (FT232R, 3.3 V, e.g. SparkFun FTDI Basic): its TXO to P2.1/UCA0RXD, its RXI to P2.0/UCA0TXD, common GND, at J101 with the RXD and TXD jumpers **removed** (the on-board COM port is then silent). Set the FTDI latency timer to 1 ms (Device Manager, the COM port, Port Settings, Advanced). To use the on-board port instead, fit the jumpers and set `UART_BAUD` to 115200 in `nes/link_config.h`.
- That's all. A real NES controller isn't supported yet.

## Software

- Code Composer Studio 12.5 with the TI MSP430 compiler 21.6.1 (default install: `C:\ti\ccs1250`).
- Python 3, to convert the ROM.
- PuTTY (recommended), or the built-in PowerShell terminal in `tools/launch_terminal.ps1`.
- Optional: gcc (e.g. MSYS2) for the PC test harness.

## ROM

The emulator compiles the game into the firmware as `nes/rom_data.h`, which is gitignored. Generate it from your own iNES dump of a Mapper 0 (NROM) cartridge:

```powershell
python tools/nes2h.py path\to\your_game.nes nes/rom_data.h
```

The script rejects other mappers. `tools/roms/*.nes` is gitignored if you want to keep the dump next to the project.

## Build

**In CCS:** import the folder as a CCS project and build the **Debug** configuration.

**From the command line:**

```powershell
cd Debug
C:\ti\ccs1250\ccs\utils\bin\gmake.exe all
```

The generated makefile doesn't track header-only modules such as `nes/input.h`. After editing one, touch the `.c` file that includes it (e.g. `main.c`), or the build stays stale.

## Flash

From CCS (Debug or Run → Load), or from the command line in the project root:

```powershell
C:\ti\ccs1250\ccs\ccs_base\DebugServer\bin\DSLite.exe load -c targetConfigs/MSP430FR5994.ccxml -f Debug/nes.out
```

Use `load`, which leaves the board running. DSLite's `flash` operation leaves the MSP430 halted, so nothing comes out of the UART until you power-cycle. Close any CCS debug session first, since it holds the debug probe.

## Play

```powershell
.\play.bat
```

`play.bat` prefers the FTDI port (VID 0403) at 1000000 baud, else the LaunchPad's own COM port at 115200 (with a warning: the firmware's `UART_BAUD` must match). `tools/capture.py` picks the same way (`--port`, `--baud` override). **If Windows Terminal (`wt`) is installed**, it opens the **inline terminal** (PowerShell, `tools/launch_terminal.ps1`) in Windows Terminal; **otherwise it opens PuTTY**, because the classic Windows console can't draw the octant characters the picture uses. Force either with `play.bat inline` or `play.bat putty`. Add `native` (`play.bat native`, or `launch_terminal.ps1 -Native`) for the native 256×240 picture: a 128×62 window and a 7-point font (the Windows Terminal profile "NES on MSP430 native", PuTTY `FontHeight` 7); tune `$FontHeight` / `$NativeFontSize` in `tools/launch_terminal.ps1` to your screen. In Windows Terminal, select the "Cascadia Mono PL" font in the profile if the picture shows boxes. The inline terminal reads the real keyboard state about 60 times a second (only while its window has focus) and sends it to the board as pad packets, so held and simultaneous keys (run + jump, Right + A) are exact and need no auto-repeat tuning. In Windows Terminal it opens a window of exactly 64×32 cells using the profile "NES on MSP430" (written to a Windows Terminal settings fragment under `%LOCALAPPDATA%\Microsoft\Windows Terminal\Fragments\msp430nes`: no scrollback, no padding); there is no banner line, the title shows the key help. The encoder never relies on autowrap and never leaves cells past column 64, so a wider terminal only shows a blank margin (the firmware sets left/right margins 1-64, `ESC[?69h ESC[1;64s`, so scrolling stays inside the picture where the terminal supports them; where it does not, scrolled rows can leave a coloured stripe at the far right edge). PuTTY is still available and works as before (the firmware infers held keys from auto-repeat, see below):

```powershell
.\play.bat putty
```

The picture uses Unicode octants (U+1CD00..), so the terminal needs the **Cascadia Mono PL** font (Cascadia Code 2407 or newer): in Windows Terminal set it in the profile (Settings > Profiles > Appearance > Font face; a recent Windows Terminal bundles it, else install Cascadia Code per user), in classic conhost it usually isn't selectable. The PuTTY session uses that font too. With another font, set `DISPLAY_OCTANTS 0` in `nes/display.h` (half blocks). Options:

```powershell
.\play.bat inline 115200   # force a baud (the port is still auto-picked)
```

`make_shortcut.bat` creates a desktop shortcut for the same command.

**With PuTTY,** set Windows' keyboard repeat delay to its shortest and repeat rate to its fastest (Control Panel → Keyboard). A terminal only sends key presses, never releases, so the firmware infers held keys from auto-repeat. (The inline terminal does not have this limit: it sends pad packets `0x1E, 0x40|low nibble, 0x50|high nibble` of the NES button mask on every change and about every 100 ms; while one is less than 250 ms old, the firmware uses it as the buttons and ignores the key heuristics, and when packets stop it falls back to them. `capture.py` can send them: `pad:R+A:2` holds Right and A for 2 s.)

| Key | NES |
|---|---|
| W A S D / arrow keys | D-pad |
| J | A |
| K | B |
| Enter | Start |
| Space | Select |
| L | run lock (toggles B held) |
| Q / E | latch Left / Right held |
| X | release the latch |
| Ctrl+L | repaint the whole screen |
| Ctrl+N | switch the picture between 128×120 and native 256×240 (full repaint; the window keeps its size, so start with `play.bat native` for the native size) |
| Ctrl+R | reset the console (like power-cycling the NES); also: hold both LaunchPad buttons S1 + S2 for about 1 s |
| F5 (or Ctrl+T) | save state |
| F9 (or Ctrl+Y) | load state |

Opposite directions release each other. Windows only auto-repeats the last key pressed, so use the latches (Q/E) and run lock (L) when you need a direction or B held while pressing another key. The hold timings are `KBD_*` constants in `nes/input.h`.

### Window-title stats

About once a second, the firmware sets the PuTTY window title to:

```
NES <fps> <speed%> <bytes>B/f <cycles>cyc/op <idle>%idle <pictures>p/s <render>+<present>ms e<emu> o<other>
```

These are emulated frames per second, the speed as a percentage of a real NES's 60 fps, UART bytes per drawn picture, MSP430 cycles per 6502 instruction, the share of emulated cycles skipped as idle loops, pictures per second, and the time to draw and to encode one picture. `e` is the emulation time per frame and `o` the rest of the loop (mostly the pacing wait), both in tenths of a millisecond.

## Capturing output

`tools/capture.py` reads the board's terminal output without anyone watching the screen. It prints the title stats and decodes the picture into `capture/screen.png` (gitignored). It needs Python 3 and pyserial (`pip install pyserial`).

**While someone plays:** `play.bat` makes PuTTY (or the inline terminal) log its raw output to `capture/terminal.log`, overwritten on each start. Decode the latest state with:

```powershell
python tools/capture.py log
```

**Unattended, with PuTTY closed:** open the port directly, ask the board for a full repaint (Ctrl+L), play a key script and capture:

```powershell
python tools/capture.py live --reset --seconds 12 --keys "wait:3,tap:enter,wait:3,hold:d:5"
```

`--reset` reloads `Debug/nes.out` with DSLite first, so the script starts from power-on. Without it, a scripted Enter on a game that's already running pauses it. Script steps are `wait:S`, `tap:K` and `hold:K:S` (sends K every 30 ms). Keys are single characters or `enter`, `space`, `up`, `down`, `left`, `right` and `ctrl-l`.

## PC test harness

`tools/host_test/` builds the emulator core with gcc and runs it on the PC (needs `nes/rom_data.h`):

- `run.sh [frames]` compares per-frame hashes of the framebuffer, RAM and nametables between CPU core variants.
- `ansi.sh` decodes the terminal output back into a cell grid and checks it against the framebuffer on every frame, in a 64-column and a 100-column terminal (nothing may be left past column 64).
- `input_test.c` checks the keyboard hold and release timing.
- Save states: `gcc -O2 -w -DNEW -Istub -I../.. -I. harness.c ppu_host.c -o h_SS.exe`, then `SAVE_AT=300 LOAD_AT=500 ./h_SS.exe 700` saves after frame 300, loads after frame 500 and replays; compare the per-frame lines of both passes (picture hash with the ring offset undone, RAM hash and a hash of all saved state): they must be identical. `CORRUPT=1` flips a payload byte (the load must be refused).

## Save states

F5 saves the whole machine to a slot in FRAM, F9 restores it (the window title shows SAVED, LOADED, NO STATE or OTHER ROM for a few seconds; the picture is untouched except that a load repaints the terminal). The slot is a single one at 0x42800 in upper FRAM, so it survives power-off. It holds the 6502 registers and PC, the 2 KB RAM, the controller shift state, and the PPU's nametables, OAM, palette and registers; the renderer's caches are not saved and are rebuilt on load. Copying goes straight between the live variables and FRAM (`nes/savestate.h`, no RAM buffer); the header carries a magic, a version, a CRC of the ROM and a CRC of the payload, and its valid flag is written last, so a power cut during a save leaves no state rather than a corrupt one. A load with no valid state, or one saved from another ROM, does nothing. The slot is outside the load image, but DSLite's `load` (what `capture.py --reset` uses) wipes it, so a firmware reflash clears the saved state. PuTTY sends F5 and F9 as `ESC [ 1 5 ~` and `ESC [ 2 0 ~` in its default keyboard mode.

## Understanding the code

[docs/CODE_GUIDE.md](docs/CODE_GUIDE.md) explains how the emulator works, section by section (frame loop, CPU core, bus, PPU, renderer, terminal encoder, input, save states, memory layout), with a suggested reading order, links to the code and external references.

## Layout

```
main.c                  frame loop, stats, pacing, input polling
nes/cpu6502.c/.h        6502 core: state, C handlers (fallback / reference), run loop
nes/cpu6502_asm.asm     6502 core in MSP430X assembly (generated by tools/gen_cpu_asm.py)
nes/cpu_config.h        CPU_ASM (assembly or C core), CPU_SELFTEST (board self-test build)
nes/bus.c/.h            memory map, controller
nes/ppu.c/.h            picture-chip state and renderer
nes/render_ansi.c       ANSI terminal output (display.h interface)
nes/ppu_nat.inc, render_nat.inc, native.h   native 256x240 mode: renderer, encoder, FRAM buffers
nes/input.h             input sources and keyboard hold logic
nes/savestate.h         save state slot in FRAM (F5 / F9)
drivers/                MSP430 peripheral drivers and LaunchPad board support
tools/nes2h.py          ROM → nes/rom_data.h
tools/launch_terminal.ps1, play.bat, make_shortcut.bat   terminal launcher
tools/capture.py        reads stats and the picture from the UART or the terminal log
tools/host_test/        PC test harness
tools/gen_cpu_asm.py    generates the assembly CPU core
tools/cpu_verify.py     checks the board's CPU_SELFTEST output against the PC harness
lnk_msp430fr5994.cmd    linker script
ROADMAP.md              plan, measurements, architecture
docs/CODE_GUIDE.md      how the code works and what to read
```
