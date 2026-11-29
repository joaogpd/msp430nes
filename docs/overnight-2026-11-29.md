# Overnight report: 28–29 November 2026

## Summary

SMB now runs at **63–80% of real speed while walking and 100% while standing**, at **17–24 pictures per second**, and the **status bar is readable**. When the night started, walking ran at 62–67% speed at 12–13 pictures per second, and the status bar was unreadable blobs.

Everything is committed and pushed to `main` on [joaogpd/msp430nes](https://github.com/joaogpd/msp430nes), and the board has the latest firmware.

**Before you play:** start the terminal with `play.bat`. It now sets PuTTY's font to Cascadia Mono, because the new status bar uses Braille characters that PuTTY's default Courier New doesn't have. That's the one thing nobody could check overnight, since it needs eyes on your screen. If the status bar shows boxes, see [Known issues](#known-issues).

## How the project developed

| Step | Speed (SMB, walking) | Pictures/s | Cycles per 6502 instruction | What changed |
|---|---|---|---|---|
| Start (28 Nov) | 5% | ~1.6 | 378 | Initial port; background didn't scroll; input lasted one frame per key |
| Phases 0–1 | 5% | ~1.6 | 378 | Title-bar stats, scroll and status-bar split, sprite priority and 8×16 |
| Phase 3 (C) + 2 | 19% | ~6 | 60 | Opcode table instead of a compare tree, inline memory fast paths, idle-loop skipping; frames dropped instead of stalling on the UART |
| Phase 4a | 69%* | low | 65 | Tile colours precomputed at boot instead of every frame |
| Phase 5 | — | — | — | Keyboard input: hold timing, run lock (L), direction latch (Q/E/X), arrow keys |
| Phase 4b | 41% | 12 | 62 | Cheaper ANSI encoding (row shifts on scroll, 1-byte cells): 4× fewer bytes, but it exposed the renderer's cost |
| Cap at 5 | 62% | 7 | 61 | Stopgap: fewer pictures |
| Phase 4c | 61–78% | 12–15 | 61 | Incremental renderer: only changed rows are redrawn; drawing fell from 40–49 ms to 6–8 ms per picture |
| `capture.py` | | | | Claude can measure and see the picture without you (live over the UART, or from PuTTY's log) |
| **Overnight** | **63–80%** | **17–24** | **51** | See below |

\* Measured while the UART was dropping most pictures, so the speed was high but few pictures reached the screen.

## What happened overnight

All the work was done by side sessions, mostly on Sonnet, each building, flashing, and measuring on the board with `tools/capture.py` and checking against the PC test harness before committing.

1. **Faster encoder** (`913758c`): one 16-bit word per cell for the previous-frame state, so each cell needs a single compare, and half the FRAM copying on scroll. Encoding went from 16–19 ms to 12–15 ms per picture.
2. **Faster CPU** (`585eb44`, `d8c1e11`, `93e666c`): 61 → 51 cycles per 6502 instruction.
   - **Threaded dispatch:** each instruction jumps straight to the next one's handler, with no call and return per instruction.
   - **Hand-written fetch-and-jump:** inlined into the 15 hottest handlers.
   - **Cheaper taken branches.**
   - **Two MSP430 registers reserved** (R4 and R5) for the cycle and instruction counters.
3. **Picture rate back to every 2nd frame** (`36d41b4`): with the faster CPU and encoder, this gives 17–24 pictures per second at about the same speed as every 3rd frame. The measured trade-off is in `ROADMAP.md`.
4. **Readable status bar** (`e52f0f0`, `9559f95`): the rows above the status-bar split are drawn as Braille characters (2×4 dots per cell, each dot 2×2 NES pixels). The capture shows "MARIO 000000 ×00 WORLD 1-1 TIME". The `HUD_BRAILLE` switch in `nes/display.h` goes back to half blocks. The launcher now sets PuTTY's font to Cascadia Mono.
5. **Unattended testing** (`28a6574`): `capture.py live --reset` reloads the firmware first. Without it, a scripted Enter on a game that's already running pauses it.
6. **Soak test:** 45 seconds of scripted play, with a run-right latch and periodic jumps, through several deaths and respawns. No hangs or glitches; 62–80% speed in motion, 100% when standing, 17–24 pictures per second.

Latest numbers: walking right 63–80% (38–48 fps); standing 100%; render 4–7 ms plus encode 8–16 ms per picture; 51 cycles per instruction.

## Known issues

- **Braille font is unverified in PuTTY.** If the status bar shows boxes or "?":
  - If you have a PuTTY session open from before, close it and run `play.bat` again, so it re-applies the session font.
  - If Cascadia Mono is missing, install Windows Terminal (it ships the font) or pick another font with Braille glyphs, such as Segoe UI Symbol, which is less pretty.
  - As a last resort, set `HUD_BRAILLE 0` in `nes/display.h` and rebuild.
- **Title-screen smudges you saw earlier** weren't reproduced in four captured transitions. The encoder is exact on the PC test. If you see them again, `python tools/capture.py log` while PuTTY is open will capture the evidence.
- **The fast-RAM area is full:** 6 bytes of LEA RAM left, and about 270 bytes of RAM. The hot CPU code now runs from fast RAM. Sound buffers will have to live in FRAM.
- **Build note:** the CPU work added `--global_register=r4/r5` to `.cproject` and patched the generated `Debug/*.mk` by hand. If you build in the CCS GUI, let it regenerate the makefiles from `.cproject`; the option is there.
- **CPU pitfalls** for anyone editing `nes/cpu6502.c` are listed in `ROADMAP.md` Phase 3:
  - A handler must not keep `pc` live across a call; check `dis430` for `CALLA #next`.
  - Keep the boot copy of fast-RAM code small, or the watchdog resets the board before `main`.

## Usage

The night used about 31% of a 5-hour window (13% → 44%) and about 4 points of the weekly limit (39% → 43%). The fallback scheduled tasks weren't needed. The 8:00 report task will see this file and do nothing.

## Morning: graphics fidelity

You looked at the picture and found it very bad, so the morning went into fidelity, while keeping speed.

| Step | Commit | Speed walking | Pictures/s | Picture |
|---|---|---|---|---|
| Start of morning | `9559f95` | 63–80% | 17–24 | 64×60, 16 colours, blobby sprites |
| 256 colours | `24135a0` | 55–63% | 12–20 | Real NES colours (brown ground, NES-blue sky) |
| Sprite table | `936993d` | similar | similar | Sprites keep their outline |
| Octants | `bc633b6` | 42–55% | 11–16 | **128×120**: each cell is 2×4 solid sub-blocks, 2 colours per cell; bricks, clouds, Mario and enemies readable |
| Octant speed-up | `4ec82e7` | **73–93%** | **11–28** | Same picture |


- **Font:** octants need **Cascadia Mono PL** (Cascadia Code 2407.24). It's installed for your user, and `play.bat` selects it. With another font, set `DISPLAY_OCTANTS 0` in `nes/display.h` for half blocks.
- **Glyph table:** `tools/gen_octants.py` builds it from Unicode 16 data. 4 single-dot patterns have no glyph and snap to the nearest 2-dot pattern.
- **Where the speed came back from:** the renderer now only recomputes cells that changed:
  - sprite cells, old and new positions,
  - cells showing tiles the game rewrote,
  - tiles using a palette entry that changed.
  
  Horizontal scroll moves no data: each row is a ring buffer, and only the newly exposed column is drawn and sent.
- **Verified:** the host check (the decoded terminal grid equals the framebuffer) has 0 mismatches. On the board, I confirmed 74–93% speed at 11–28 pictures per second while moving right.

## Suggested next steps

1. **Play it** and check the status bar and the feel at the new speed. Tell me what's off.
2. **Sound** (Phase 6.5 in `ROADMAP.md`): needs a small amp board (PAM8302-style), a speaker, a 1 kΩ resistor and a 10–22 nF capacitor. The CPU has room for it now.
3. **FTDI at 1 Mbaud** (Phase 6): optional now. It would allow 256 accurate colours.
4. **LCD** (Phase 7): needs a 320×240 ILI9341 or ST7789 SPI panel and 8 buttons.
5. **More speed:** the remaining CPU cost is spread thinly (no opcode above 7%), so further gains need a full assembly core, which is big and risky. Encoding (8–16 ms per picture) is the other lever.

## Afternoon: assembly core

The 6502 core now runs in hand-written MSP430X assembly (`nes/cpu6502_asm.asm`, generated by `tools/gen_cpu_asm.py`). It is the default; `CPU_ASM 0` in `nes/cpu_config.h` brings back the C core.

| | C core (before) | Assembly core (after) |
|---|---|---|
| MCLK cycles per 6502 instruction, fixed scripted run (1500 frames) | 52 | 31 |
| Same, in the title stats while walking right in 1-1 | 51 | 30–31 |
| Speed while walking right in 1-1 | 73–81% | 82–96% |
| Title screen | 81% | 100% |

- **How:** while 6502 code runs, its registers live in MSP430 registers instead of memory, and each instruction is fetched and dispatched in 7 MSP430 instructions. All the common opcodes are in assembly. The five rare ones (BRK, PHP, PLP, RTI, JMP indirect) and the unofficial opcodes still use the C code through a bridge.
- **Verified on the board:** a self-test build runs every opcode on 16 random machine states with both the C and the assembly version: 4096 cases, 0 differences. It then plays 1500 frames of SMB with scripted input. The RAM and CPU/PPU state match the PC reference on every frame. Save states (F5/F9) work.
- **Not reached:** the 20–25 cycle target. The CPU is no longer what holds the game below 100% while scrolling. Drawing and encoding the picture (up to about 20 ms) and the UART are. `ROADMAP.md` (Phase 3, "Assembly core, stage 2") lists the next CPU steps.
- **Also fixed:** `tools/host_test/run.sh` had stopped linking after the save-state work, and the harness printed the frame number in its `ram=` column.

## Evening: speed + native resolution

Two side sessions, one after the other on the board.

| | Before (ff11aa3) | After |
|---|---|---|
| Walking right in 1-1, 128x120 (default) | 75-97% speed, 45-57 pictures/s | 94-100% speed, 28-36 pictures/s (dips to ~85% at level start) |
| Native 256x240 (opt-in, Ctrl+N) | n/a | standing 100% at 30 pictures/s; running right 34-54% speed at 10-20 pictures/s |

- **Speed (f692e9c, `main.c` only):** the cause was pacing, not the CPU. A late frame reset the deadline, so time saved by frames without a picture was burnt in the busy wait. Late frames now keep their deadline (up to 3 frames of debt), and a picture is taken only when it fits the slack or after at most 2 frames. Emulation is 5.9-7.5 ms per frame; a picture costs 10-17 ms.
- **Native mode (c35329f, dc6102d):** 128x60 octant cells, 1 NES pixel per sub-block, 2-px scroll steps, margins 1-128. Boot default stays 128x120; Ctrl+N switches and `play.bat native` sizes the window. Bytes per picture: 538 average and 1450 scrolling (128x120: 204 and 577). Host checks: 0 mismatches over 3000 frames in both modes.
- **Native fix (85b8ea2):** the first native build was garbled on the board (the 74-79% figures came from it). Pointer arithmetic is 16 bits wide in this data model, so `NAT_MEM + 0x12C00UL` wrapped and the native arrays aliased the framebuffer. Fixed with address constants (`NAT_AT`). Native now draws correctly.
- **Why native is slow while scrolling:** every row shifts, so a picture is 0.9-1.2 KB and 40-50 ms of encode (the 3+ colour path in `cell_reduce_n` is the hot spot). Speeding that up is the next step.
- **Cost:** FRAM2 has only ~2 KB spare for code; new constant strings must go to `.const_hi`.

