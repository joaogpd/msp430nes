# Code guide

This guide explains how the emulator works, from the frame loop down to the bytes that reach the terminal, and tells you which code to read, in which order. It assumes you know C and roughly what a CPU and a framebuffer are; it does not assume you know the NES or the MSP430.

Line numbers are links to the file (they work on GitHub and in most editors). They were correct when this guide was last updated (see the bottom); if code has moved, search for the function name instead.

> **Keeping this guide current:** any change to the architecture, a key data structure, the memory layout or a file's role should update this guide in the same commit. See [Maintaining this guide](#maintaining-this-guide).

## Contents

1. [The big picture](#1-the-big-picture)
2. [The constraints that shape everything](#2-the-constraints-that-shape-everything)
3. [Suggested reading order](#3-suggested-reading-order)
4. [The frame loop: `main.c`](#4-the-frame-loop-mainc)
5. [The CPU: `nes/cpu6502.c`](#5-the-cpu-nescpu6502c)
6. [The bus: `nes/bus.c`, `nes/bus.h`](#6-the-bus-nesbusc-nesbush)
7. [The picture chip (PPU) state: `nes/ppu.c`](#7-the-picture-chip-ppu-state-nesppuc)
8. [The renderer: `nes/ppu_oct.inc`](#8-the-renderer-nesppu_octinc)
9. [The terminal encoder: `nes/render_ansi.c`, `nes/render_oct.inc`](#9-the-terminal-encoder-nesrender_ansic-nesrender_octinc), including the native 256x240 mode (9.5)
10. [Input: `nes/input.h` and the launcher](#10-input-nesinputh-and-the-launcher)
11. [Save states: `nes/savestate.h`](#11-save-states-nessavestateh)
12. [Where everything lives in memory](#12-where-everything-lives-in-memory)
13. [Tools and tests](#13-tools-and-tests)
14. [Approximations, limits and pitfalls](#14-approximations-limits-and-pitfalls)
15. [Glossary](#15-glossary)
16. [External sources](#16-external-sources)
17. [Maintaining this guide](#maintaining-this-guide)

---

## 1. The big picture

A real NES has two main chips: the **CPU** (a 6502 variant called the 2A03), which runs the game's code, and the **PPU** (picture processing unit), which turns tile and sprite data into a 256×240 picture. The game talks to the PPU only by writing a handful of registers at addresses `$2000`–`$2007`.

This emulator runs the CPU instruction by instruction on the MSP430, keeps the PPU's *state* (its registers and memory), and, up to about 30 times a second, turns that state into a picture and sends it as text to a terminal:

```
                    ┌──────────── MSP430FR5994 ────────────────────────────────────┐
 keyboard ──UART──► │ input.h ──► bus.c (controller)                               │
                    │                 ▲                                            │
                    │ main.c frame loop                                            │
                    │   │ runs ──► cpu6502.c ──reads/writes──► bus.c ──► ppu.c     │
                    │   │                                    (RAM, ROM)   (state)  │
                    │   │ every 2nd frame:                                 │       │
                    │   └─► ppu_oct.inc renders state ──► 128×120 framebuffer      │
                    │                                            │                 │
                    │       render_oct.inc diffs + encodes ◄─────┘                 │
                    └──────────────────────────────│───────────────────────────────┘
                                                   ▼  ANSI text, 1 Mbaud
                                        terminal (PuTTY / Windows Terminal)
```

Three ideas carry most of the design:

1. **Do as little work as possible per frame.** The CPU skips the game's idle loops; the renderer redraws only what changed; the encoder sends only cells that differ from what the terminal already shows.
2. **Precompute at boot whatever is fixed.** The game's tile graphics (CHR ROM) never change, so their downsampled form is computed once and stored.
3. **Never let the slow link stall the game.** If the UART is still busy, the picture for that frame is simply skipped.

## 2. The constraints that shape everything

| Resource | Amount | Consequence |
|---|---|---|
| CPU clock | 16 MHz | A real NES CPU runs about 1.79 M cycles/s, so full speed allows about 9 MSP430 cycles per 6502 cycle, or about 28 per 6502 instruction, with nothing left over for graphics. The emulator needs about 51 per instruction; it reaches 75–95% speed only because it skips the game's idle loops and keeps graphics cheap. |
| SRAM | 8 KB (4 KB RAM + 4 KB LEA RAM) | The NES's own 2 KB RAM alone takes a quarter. Almost everything else (nametables, framebuffer, tables, buffers) lives in FRAM. |
| FRAM | 256 KB, non-volatile, 1 wait state at 16 MHz | Fast enough to use as RAM, slower than SRAM. It keeps its contents without power, which makes save states easy. |
| UART | 1 Mbaud ≈ 100 KB/s (FTDI; 115200 on the on-board port) | At 20 pictures/s that is about 570 bytes per picture, so the output has to be heavily compressed (diffed). |

The measured state of play (speed, pictures per second, cycles per instruction) is recorded phase by phase in [`ROADMAP.md`](../ROADMAP.md); the README has the current headline numbers.

## 3. Suggested reading order

Read in this order; each step builds on the previous one. Times are rough.

1. **[`main.c` frame loop](../main.c#L176)** (15 min): how a frame is cut into CPU runs, when pictures are made, how pacing and stats work. Section 4.
2. **[`nes/cpu6502.h`](../nes/cpu6502.h), [`nes/cpu_config.h`](../nes/cpu_config.h) and the top of [`nes/cpu6502.c`](../nes/cpu6502.c#L1)** (lines 1–332, 45 min): the dispatch mechanism, the CPU state, lazy flags, the idle skip. Section 5. Then skim the handler table at [line 639](../nes/cpu6502.c#L639) and [`cpu6502_run`](../nes/cpu6502.c#L733).
3. **[`nes/bus.h`](../nes/bus.h) and [`nes/bus.c`](../nes/bus.c)** (10 min): the NES memory map. Section 6.
4. **[`nes/ppu.c` lines 1–365](../nes/ppu.c#L1)** (40 min): PPU registers, the loopy scroll registers, the sprite-0 trick, dirty tracking. Section 7. Read the NESdev "PPU scrolling" page alongside it.
5. **[`nes/ppu_oct.inc`](../nes/ppu_oct.inc#L1)** (45 min): the renderer. Section 8.
6. **[`nes/render_oct.inc`](../nes/render_oct.inc#L1) and the helpers in [`nes/render_ansi.c`](../nes/render_ansi.c#L27)** (40 min): the encoder. Section 9.
7. **[`nes/input.h`](../nes/input.h#L1), [`nes/savestate.h`](../nes/savestate.h#L1)** (20 min): input and save states. Sections 10–11.
8. **[`tools/capture.py`](../tools/capture.py#L72)** and **[`tools/host_test/`](../tools/host_test)** (20 min): how changes are tested. Section 13.

Skip on a first read: the `#if !DISPLAY_OCTANTS` / `HUD_BRAILLE` paths in `ppu.c` and `render_ansi.c` (the older half-block and Braille output, kept as fallbacks), the `PPU_PROF` profiling blocks, and `drivers/` (ordinary MSP430 peripheral drivers).

---

## 4. The frame loop: `main.c`

**Read:** [`main()`](../main.c#L176), [`stats_report()`](../main.c#L102), [`on_uart_rx()`](../main.c#L47).

### Slicing a frame

The NES draws 60 frames a second. Each frame is about 29,780 CPU cycles: about 27,500 while the picture is drawn and about 2,270 of *vertical blank* (vblank), during which games update the PPU. The emulator has no per-scanline PPU, so it approximates a frame as three CPU runs ([lines 249–264](../main.c#L249)):

1. **Top of frame, 3,500 cycles.** `ppu_exit_vblank()` clears the vblank flag, then the CPU runs. SMB spends this time waiting for the *sprite-0 hit* (see below).
2. **`ppu_set_sprite0_hit()`, then the rest of the visible frame.** SMB draws its status bar at the top, waits for sprite 0 to be hit at the bottom of the status bar, then changes the scroll for the playfield. Setting the hit flag at a fixed point (`SPRITE0_CYCLES`, [line 29](../main.c#L29)) imitates this without emulating scanlines. It is tuned for SMB; other games need a real sprite-0 test (section 14).
3. **Vblank, 2,273 cycles.** `ppu_enter_vblank()` sets the vblank flag; if the game enabled it, the CPU takes an NMI (the vblank interrupt), where SMB does nearly all of its work.

`cpu6502_run(budget)` returns the cycles actually used. If the CPU is found idling, it returns the whole budget at once (section 5.5).

### Pictures

After each frame, a picture is made only if two conditions hold ([lines 272–292](../main.c#L272)):

- the picture is wanted: `MAX_RENDER_GAP` (2) frames have passed since the last one, or at least `MIN_RENDER_GAP` (1) have and the time left before the next frame boundary exceeds 1.25x the smoothed cost of a picture (`pic_est`, render + encode), i.e. the emulation is ahead of real time; and
- the UART has finished sending the previous picture (`display_ready()`).

If the UART is still busy, this frame's picture is skipped, along with its rendering cost. That is the main defence against the slow link: the game keeps its speed and the picture rate drops instead.

A picture is two calls: `ppu_render_frame(s_fb)` turns PPU state into the framebuffer (section 8), and `display_present(s_fb, &hint)` turns the framebuffer into terminal bytes (section 9). The `hint` tells the encoder what the renderer changed, so it can skip unchanged rows.

### Pacing and stats

- **60 Hz pacing** ([lines 294–306](../main.c#L294)): if a frame finishes early, the loop waits for the next 1/60 s boundary; if it is late, the deadline is kept, so the shorter frames after a picture frame catch up (up to `MAX_CATCHUP_FRAMES` (3) frames of debt, then the schedule restarts). The old restart-on-any-lateness rule threw away the time saved by non-picture frames and cost about 15% of the speed.
- **Stats** ([`stats_report`](../main.c#L102)): about once a second, the window title is set with an OSC escape sequence (`ESC ] 0 ; text BEL`). It shows fps, % of real speed, bytes per picture, MSP430 cycles per 6502 instruction, % of time skipped as idle, pictures per second, render + encode time, `e` (emulation ms per frame x10) and `o` (rest of the loop, mostly the pacing wait, ms x10).
- **Control keys** ([`on_uart_rx`](../main.c#L47), runs in the UART interrupt): Ctrl+L repaint, Ctrl+N picture mode (128x120 / native 256x240, section 9.5), Ctrl+R reset, Ctrl+T/Ctrl+Y save/load. They only set flags; the loop acts on them at a frame boundary ([lines 208–234](../main.c#L208)), where the machine is in a consistent state.

### Boot details worth knowing

- [`_system_pre_init`](../main.c#L21) stops the watchdog *before* the C runtime copies the hot CPU code into LEA RAM. Without it, the copy (several KB) outlasts the watchdog's 32 ms and the board resets forever.
- The 8 KB UART transmit ring and the framebuffer are declared `#pragma PERSISTENT`, which puts them in FRAM ([lines 37–42](../main.c#L37)). SRAM has no room.

---

## 5. The CPU: `nes/cpu6502.c`

**Read:** [lines 1–332](../nes/cpu6502.c#L1), then [`op_jmp` to `op_brk`](../nes/cpu6502.c#L583), the [handler table](../nes/cpu6502.c#L639), [`cpu6502_run`](../nes/cpu6502.c#L733).

This is the most optimised and the most unusual file. It went from 378 MSP430 cycles per 6502 instruction (a plain `switch`) to about 51 in C. Since then the hot path is a hand-written MSP430X assembly core, [`nes/cpu6502_asm.asm`](../nes/cpu6502_asm.asm), at about 30 (section 5.9). The switch [`CPU_ASM`](../nes/cpu_config.h) in `nes/cpu_config.h` picks the core: 1 (default) = assembly, 0 = the C threaded core described in 5.1–5.8. The C handlers stay in both builds: with `CPU_ASM 1` they run one instruction per call and serve the assembly core as a fallback and as the reference in its self-test. Sections 5.1–5.8 describe the C core; most of it (the PC as a pointer, lazy flags, idle skip, interrupts between runs) carries over to the assembly core unchanged.

### 5.1 Threaded dispatch

A classic interpreter loops: fetch an opcode, `switch` on it, execute, return to the loop. Each instruction then pays for a call, a return and (with this compiler) a binary tree of comparisons, because cl430 turned the 256-case `switch` into compare-and-branch steps instead of a jump table.

Here there is no loop. Each opcode has its own handler function, listed in the 256-entry table [`k_ops`](../nes/cpu6502.c#L639). Every handler ends with `return next(pc);`, and [`next()`](../nes/cpu6502.c#L96) fetches the next opcode, charges its cycles and *jumps* to its handler. Because the call is the last thing the handler does (a *tail call*), the compiler emits a plain branch (`BR`) instead of a call, so the stack never grows. Execution flows from handler to handler until the cycle budget runs out; then `next()` returns, and the whole chain unwinds back to [`cpu6502_run`](../nes/cpu6502.c#L733) in one step.

`next()` is written in inline assembly ([lines 101–110](../nes/cpu6502.c#L101)). Read it line by line; it is the heart of the emulator:

```
CMP.W  #1,R4          ; cycles left < 1?  -> end of run
JL     end
MOV.B  @R12+,R15      ; opcode = *pc++      (R12 holds pc)
MOV.B  k_cyc(R15),R14 ; base cycles of this opcode
SUB.W  R14,R4         ; charge them
INC.W  R5             ; count the instruction (stats)
RLAM.W #2,R15         ; opcode * 4 = offset into the table of 20-bit pointers
MOVX.A k_ops(R15),R15 ; handler address
BRA    R15            ; jump to it
```

The fifteen hottest handlers use [`nexti()`](../nes/cpu6502.c#L120), the same code inlined, which saves the branch into `next()`.

### 5.2 Two reserved registers

The cycles left in the current run live permanently in **R4**, and the instruction count in **R5**. They are reserved for the whole program with the compiler option `--global_register=r4/r5` (in `.cproject`), so no compiler-generated code touches them. Handlers charge extra cycles (page crossings, taken branches, OAM DMA) by decrementing R4 ([`CHARGE1`](../nes/cpu6502.c#L72)). The macros at [lines 56–75](../nes/cpu6502.c#L56) hide this and fall back to ordinary variables in the PC test build (`CPU6502_HOST_TEST`).

### 5.3 The PC is a pointer

The 6502's program counter is a 16-bit address. Translating it to a memory location on every fetch would be slow, so the core keeps `pc` as a **direct pointer** into the ROM image (or into RAM, for code that runs there), of type `pc_t` ([line 25](../nes/cpu6502.c#L30)). Fetching an operand is then a single `*pc++`.

When the real 16-bit address is needed (for a `JSR` return address, or an interrupt), it is recovered as `pointer − s_pcbase` ([`PC16`](../nes/cpu6502.c#L173)). [`set_pc()`](../nes/cpu6502.c#L250) goes the other way after every jump. The ROM image and the NES RAM are both 256-byte aligned (`DATA_ALIGN`), so the low byte of a pointer equals the low byte of the 6502 address. That makes the page-crossing check ([`PAGE_X`](../nes/cpu6502.c#L169)) a single XOR.

### 5.4 Lazy flags

The 6502 sets flags N (negative) and Z (zero) after almost every instruction, but games read them rarely, mostly in conditional branches. Instead of computing them each time, the core stores the last result in [`s_nz`](../nes/cpu6502.c#L143) and derives N and Z only when something asks ([`get_p()`](../nes/cpu6502.c#L231) for `PHP`/interrupts, and directly in the branch handlers). Carry and overflow are kept in their own bytes (`s_c`, `s_v`).

### 5.5 Idle skip

Most games spend much of each frame waiting: SMB's main loop is literally `JMP $8057` jumping to itself, and it polls `$2002` while waiting for the sprite-0 hit. Emulating those loops instruction by instruction wastes about 60% of the CPU time.

- **Jump to self:** [`op_jmp`](../nes/cpu6502.c#L584) notices a `JMP` to its own address and calls [`idle_skip()`](../nes/cpu6502.c#L261), which ends the run immediately and marks the remaining cycles as spent.
- **Polling loops:** a taken short backward branch ([`branch()`](../nes/cpu6502.c#L304)) checks, once per loop, whether the loop body only reads memory that can't change during the run (RAM, ROM, `$2002`) with [`loop_is_poll()`](../nes/cpu6502.c#L277). If so, it skips too. The result is cached in `s_poll_*` so the check runs once, not every iteration.

This is safe because such a loop can only exit when something outside the CPU changes (an NMI, the sprite-0 flag), and those only happen at run boundaries in `main.c`. The share of skipped time is the `%idle` figure in the window title.

### 5.6 Memory access from handlers, and the tail-call pitfall

RAM and ROM reads are inlined in the handlers (`RD`, `RDP`); only I/O addresses (`$2000`–`$7FFF`) call into the bus. There is one subtle trap, explained at [lines 188–198](../nes/cpu6502.c#L188):

> If a handler calls a function (the bus) while `pc` is still needed afterwards, cl430 saves `pc` in a callee-saved register. It must then restore that register after `next()` returns, so it can no longer tail-call `next()`; it emits a real call. The stack then grows by one frame per such instruction until the run ends, and eventually overflows.

The `RDP`/`WRP` macros avoid this by parking `pc` in a global around the slow call, and the rarely used read-modify-write handlers are moved out into separate non-inlined `_b` functions (for example [`op_jmpi_b`](../nes/cpu6502.c#L592)). **After changing a handler, check the disassembly** (`dis430 Debug/nes.out`): there must be no `CALLA #next`.

### 5.7 Hot code in fast RAM

Handlers marked `#pragma CODE_SECTION(..., ".TI.ramfunc")` are copied at boot from FRAM into LEA RAM, which has no wait states. The linker command file sets this up ([`lnk_msp430fr5994.cmd`, `.TI.ramfunc`](../lnk_msp430fr5994.cmd#L192)). LEA RAM is now almost full (a few bytes left), so moving more code there means moving something else out. The `HOT(f)` macro stands for that pragma: with `CPU_ASM 1` it is empty, so the C handlers stay in FRAM and LEA RAM holds the assembly core instead.

### 5.8 Interrupts and the run

[`cpu6502_nmi()`](../nes/cpu6502.c#L722) and [`enter_irq()`](../nes/cpu6502.c#L678) push the return address and flags, set the interrupt-disable flag, and jump through the vector at `$FFFA` (NMI) or `$FFFE` (IRQ). They are called by `main.c` between runs, never in the middle of one. [`cpu6502_run()`](../nes/cpu6502.c#L733) loads the budget into R4, starts the chain with `dispatch()`, saves `pc` when it returns, and accounts for idle-skipped cycles.

### 5.9 The assembly core: `nes/cpu6502_asm.asm`

**Read:** the docstring of [`tools/gen_cpu_asm.py`](../tools/gen_cpu_asm.py) (register map), then in the generated file `cpu6502_asm_run`, `cpu6502_asm_setpc`, `cpu6502_asm_poll`, `cpu6502_asm_bridge` and a few handlers (`cpu_opA5`, `cpu_opBD`, `cpu_opD0`).

The file is **generated**: edit [`tools/gen_cpu_asm.py`](../tools/gen_cpu_asm.py) and run `python tools/gen_cpu_asm.py`, never the `.asm`. The generator holds the opcode frequencies measured on the PC (`HIST` build of the harness), so it can put the hottest handlers in LEA RAM.

**State in registers.** The C core keeps the 6502 registers in global variables, so every instruction loads and stores them. The assembly core keeps them in MSP430 registers while a run lasts:

| Register | Holds |
|---|---|
| R4 | minus the cycles left; counts up, the run ends when it reaches 0 or more |
| R5 | instructions executed (same as the C core) |
| R6, R7, R8 | A, X, Y |
| R9 | the lazy N/Z value, same meaning as `s_nz` |
| R10 | the PC, a 20-bit pointer into the PRG image or `nes_ram` |
| R11 | carry in bit 0, overflow in bit 8 (a copy of the MSP430 status register after `ADC`/`SBC`, whose C and V flags match the 6502's) |
| R12 | the stack pointer S |
| R13 | `s_pcbase` |
| R14, R15 | scratch |

`cpu6502_asm_run` loads them from the C globals (`s_a`, `s_x`, ...) on entry and stores them back on exit, so between runs the globals hold the machine as before. That is why `cpu6502_state()` (save states), `cpu6502_nmi()` and the host test need no change.

**Dispatch.** Every handler ends with the same seven instructions: add its base cycles to R4, leave if R4 ≥ 0, fetch the opcode (`MOV.B @R10+,R15`), double it, count it, and jump through a table of 16-bit handler addresses (`MOV.W cpu6502_asm_tab(R15),PC`). Counting cycles upward lets a page crossing be charged without a branch: `CMP #0x100` sets the carry exactly when the index crossed a page, and `ADDC #0,R4` adds it.

**Where handlers live.** The table and the 58 most frequent handlers (about 96% of executed instructions) are in LEA RAM (`.TI.ramfunc`, 3.3 KB). The other handlers are in FRAM (`.text:cpu6502_asm_cold`); the table points at a 4-byte trampoline (`BRA #handler`) in LEA RAM for each, because table entries are 16-bit.

**What stays in C.** `BRK`, `PHP`, `PLP`, `RTI`, `JMP (ind)` and the unofficial opcodes go through `cpu6502_asm_bridge`: it stores the registers into the globals, charges the base cycles, calls the C handler from `k_ops`, and reloads. So does a read-modify-write instruction (`INC $2005`, `ASL abs` on ROM) whose address is not RAM: it rewinds the PC and lets the C handler run the whole instruction. Reads and writes of I/O registers call `nes_bus_read` and `cpu6502_io_write_stall` (which returns the OAM DMA stall to charge) through two small helpers that save R11–R13, the registers the C calling convention may change. R4 and R5 are safe because all C code is compiled with `--global_register=r4/r5`, and R6–R10 because C functions must preserve them.

**Idle skip** works as in the C core: `JMP` to itself, and taken short backward branches, which jump to `cpu6502_asm_poll`. That checks the `s_poll_*` cache inline and calls the C function `cpu6502_poll_miss` (which runs `loop_is_poll`) only when the loop changed.

**Pitfalls when editing the generator:**
- **Jump range.** MSP430 conditional jumps reach only about ±1 KB. The generator lays the code out itself, estimates instruction sizes, turns far jumps into `BRA`, and sends each "budget spent" exit to the nearest of several exit stubs (`cpu_x...: BRA #cpu6502_asm_exit`).
- **Silicon erratum CPU40.** A jump must not be followed directly by an instruction that writes the PC (or by data). The generator inserts a `NOP` there.
- **`.cdecls`.** The `.asm` reads `nes/cpu_config.h` and assembles to nothing when `CPU_ASM` is 0, so the C build loses no LEA RAM. Keep that header to plain `#define`s.

**Verification.** The PC harness cannot run MSP430 code, so the assembly core is checked on the board. Set `CPU_SELFTEST 1` in `nes/cpu_config.h`, build, then run `python tools/capture.py live --reset --seconds 90` and `python tools/cpu_verify.py`. The debug build first runs every opcode on 16 random machine states with both the C handler and the assembly core, and compares registers, flags, PC, cycles, idle state and all of RAM ("ST done cases 1000 bad 0000", in hex). Then it plays 1500 frames of SMB with the host test's scripted input and prints RAM and CPU+PPU state hashes, which `cpu_verify.py` compares with the PC harness frame by frame. It also prints the emulation cost in MCLK cycles per instruction for that fixed workload (C core 52, assembly core 31).

---

## 6. The bus: `nes/bus.c`, `nes/bus.h`

**Read:** [`nes/bus.h`](../nes/bus.h) (the inline fast path) and [`nes_bus_read`/`nes_bus_write`](../nes/bus.c#L42).

The NES CPU sees a 64 KB address space:

| Address | Contents | Emulator |
|---|---|---|
| `$0000–$07FF` | 2 KB RAM, mirrored up to `$1FFF` | `nes_ram`, in SRAM, 256-byte aligned |
| `$2000–$2007` | PPU registers, mirrored up to `$3FFF` | `ppu_cpu_read`/`ppu_cpu_write` |
| `$4014` | OAM DMA: copy 256 bytes of RAM to sprite memory | `ppu_oam_dma`, plus 513 stall cycles |
| `$4016` | Controller 1 (serial shift register) | `s_pad1_*` |
| `$4000–$4017` (rest) | Sound (APU) | ignored: no sound yet |
| `$8000–$FFFF` | Program ROM (PRG) | `nes_prg`, in FRAM |

The common cases (RAM, ROM) never reach `bus.c`: [`nes_bus_read_fast`](../nes/bus.h#L33) and the CPU's own macros handle them inline.

**The controller** ([read at line 52](../nes/bus.c#L52), [write at line 87](../nes/bus.c#L87)) behaves like the real hardware: a write of 1 then 0 to `$4016` latches the 8 button bits, then each read returns the next bit (A, B, Select, Start, Up, Down, Left, Right). After 8 reads it returns 1s.

**OAM DMA** halts the real CPU for 513 cycles. The bus records that in `s_stall`, and the CPU charges it after the write ([`io_write`](../nes/cpu6502.c#L175)).

---

## 7. The picture chip (PPU) state: `nes/ppu.c`

**Read:** [lines 1–365](../nes/ppu.c#L1), with the NESdev pages on PPU registers and PPU scrolling open.

### 7.1 What the PPU holds

- **Pattern tables (CHR ROM):** the game's 512 tiles of 8×8 pixels, 2 bits per pixel (4 colours). Read-only here (`s_chr`, in FRAM).
- **Nametables** (`s_nt`, 2 KB): two 32×30 grids of tile numbers, one per screen. Each ends with a 64-byte *attribute table* that picks one of 4 palettes for each 16×16-pixel area. *Mirroring* ([`mirror_nt`](../nes/ppu.c#L90)) maps the four logical screens onto the two physical ones; SMB uses vertical mirroring, giving two screens side by side for horizontal scrolling.
- **OAM** (`s_oam`, 256 bytes): 64 sprites × 4 bytes (Y, tile, attributes, X).
- **Palette** (`s_pal`, 32 bytes): 8 palettes of 4 colours, each a 6-bit index into the NES's fixed 64-colour palette.

### 7.2 Registers and the loopy scroll model

The game writes registers `$2000`–`$2007` ([`ppu_cpu_write`](../nes/ppu.c#L258)). The tricky part is scrolling. The real PPU has internal registers named after the person who documented them ("loopy"):

- **v:** the current VRAM address (15 bits),
- **t:** a temporary address that holds the scroll while the game sets it up,
- **x:** fine horizontal scroll (3 bits),
- **w:** a write toggle shared by `$2005` and `$2006`.

The bit layout of t is `yyy NN YYYYY XXXXX`: fine Y, nametable select, coarse Y and coarse X. `$2005` writes set the scroll into t and x, `$2006` writes set an address into t and then copy it to v, and `$2000` writes the nametable bits of t. The code follows the NESdev description exactly ([lines 262–291](../nes/ppu.c#L262)); read it side by side with the "PPU scrolling" page.

### 7.3 Turning scroll into something the renderer can use

The renderer works in 4-pixel *cells* (section 8), so the scroll is snapshotted in cell units at two moments:

- [`ppu_exit_vblank`](../nes/ppu.c#L355) (start of the picture): `s_top_xcell`/`s_top_ycell`, the scroll of the rows at the top of the screen.
- [`ppu_enter_vblank`](../nes/ppu.c#L338) (end of the picture): if a sprite-0 hit happened, `s_split_xcell` is the scroll the game set *after* the hit, which applies to the playfield below `s_split_row`.

That is how SMB's still status bar sits above a scrolling playfield. [`ppu_set_sprite0_hit`](../nes/ppu.c#L326) estimates the split row from sprite 0's Y position.

### 7.4 Dirty tracking

To redraw only what changed, every write that alters the picture is recorded:

- a nametable or attribute write marks a tile row and a column range ([`nt_dirty`](../nes/ppu.c#L151)),
- a palette write marks the affected background palette (`s_pal_dirty`), or everything if it is the backdrop colour ([`ppu_vram_write`](../nes/ppu.c#L121)),
- mode changes (`$2000`/`$2001` rendering bits) and vertical scroll force a full redraw.

The renderer consumes these flags and clears them.

### 7.5 Boot-time tables

Because CHR ROM never changes, its downsampled form is computed once in [`ppu_reset`](../nes/ppu.c#L180) by [`build_dots`](../nes/ppu.c#L441) (octant mode) and `build_quads` (half-block mode):

- **`s_bgd[0]`**: for each tile *half* (4×8 pixels, exactly one terminal cell), the colour index (0–3) of each of its 8 dots, where each dot is a 2×2 pixel block decided by majority, with ties going to the non-zero colour. 16 bits per half tile.
- **`s_bgd[1]`**: the same, but any non-zero pixel lights the dot. Used for the status bar, so thin letters survive.
- **`s_spd`**: per tile, 4×4 dots for sprites, lit from `SPR_DOT_THR` non-transparent pixels, so small sprites keep their outline.

[`pix_dot`](../nes/ppu.c#L424) shows how a 2×2 block is reduced: it counts the four colours and picks the winner.

---

## 8. The renderer: `nes/ppu_oct.inc`

**Read:** the whole file, especially [`draw_cells_o`](../nes/ppu_oct.inc#L24), [`render_sprites_o`](../nes/ppu_oct.inc#L67) and [`ppu_render_frame`](../nes/ppu_oct.inc#L125).

### 8.1 Geometry

The NES picture is 256×240 pixels. The emulator shows it at **128×120 dots**, each dot a 2×2 pixel block. The terminal has **64×30 cells**, each showing 2×4 dots with a Unicode *octant* character (section 9). So:

| Unit | Size in NES pixels | Count across × down |
|---|---|---|
| dot | 2×2 | 128 × 120 |
| terminal cell | 4×8 (half a tile wide, one tile tall) | 64 × 30 |
| tile | 8×8 | 32 × 30 per screen |

The framebuffer `s_fb` holds one byte per dot: a NES colour index (0–63), plus a flag bit `FB_BG_OPAQUE` meaning "the background here is not colour 0", which sprite priority needs (8.4).

### 8.2 Drawing background cells

[`draw_cells_o`](../nes/ppu_oct.inc#L24) draws a run of cells of one terminal row:

1. Work out which tile is under the cell (from the scroll), read its tile number and attribute from the nametable, and pick its 4-colour palette (`s_bgc`).
2. Look up the precomputed 16-bit dot word in `s_bgd` (section 7.5).
3. Write the 8 dots as palette colours into the framebuffer. A word of 0 means a flat cell, handled with four 16-bit stores.

Each cell costs a few table lookups. There is no per-pixel work at run time.

### 8.3 Doing less: the plan, rings and dirty cells

[`ppu_render_frame`](../nes/ppu_oct.inc#L125) first decides, per terminal row, what work is needed (`s_plan`):

- **Full redraw (`PLAN_FULL`)**: after a mode change, a backdrop palette change, a vertical scroll, a big horizontal jump, or the first picture.
- **Shift by d cells**: the row only scrolled horizontally. Instead of moving data, each framebuffer row is a **ring** of 64 cells with a start offset, `s_roff[r]` ([line 21](../nes/ppu_oct.inc#L21)). A scroll just changes the offset and draws the `d` cells that scrolled in ([lines 311–320](../nes/ppu_oct.inc#L311)).
- **Nothing**: the row is unchanged.

On top of the plan, individual cells are flagged in `s_dirc` ([lines 192–282](../nes/ppu_oct.inc#L192)):

- cells showing nametable tiles the game rewrote,
- cells using a palette entry that changed,
- cells where a sprite was last time (to restore the background there, moved along with the scroll) and where sprites are now.

Flagged runs of cells are redrawn ([lines 321–332](../nes/ppu_oct.inc#L321)). This is why a typical scrolling picture costs 5–10 ms instead of 40–49 ms.

### 8.4 Sprites

[`render_sprites_o`](../nes/ppu_oct.inc#L67) draws the 64 sprites in reverse order, so sprite 0 ends on top. It handles:

- 8×16 sprites (`$2000` bit 5),
- horizontal and vertical flip,
- **priority**: a "behind background" sprite only shows where the background is colour 0, which is what `FB_BG_OPAQUE` records.

Positions are rounded to dots (2 pixels).

### 8.5 The hint

[`ppu_frame_hint`](../nes/ppu_oct.inc#L360) hands the encoder pointers to the plan, the dirty-cell flags and the ring offsets, so the encoder can skip rows and cells the renderer didn't touch.

---

## 9. The terminal encoder: `nes/render_ansi.c`, `nes/render_oct.inc`

**Read:** [`display_present`](../nes/render_oct.inc#L153), [`cell_reduce`](../nes/render_oct.inc#L18), [`emit_oct`](../nes/render_oct.inc#L104), and the helpers [`move_to`](../nes/render_ansi.c#L95), [`emit_sgr`](../nes/render_ansi.c#L152), [`emit_ich`](../nes/render_ansi.c#L142).

### 9.1 How a picture becomes text

A terminal understands text plus *escape sequences* (commands starting with the ESC byte, `0x1B`). The encoder uses only a few:

| Sequence | Meaning | Used for |
|---|---|---|
| `ESC [ r ; c H` | move the cursor to row r, column c | jumping to a changed cell |
| `ESC [ n C` | move the cursor right n columns | skipping a short gap |
| `ESC [ 38;5;N m` / `ESC [ 48;5;N m` | set foreground / background to colour N of the xterm 256-colour palette | cell colours |
| `ESC [ n P` | delete n characters; the rest of the row moves left | scrolling a row left |
| `ESC [ n @` | insert n blanks; the rest of the row moves right | scrolling a row right |
| `ESC [ 2 J`, `ESC [ ? 25 l` | clear the screen, hide the cursor | `display_init` |
| `ESC [ ? 69 h`, `ESC [ 1 ; 64 s` | enable left/right margins and set them to columns 1-64 (DECLRMM, DECSLRM) | `display_init`: in a terminal wider than 64 columns, delete/insert then stay inside the picture. PuTTY ignores both. |
| `ESC ] 0 ; text BEL` | set the window title | stats |

The encoder never relies on autowrap and never writes past column 64, so a terminal wider than 64 columns works; scrolling a row right deletes its last n cells before inserting n blanks, so nothing is pushed past the picture even where margins are not supported. `tools/host_test/ansi.sh` decodes the stream at 64 and 100 columns, including margins, and fails on any cell left past column 64.

Each cell is one character drawn in two colours: a **space** (one colour), or an **octant**, a Unicode character showing 2×4 sub-blocks, each in the foreground or background colour. Unicode 16 added octants (U+1CD00 onwards). Of the 256 possible patterns, 230 are new octant characters, 22 reuse older block characters such as `▀`, `▌` or the quadrants, and the 4 single-dot patterns have no character in the generated table, so they are drawn as the nearest two-dot pattern instead. [`tools/gen_octants.py`](../tools/gen_octants.py) builds the full pattern-to-UTF-8 table from Unicode's data into [`nes/octants.h`](../nes/octants.h). The font must contain these characters; that's why the project needs "Cascadia Mono PL".

### 9.2 From 8 dots to one character

[`cell_reduce`](../nes/render_oct.inc#L18) takes a cell's 8 dots and returns `(fg, bg, mask)`. A cell can show only two colours, so:

- uniform cells (sky, ground) are detected with a few 16-bit compares and become a space,
- two-colour cells map directly,
- cells with more colours keep the two most frequent and snap the others to the closer of the two.

Colours are converted from NES indices to xterm 256-colour indices with [`k_nes_to_ansi`](../nes/render_ansi.c#L11), generated by [`tools/gen_palette.py`](../tools/gen_palette.py) as the nearest colour in CIE Lab space.

### 9.3 Sending as few bytes as possible

[`display_present`](../nes/render_oct.inc#L153) compares every candidate cell with what the terminal already shows, stored in `s_prev` (colours) and `s_prev_m` (octant pattern), both in FRAM. It sends only cells that differ:

- **Skip untouched rows** using the renderer's plan ([lines 179–229](../nes/render_oct.inc#L179)).
- **Scroll the terminal, not the data.** When a row has only scrolled, it sends one `ESC[nP` or `ESC[n@` to shift the row in the terminal, then only the newly exposed cells. The previous-cell arrays are rings too (`s_poff`), so nothing is copied.
- **Cheapest cursor move** ([`move_to`](../nes/render_ansi.c#L95)): nothing if the cursor is already there, otherwise whichever of CR, LF, `ESC[nC` or `ESC[r;cH` is shortest. It deliberately doesn't rely on the terminal wrapping at column 64, because the window may be wider.
- **Cheapest colour change** ([`emit_oct`](../nes/render_oct.inc#L104)): an SGR sequence only for the colour that changed. If the terminal already has the two colours swapped, it draws the complementary octant instead, saving the SGR entirely.
- **Safety net**: one row per 16 pictures is re-sent unconditionally ([line 163](../nes/render_oct.inc#L163)), so a corrupted byte can't leave stale cells forever.

[`emit_ich`](../nes/render_ansi.c#L142) shows one of the robustness details: before inserting, it deletes the same number of cells at the right edge, so nothing is pushed past column 64 into a wider terminal window.

### 9.4 The UART

Bytes are staged in a 256-byte scratch buffer and handed to `uart_write_all`, which copies them into the 8 KB FRAM transmit ring. DMA channel 0, triggered by UCA0TXIFG, drains the ring into TXBUF with no per-byte interrupt (`dma_start` / `uart_dma_isr` in [`drivers/msp430/uart.c`](../drivers/msp430/uart.c); the ISR only runs at the end of a chunk, and a wrap-around is a second chunk). The baud and `UART_TX_DMA` are in [`nes/link_config.h`](../nes/link_config.h); 0 falls back to a TX interrupt per byte. Bytes stay counted as queued until their chunk finishes, so `uart_write` never overwrites what DMA is reading; `uart_write` copies with interrupts on (a long critical section overruns RX at 1 Mbaud). RX errors are counted (`s_rx_errors`, shown as `rxerr N` in the title) and the byte dropped. The A1-A3 ISRs are compiled out (`UART_ENABLE_A1_A3`): low FRAM is full. `display_ready()` is true once the ring is empty; the frame loop uses it to decide whether to make the next picture.

---

### 9.5 Native 256x240 mode: `nes/ppu_nat.inc`, `nes/render_nat.inc`, `nes/native.h`

`DISPLAY_NATIVE` (`nes/display.h`, default on) compiles a second picture mode; the global `g_native` (`nes/ppu.c`) selects it at run time, `DISPLAY_NATIVE_DEFAULT` at boot, and Ctrl+N (`main.c`, handled at a frame boundary: `ppu_native_enter()` + `display_init()`) toggles it. The shared entry points `ppu_render_frame`, `ppu_frame_hint`, `display_init` and `display_present` start with an `if (g_native)` that calls the `_n` version, so the 128x120 path is untouched.

- **Geometry:** a terminal cell is 2x4 NES pixels (one pixel per octant sub-block), 128 columns x 60 rows. The framebuffer is 256x240, one NES colour byte per pixel, as a ring of 128 cells per terminal row (offset `NAT_ROFF`), exactly like the octant mode. A tile is 4x2 cells; `NAT_BGN` has 8 sixteen-bit words per tile (pixel (dx,dy) at bit 2*(dy*2+dx)), built from CHR at boot by `build_native`.
- **Scroll:** the PPU snapshots the scroll in 2-px cells as well (`s_top_x2`, `s_split_x2`, 0..255); vertical in 4-px rows (`s_top_ycell`, 0..119), and `s_split_row` is already in 4-px rows, i.e. native terminal rows. The plan, shift and dirty-cell logic of section 8.3 carries over; sprite pixels come straight from CHR (no precomputed sprite table), and a sprite touches up to 5 cells across.
- **Cell flags:** `NAT_FLG`, one byte per cell: bit 0 = redraw (nametable, palette or sprite cell), bit 1 = held sprite pixels at the last render. This replaces the two arrays (`s_dirc`, `s_oldc`) of the octant mode to save 7.5 KB. `NAT_DUSED` = row has bit-0 flags; `NAT_DLO/DHI` and `NAT_OLO/OHI` hold the first/last flagged cell per row for each bit, so loops scan a span, not 128 cells.
- **Encoder:** `cell_reduce_n` (same reduction as `cell_reduce`, rows 256 bytes apart), `display_present_n` (same diff, shift and ring scheme; previous cells in `NAT_PREV` / `NAT_PREVM`, scratch row in `NAT_NW` / `NAT_NM` because 384 bytes of stack are too much). The init string sets margins 1-128 (`k_init_n`). The safety-net resync walks all 60 rows (one row per 16 pictures; the octant mode only reaches rows 0-15). `move_to` and `emit_ich` use `CUR_W` for the picture width of the current mode.
- **Memory:** everything big is one block at `0x29C00` (`NAT_MEM`, layout in `native.h`; FB 61,440 + prev 15,360 + prev pattern 7,680 + flags 7,680 + tile table 8,192 + small tables). It is carved out of `FRAM2` in the linker script (memory region `NATRAM`, nothing linked into it), is not initialised (`ppu_native_enter` / `display_init_n` clear what they need) and lies in the MPU's read/execute segment, which `main()` opens for writing once at boot. Host builds use `g_nat_mem[]` (defined in `tools/host_test/ppu_host.c`).
- **Pitfalls:** pointer arithmetic is 16 bits wide in this data model, so `ptr + 0x16800UL` silently becomes `ptr + 0x6800` (the first native boards showed sheared, repeated pictures because every array of the block aliased into the framebuffer): block addresses are built with `NAT_AT(off)` (an address constant), never pointer + large offset; and the C library's `memset`/`memmove` take 16-bit pointers, so the block uses `nat_set`/`nat_move`. Check new arrays by dumping them over the UART. On a 16-bit `int`, `r * 1024` overflows for r >= 32: cast to `uint16_t` first. A terminal narrower than 128 columns or shorter than 60 rows breaks the picture. Switching modes changes nothing in the terminal window: use `play.bat native` for the native window size.
- **Tests:** `tools/host_test/ansi.sh` runs both modes; `ansi_test.c -DNATIVE_TEST` decodes the 128x60 grid and compares every cell with `cell_reduce_n` of the (de-ringed) framebuffer; `CHECKFULL=1` compares the incremental framebuffer with a full redraw; `-DNAT_COUNT` prints the work per picture; `DUMP=file` writes the whole byte stream, which `tools/capture.py` decodes (it reads the mode from the init string).

## 10. Input: `nes/input.h` and the launcher

**Read:** the header comment of [`nes/input.h`](../nes/input.h#L1), [`kbd_rx`](../nes/input.h#L94), [`kbd_poll`](../nes/input.h#L158); in the launcher, [`Start-InlineTerminal`](../tools/launch_terminal.ps1#L208).

There are two input paths, because terminals are bad at games:

- **PuTTY (heuristic).** A terminal sends a byte when a key goes down and repeats only the *last* key held; it never says when a key goes up. So a button counts as held for a grace period after the first byte (`KBD_GRACE_MS`, longer for A so jumps aren't cut short), then for as long as repeats keep arriving within `KBD_REPEAT_MS`. Toggles cover what a terminal can't hold together: L locks B (run), Q/E latch Left/Right, X releases. The interrupt only timestamps bytes ([`kbd_rx`](../nes/input.h#L94)); all decisions happen once per frame in [`kbd_poll`](../nes/input.h#L158).
- **Inline terminal (exact).** `play.bat`'s PowerShell terminal polls the real key state with Windows' `GetAsyncKeyState` about 60 times a second ([line 263](../tools/launch_terminal.ps1#L263)) and sends a 3-byte **pad packet**: `0x1E`, then `0x40|low nibble` and `0x50|high nibble` of the button mask. While packets keep arriving (less than 250 ms old) they decide the buttons exactly and the heuristics are bypassed.

Sources are combined in `main.c` through a tiny interface, [`input_ops_t`](../main.c#L69), so GPIO buttons or a real controller can be added as one more entry.

---

## 11. Save states: `nes/savestate.h`

**Read:** the header comment, [`ss_save`](../nes/savestate.h#L112), [`ss_load`](../nes/savestate.h#L121), and the three `*_state` functions they call ([`cpu6502_state`](../nes/cpu6502.c#L704), [`nes_bus_state`](../nes/bus.c#L94), [`ppu_state`](../nes/ppu.c#L208)).

- **What's saved:** everything needed to resume exactly: CPU registers and PC, the 2 KB RAM, the controller state, nametables, OAM, palette and all PPU registers. The renderer's caches are not saved; a load forces a full redraw and terminal repaint.
- **No RAM buffer:** each module copies its state through an `io` callback straight between its live variables and the FRAM slot (`ss_io_save` / `ss_io_load`).
- **Power-safe:** the slot's `valid` field is cleared first and set last, so a power cut during a save leaves "no state" rather than a corrupt one. A load checks the magic number, version, a ROM fingerprint (`ss_rom_id`) and a CRC before touching anything.
- **Where:** a fixed address in upper FRAM (`0x42800`), carved out of the `FRAM2` region in the [linker command file](../lnk_msp430fr5994.cmd#L67). The MPU, the MSP430's memory protection unit, marks that region read/execute-only, so `SS_MPU_OPEN`/`SS_MPU_CLOSE` open it for writing around a save. Reflashing the board with DSLite erases the slot.

---

## 12. Where everything lives in memory

| Memory | Size | Contents |
|---|---|---|
| SRAM ("RAM", `0x1C00`) | 4 KB | NES RAM (2 KB), stack (512 B), the opcode cycle table, small state. About 260 bytes free. |
| LEA RAM (`0x2C00`) | 4 KB | `.TI.ramfunc`, copied from FRAM at boot: with `CPU_ASM 1` the assembly core's handler table, hot handlers and trampolines (3.3 KB, about 500 B free); with `CPU_ASM 0` the hot C handlers and `next()` (full). |
| FRAM, lower (`0x4000`–`0xFF7F`) | 48 KB | PRG ROM, constant tables, PERSISTENT data. Nearly full. |
| FRAM, upper (`0x10000`+) | ~200 KB | Code and constants (`FRAM2`, `0x10000..0x29C00`, about 2.7 KB free), the native-mode block (`0x29C00..0x42800`, section 9.5), the save slot at `0x42800`. |

Things to know:

- `#pragma PERSISTENT(x)` places an initialised variable in FRAM, and it keeps its value across resets.
- `#pragma DATA_ALIGN(x, 256)` aligns RAM and PRG for the CPU's page tricks; [`tools/nes2h.py`](../tools/nes2h.py) emits it for the ROM.
- The data model is *restricted*: pointers are 20 bits, but single objects must fit in 64 KB. Writable data cannot be linked above 64 KB (`#pragma PERSISTENT` only fills low FRAM), and the MPU makes upper FRAM read/execute only; the native-mode buffers therefore sit in a block the linker never touches, reached by a constant pointer (section 9.5).
- Low FRAM is full to the byte: a new `static const` string can break the link (`.cinit` does not fit). Put new constants in `.const_hi` (`#pragma DATA_SECTION(x, ".const_hi")`, placed in FRAM2) and avoid initialised globals (they grow `.cinit`).
- Check `Debug/nes.map` after a build to see what went where and how much is left.

---

## 13. Tools and tests

| Tool | What it does | Read |
|---|---|---|
| [`tools/capture.py`](../tools/capture.py) | Talks to the board without a human: `live` opens the COM port, optionally reloads the firmware (`--reset`), plays a key script (`tap:`, `hold:`, `pad:`, `snap:`), captures the output, decodes the title stats, and turns the ANSI stream back into a PNG. `log` does the same from PuTTY's log file. | [`Screen`](../tools/capture.py#L72) is a small VT terminal emulator, a good companion to section 9. |
| [`tools/host_test/run.sh`](../tools/host_test/run.sh) | Builds the core with gcc and runs SMB on the PC, comparing per-frame hashes of RAM, nametables and framebuffer between the old `switch` core, the new core without idle skip, and the new core. | [`harness.c`](../tools/host_test/harness.c) |
| [`tools/host_test/ansi.sh`](../tools/host_test/ansi.sh) | Runs the renderer and encoder on the PC (both picture modes), decodes the terminal stream, and checks it equals the framebuffer on every frame. | [`ansi_test.c`](../tools/host_test/ansi_test.c) |
| [`tools/host_test/input_test.c`](../tools/host_test/input_test.c) | Checks the keyboard hold timing and pad packets. | |
| [`tools/gen_cpu_asm.py`](../tools/gen_cpu_asm.py) | Generates `nes/cpu6502_asm.asm`, the assembly CPU core (section 5.9). | Its docstring has the register map. |
| [`tools/cpu_verify.py`](../tools/cpu_verify.py) | Compares the board's `CPU_SELFTEST` output (opcode self-test, per-frame hashes) with the PC harness. | |
| [`tools/nes2h.py`](../tools/nes2h.py) | Converts an iNES ROM into `nes/rom_data.h`. | 23 lines; a quick intro to the iNES format. |
| [`tools/gen_palette.py`](../tools/gen_palette.py), [`tools/gen_octants.py`](../tools/gen_octants.py) | Generate the colour table and the octant glyph table. | |
| [`tools/launch_terminal.ps1`](../tools/launch_terminal.ps1) | `play.bat`: finds the COM port, sets up PuTTY (font, size, logging) or runs the inline terminal. | |

The workflow every change follows: **PC harness first** (exact, fast), **then the board** (`capture.py live --reset`, view the PNG), **then commit**.

---

## 14. Approximations, limits and pitfalls

- **No scanline PPU.** The picture is rendered from the PPU state at the end of the frame. Mid-frame tricks other than the single status-bar split don't work.
- **Fake sprite-0 hit** at a fixed cycle count (`SPRITE0_CYCLES`), tuned for SMB.
- **NROM only** (mapper 0): no bank switching, no CHR RAM, no cartridge RAM. The precomputed tile tables assume CHR never changes.
- **No sound.** APU writes are ignored.
- **Scroll granularity:** 4 pixels horizontally (one terminal cell), whole tiles vertically.
- **Two colours per terminal cell**, and dots are 2×2 pixels, so fine detail is approximate.
- **Unofficial opcodes** are NOPs of the right length.
- **Pitfalls when editing:**
  - Keep tail calls in CPU handlers (section 5.6).
  - Edit `tools/gen_cpu_asm.py`, not `nes/cpu6502_asm.asm`, and re-run the board self-test after any change to the assembly core or to a C handler (section 5.9).
  - The CCS project picks up `nes/cpu6502_asm.asm` by itself; the hand-maintained `Debug/` makefiles list it explicitly (refresh the project in the CCS GUI so it regenerates them).
  - Touch the `.c` files that include a header after editing it; the CCS makefile misses header dependencies.
  - Flash with DSLite `load`, not `flash`, which leaves the MCU halted.
  - Write `README.md` and the docs as UTF-8.

## 15. Glossary

- **2A03:** the NES CPU, a 6502 without decimal mode, plus sound.
- **APU:** the NES's audio unit, not emulated yet.
- **Attribute table:** the last 64 bytes of a nametable, choosing palettes per 16×16 area.
- **CHR ROM:** the cartridge memory holding tile graphics.
- **FRAM:** ferroelectric RAM, non-volatile and fast; the MSP430FR5994's main memory.
- **Idle skip:** ending a CPU run early when the game is just waiting.
- **LEA RAM:** a 4 KB block of SRAM normally reserved for TI's vector accelerator; used here as fast code memory.
- **Loopy registers (v, t, x, w):** the PPU's internal scroll and address registers.
- **Mapper:** cartridge hardware for bank switching; NROM (mapper 0) has none.
- **Nametable:** a 32×30 grid of tile numbers describing one screen of background.
- **NMI:** non-maskable interrupt; on the NES it fires at the start of vblank.
- **OAM:** sprite memory, 64 sprites × 4 bytes.
- **Octant:** a Unicode block character divided into 2×4 sub-blocks.
- **OSC / CSI / SGR:** kinds of terminal escape sequence (operating-system command, control-sequence introducer, select graphic rendition, the colour settings).
- **PPU:** the NES picture chip.
- **PRG ROM:** the cartridge memory holding the game's code.
- **Sprite-0 hit:** a PPU flag set when sprite 0 overlaps background, used by games for split screens.
- **Tail call:** a call that is the last action of a function, which compilers can turn into a jump.
- **Threaded dispatch:** an interpreter where each handler jumps straight to the next instruction's handler.
- **Vblank:** the period between frames when the PPU isn't drawing.

## 16. External sources

**NES hardware** (the NESdev wiki is the reference everyone uses):
- [NESdev wiki](https://www.nesdev.org/wiki/Nesdev_Wiki), in particular:
  - [CPU](https://www.nesdev.org/wiki/CPU),
  - [CPU memory map](https://www.nesdev.org/wiki/CPU_memory_map),
  - [PPU registers](https://www.nesdev.org/wiki/PPU_registers),
  - [PPU scrolling](https://www.nesdev.org/wiki/PPU_scrolling): essential for section 7.2,
  - [PPU nametables](https://www.nesdev.org/wiki/PPU_nametables),
  - [PPU attribute tables](https://www.nesdev.org/wiki/PPU_attribute_tables),
  - [PPU OAM](https://www.nesdev.org/wiki/PPU_OAM),
  - [Standard controller](https://www.nesdev.org/wiki/Standard_controller),
  - [iNES format](https://www.nesdev.org/wiki/INES).
- A 6502 instruction reference with flags and cycle counts, such as those linked from [6502.org's tutorials page](http://www.6502.org/tutorials/).

**MSP430** (TI documents; search the document numbers on ti.com):
- *MSP430FR5994 datasheet* (SLASE54): memory map, clock limits, FRAM wait states.
- *MSP430FR58xx, FR59xx, FR6xx family user's guide* (SLAU367): CPU instructions (MSP430X), FRAM controller, MPU, eUSCI UART, DMA, timers.
- *MSP430 Optimizing C/C++ Compiler user's guide* (SLAU132): `#pragma CODE_SECTION`, `PERSISTENT`, `DATA_ALIGN`, `--global_register`, data models, the calling convention (which registers survive a call).
- *MSP430 Assembly Language Tools user's guide* (SLAU131): linker command files, `dis430`.
- *MSP-EXP430FR5994 LaunchPad user's guide* (SLAU678): the board, its buttons and the backchannel UART.

**Terminals and Unicode:**
- [XTerm control sequences](https://invisible-island.net/xterm/ctlseqs/ctlseqs.html): the authoritative list of CSI/OSC/SGR sequences.
- Unicode 16.0, *Symbols for Legacy Computing Supplement* (U+1CC00–U+1CEBF): the octant characters.

**Emulation technique:**
- Search for "threaded code" and "direct threading" interpreters for background on section 5.1, and the NESdev forum's emulator-development threads for the PPU.

---

## Maintaining this guide

Update this guide in the same commit whenever you:

- add, remove or rename a source file, or change its role,
- change a mechanism described here (dispatch, idle skip, frame slicing, dirty tracking, encoding, input, save states),
- move something between memory regions, or a region fills up,
- add a key, a tool, a test, or an approximation or limitation.

Then refresh the line links that moved, and the date below.

*Last updated: 2026-11-29, native 256x240 mode added on branch `claude/native-256x240-9e5b6c` (line links not refreshed for it; section 9.5 names functions instead).*
