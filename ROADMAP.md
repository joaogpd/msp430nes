# NES on MSP430FR5994: roadmap

**Goal:** the most playable NES emulator possible on an MSP430FR5994 with no PC-side software.
- **Display now:** PuTTY over UART, using ANSI half-block cells.
- **Display later:** an SPI LCD.
- **Input:** the keyboard over UART (PuTTY) for now; GPIO buttons when the screen arrives.

Performance figures below are estimates until Phase 0's counters measure them.

---

## Architecture

```
 +------------------- core (display-agnostic) -------------------+
 |  cpu6502  <->  bus  <->  ppu_state (regs, NT, OAM, palette)    |
 |                           |  dirty-tile bitmap                 |
 |                           |  split log: scroll/ctrl at sprite 0|
 +---------------------------+------------------------------------+
                             v
            renderer (incremental, resolution set by backend)
            emits spans of NES palette indices + a scroll hint
                             v
        +--------------------+---------------------+
        | display_ops_t                            |
        |  PuTTY backend   (now)  64x60, 256 colours|
        |  LCD backend     (later) 256x240 / 2x    |
        +--------------------+---------------------+
                             v
              transport: UART (+DMA) | SPI (+DMA)

 input_ops_t:  UART keys (hold heuristic) | GPIO buttons (later) | LaunchPad S1/S2  -> OR'd into pad byte
```

### Contracts

```c
typedef struct {
    int8_t  scroll_dx;     /* playfield shift since the last presented frame, in backend pixels */
    uint8_t split_y;       /* first scrolled row (below the status bar); 0 = no split */
    bool    full_redraw;   /* palette change, nametable swap, mode change... */
} frame_hint_t;

typedef struct {
    uint16_t w, h;                                   /* backend resolution in pixels */
    bool (*ready)(void);                             /* false = still sending the last frame, so skip this one */
    void (*begin)(const frame_hint_t *hint);
    void (*span)(uint16_t y, uint16_t x, uint16_t n, const uint8_t *nes_idx);
    void (*end)(void);
} display_ops_t;

typedef struct {
    uint8_t (*poll)(void);                           /* NES_BTN_* bitmask, sampled once per frame */
} input_ops_t;
```

Each backend uses the scroll hint in its own way:
- **PuTTY:** shifts each row with `ESC[P` (Delete Character).
- **LCD:** uses the panel's hardware scroll.

So a one-column scroll costs one new column plus the status bar, not a full redraw.

---

## Phases

### Phase 0: measure and clean up
- [x] Add a cycle and frame counter: a Timer_A ticking on SMCLK. Every second, show emulated fps, % of full speed, bytes per frame and MSP430 cycles per 6502 instruction in the PuTTY window title (`ESC]0;...BEL`), so the picture isn't disturbed. *Done: TA4 free-running on SMCLK/1 (`timer_cyc_start/now`, TA4 is reserved for it); cyc/op counts emulation time only, not render/UART. Unverified on hardware.*
- [x] Raise the stack from 160 to 512 bytes (`.cproject` Debug + Release, and `Debug/makefile`). RAM now has 898 B free (`nes.map`).
- [x] Make the `play.bat` default baud match the firmware (115200).
- [x] Read and clear the keyboard pad byte atomically (`main.c`, `hal_enter_critical`, keeps the GIE state).

### Phase 1: correctness for SMB
- [x] Use scroll in the renderer (it is ignored today). Capture `scroll_x` and the nametable select when sprite 0 is hit, so the status bar stays fixed and the playfield scrolls. *Done: top state latched in `ppu_exit_vblank`, split state (horizontal bits of t + fine x) in `ppu_enter_vblank` when the hit fired this frame; split row = (OAM[0].y + 1 + sprite height) / 4. Vertical scroll continues from the top state (mid-frame `$2006` vertical splits are not modelled). Scroll quantized to 4 px.*
- [x] Model the PPU's shared internal address register (loopy v/t/x/w) so writes to `$2000`, `$2005` and `$2006` all update scroll correctly.
- [x] Add sprite priority (behind background) and 8x16 sprites. *Bit 7 of each fb cell marks opaque background; the display masks it off.*
- [x] Charge the 513 cycles of OAM DMA (`nes_bus_take_stall()`, added by `cpu6502_step`, which now returns `uint16_t`).
- [x] Improve downsampling: pick the majority colour in each 4x4 block instead of the first non-transparent one.

### Phase 2: decouple emulation from output
- [x] Present a frame only if the backend's `ready()` is true; otherwise drop it, so the game never slows down for the UART. `display_ready()` = UART TX idle (previous frame fully sent); a dropped frame also skips `ppu_render_frame`. TX ring is now 8 KB in FRAM (`#pragma PERSISTENT`), so `display_present()` only queues bytes unless a frame exceeds 8 KB. Render at most every 2nd frame (`MIN_RENDER_GAP`). The stats title is sent only when TX is idle (retried next frame).
- [x] Pace to 60 Hz with the timer, for when emulation is faster than real time: busy-wait on `timer_cyc_now()` to a 266,667-cycle deadline; when late, the deadline restarts (no catch-up), so it costs one compare today.
- Measured (2026-11-28, hardware, SMB gameplay start): 11.6 fps, 19%, 36 B/f, 60 cyc/op, 63% idle. Almost no change from Phase 3, because the UART was never the limit: at 36 B/f the link is idle by the next render. The limit is `ppu_render_frame`: 86 ms per frame ≈ 11 ms emulation + about 150 ms render every 2nd frame (about 2.4 M MCLK, about 600 cycles per output cell). Next: speed up the renderer (Phase 4).

### Phase 3: speed (CPU is the real limit)

**Measured baseline (2026-11-28, SMB title screen):** 3.2 fps, 5% speed, **378 MCLK cycles per 6502 instruction**, about 3× worse than the estimate. The disassembly (`dis430` on `Debug/nes/*.obj`) shows why:
- The `switch` in `cpu6502_step` compiles to a binary tree of `CMP`/`JGE`, not a jump table: about 8 compares per opcode.
- Every bus access is a `CALLA` into `nes_bus_read` (343 call sites); a ROM read costs about 35 cycles.
- The hot code runs from FRAM with 1 wait state, and the large switch thrashes FRAM's small cache.

Do these first, in this order:
- [x] Dispatch through a 256-entry handler table instead of the `switch` (`k_ops[]` in `nes/cpu6502.c`; the run loop is `MOV.B @R12+` / `CALLA k_ops(op*4)`, no compare tree). Base cycles from a 256-byte table in SRAM; handlers only charge extras (page cross, taken branch, DMA). Unofficial opcodes are NOPs of the right length and cycles; `$EB` is SBC #imm. API is now `cpu6502_run(budget)` instead of `cpu6502_step`.
- [x] Inline fast paths: the 6502 PC is a direct pointer into PRG/RAM (fetch = one post-increment load); zero page and stack go straight to `nes_ram`; absolute reads use `nes_bus_read_fast()` in `bus.h` (`& 0x8000` → PRG, `< 0x2000` → RAM); `nes_bus_read`/`write` only for `$2000-$7FFF`. Lazy N/Z/C/V flags. Registers are globals (absolute addressing); `<< 8` replaced by `__swap_bytes` (cl430 emitted `RPT #8 RLAX`).
- [x] Run the hot core from RAM: 91 hottest handlers + the run loop (3.5 KB) in `.TI.ramfunc`, which the linker file now places in LEA RAM (`run=LEARAM`); 244 B of LEA RAM and 602 B of RAM left. Cold handlers (indexed RMW, `(zp,X)`, BRK, ...) stay in FRAM.
- [x] Idle-loop skip: `JMP` to itself, and taken backward branches over ≤ 12 bytes whose body is only loads/AND/ORA/CMP/CPX/CPY/BIT on imm, zp, ROM, RAM or `$2002`, end the run; the rest of the segment counts as elapsed (`cpu6502_idle_cycles`).
- [x] Sprite-0 poll skip: falls out of the loop skip. SMB's `LDA $2002 / AND #$40 / BEQ` before the hit ends segment 1 early; `main.c` then sets the hit (still at 3500 cycles).
- Host check (`tools/host_test/run.sh`, gcc): over 1500 SMB frames (title, Start, running and jumping) the new core without idle skip is bit-identical to the old one (RAM, nametables, registers every frame); with idle skip RAM and nametables still match every frame, 68% of 6502 cycles are skipped and executed instructions drop from 14.5 M to 4.3 M.
- Title bar now ends with `<n>%idle` (share of 6502 time skipped; added after the measurement above).
- **Measured after these changes (2026-11-28, hardware, SMB title and attract-mode play):** 11.1 fps, 18% speed, **59 MCLK cycles per 6502 instruction** (was 3.2 fps, 5%, 378). Scrolling with the status bar fixed works in gameplay (Phase 1 confirmed).
- **The CPU is no longer the main cost.** From the host run, about 2,900 non-idle instructions per frame × 59 cycles ≈ 11 ms per emulated frame, but a frame takes about 90 ms. The rest is `ppu_render_frame` + `display_present` (every 2nd frame), even at 0 B/f of UART output. So the next speed work is the renderer (Phase 4), not the assembly core.
- Known look issue, not a regression (old and new cores render identical frames on the host): the HUD's second text row (score, coin count, world, time) is thin 8x8 digits that the 4x4 majority downsampling drops, so the coin icon / sprite 0 at x=88, y=24 shows alone, one row below the labels.
- [x] Bus fast path: `addr & 0x8000` first (done inline in the CPU, see above).
- [x] Threaded dispatch (2026-11-29): every handler ends with `return next(pc)`; `next()` (in LEA RAM) checks the budget, fetches the opcode, charges its base cycles and tail-calls the handler (cl430 turns it into `BR`), so there is no run loop and no `CALLA`/`RETA` per instruction. The cycles left live in R4 and the instruction count in R5 (`--global_register=r4/r5`, set in `.cproject`; accessed with `__get_R4_register` etc.; `Debug/*.mk` needs the same flags if regenerated by hand). Branch page-cross check uses pointer low bytes (`nes_ram` and the PRG array are 256-byte aligned). Rules that keep the tail calls: a handler must not keep `pc` live across a call (cl430 then pushes R10 and calls `next`, so the stack grows by one frame per instruction); the bus slow paths in handlers go through `RDP`/`WRP` (pc via a global), the cold read-modify-write abs/abx handlers and JMP (ind) are separate noinline `_b` functions. Check with `dis430 Debug/nes.out`: no `CALLA #next`. **Boot hazard (fixed):** the boot copy of `.TI.ramfunc` into LEA RAM runs before the watchdog is held; a copy of about 3.6 KB or more outlasts its 32 ms and the board reset-loops without ever reaching `main`. `_system_pre_init()` in `main.c` now holds the watchdog first, so only the LEARAM size limit (0xec8) applies; it is full (6 B left). Host: `run.sh` and `ansi.sh` still exact. `next()` is hand-written inline asm (R4/R5 used in place) and extra cycles use `DEC R4`. Hardware (walking right in 1-1): 61 to 56-57 cyc/op, then 53 with the asm `next()`, 52 with a cheaper taken branch (byte offset trick, 6502-address poll-cache keys), 51 with `next()` inlined into 15 hot handlers (iny, dey, inx, dex, sta/lda zp, lda imm, cmp imm, lsr a, and imm, clc, lda/sta zpx, ldx/ldy imm); 41-49 fps (69-81%). Not done: ROM below 64 KB with a 16-bit index (saves about 7 cycles per ROM absolute read, under 4% of instructions), 16-bit handler table (needs all handlers below 64 KB), lazy flags were already in place.
- [ ] Data placement:
  - NES RAM: SRAM.
  - Nametables, OAM, palette and render buffers: LEA RAM (about 3.7 KB, unused today).
  - Keep FRAM for ROM and cold data only.
- [x] **Assembly core, stage 1 (2026-11-29, `CPU_ASM 1`, default).** `nes/cpu6502_asm.asm`, generated by `tools/gen_cpu_asm.py` (edit the generator, not the `.asm`). Decisions:
  - State in registers during a run: R4 = −cycles left (counts up, run ends at ≥ 0; a page crossing is charged branch-free with `CMP #0x100` / `ADDC #0,R4`), R5 = instruction count, R6/R7/R8 = A/X/Y, R9 = lazy N/Z (same encoding as `s_nz`), R10 = PC pointer (20-bit), R11 = C in bit 0 and V in bit 8 (a copy of SR after `ADDC`/`SUBC`, whose flags equal the 6502's), R12 = S, R13 = `s_pcbase`. Loaded from / stored to the C globals at run entry/exit, so `cpu6502_state` (save states), NMI/IRQ entry and the host test are unchanged. `--global_register=r4/r5` is kept: the C fallback handlers use R4 as their cycles-left register (the bridge negates it around the call).
  - Dispatch per instruction: `ADD #cyc,R4 / JGE exit / MOV.B @R10+,R15 / ADD R15,R15 / INC R5 / MOV tab(R15),PC`, 16-bit handler table. Base cycles are immediates in each handler (no `k_cyc` lookup).
  - Coverage: all official opcodes except BRK, PHP, PLP, RTI, JMP (ind); those and the unofficial opcodes run the C handler through `cpu6502_asm_bridge` (sync, call `k_ops[op]`, reload). With `CPU_ASM 1` the C handlers run one instruction per call (`next()` = `return pc`). A read-modify-write on a non-RAM address rewinds the PC and bridges too. I/O reads/writes call `nes_bus_read` / `cpu6502_io_write_stall` through helpers that save R11–R13.
  - Placement: table + 58 most frequent handlers (≈96% of executed instructions, frequencies from the host `HIST` build) in LEA RAM (3.3 KB of 3.7 KB), the other 89 in FRAM behind 4-byte `BRA` trampolines. The `.asm` is wrapped in `.if CPU_ASM` (`.cdecls` of `nes/cpu_config.h`), so the C build keeps its LEA RAM; `#pragma CODE_SECTION` for C handlers became `HOT(f)`, empty when `CPU_ASM 1`.
  - Generator handles the ±1 KB jump range (own layout pass, far jumps become `BRA`, exit stubs every ~600 B) and silicon erratum CPU40 (`NOP` after a jump followed by a PC-writing instruction).
  - Verification on the board (`CPU_SELFTEST 1` in `nes/cpu_config.h`, then `capture.py live --reset --seconds 90` and `python tools/cpu_verify.py`): (1) every opcode × 16 random states (operands kept off I/O), asm vs C handler, registers + P + PC + cycles + idle/poll state + all 2 KB RAM: 4096 cases, 0 mismatches; (2) 1500 SMB frames with the host harness's scripted input: RAM hash and CPU+PPU state hash equal the host C core on every frame, same instruction count (4,314,140).
  - Result, same scripted workload, emulation time only: C core 52, assembly core **31** MCLK per 6502 instruction. Gameplay (`capture.py`, walking right in 1-1): 30–31 cyc/op (was 51), 82–96% speed (was 73–81%), 11–26 p/s; title screen 100%. Save states F5/F9 checked. The game is now limited by the picture (render 4–9 ms + encode 2–13 ms per picture) and the UART, not by the CPU.
- [ ] **Assembly core, stage 2 (next):** target 20–25 cyc/op.
  - Fill the rest of LEA RAM: about 500 B free now (`python tools/gen_cpu_asm.py --hot-bytes 3700`), plus 0x128 B more if `LEASTACK_SIZE` in the linker file shrinks (LEA's own stack is unused). Moves the next ~20 opcodes (≈3% of instructions) off FRAM/trampolines.
  - JMP (ind) (0.16% of SMB instructions, SMB's jump engine) and PHP/PLP/RTI in assembly, to drop the bridge from the hot path entirely.
  - ROM reads (`LDA abs,X` tables): `AND &nes_prg_mask / ADDX.A &nes_prg` costs ~7 cycles; patching a constant 20-bit base into the code at reset (the code is in RAM), or a fixed 32 KB PRG mapping, would save most of it.
  - Check the budget less often: the `ADD #n,R4 / JGE` pair (3–4 cycles) could move to branches/jumps only, at the price of overshooting a run by a few instructions; that changes timing, so it needs a new reference (the frame-hash check against the host would then no longer be exact).
  - Measure where the remaining ~30 cycles go: per-instruction dispatch is about 9–10, handler bodies 3–12, plus the C-side PPU register calls (`$2002` polls, `$2006/$2007` writes) and the run/NMI overhead, which are counted in cyc/op too.
  - Re-run the self-test (more cases per opcode: `cpu6502_selftest(16u, ...)` in `main.c`) after every change.
- [ ] Revised SMB targets after the measurement: C fixes ≈ 120–160 cycles per instruction (about 2.5× faster); plus idle skip ≈ 25–40% speed; assembly core running from RAM ≈ 50–80%. Treat these as estimates until measured.

### Phase 4: display abstraction and an efficient PuTTY backend
- [x] Renderer speed-up (first step of Phase 4): CHR is ROM, so the 4x4 majority colour of every quadrant of all 512 tiles is precomputed at boot into `s_quad[512]` (FRAM, 2 bits per quadrant, one byte per tile). Background: one nametable/attribute/palette fetch per tile (2 cells), then a shift and a 4-entry lookup per cell. Sprites: same table, flips just pick the quadrant. Host framebuffer hashes over 1500 frames are identical to before. Measured on hardware (2026-11-29, SMB gameplay): 41.7 fps, 69% speed, 65 cyc/op, 61% idle (was 11.6 fps, 19%). 1289 B/f in that shot is far above what 115200 baud sustains, so UART output is now the limit: do the incremental encoding below next.
- [ ] Split `render_ansi.c` into a renderer and a `display_ops_t` PuTTY backend.
- [x] Incremental rendering (`ppu_render_frame`): `$2007` writes that change a nametable or attribute byte mark a tile row and a column interval per physical table; a palette change, mode bits or vertical scroll redraw everything; rows holding sprites now or at the last picture are redrawn; a horizontal scroll change shifts the row with `memmove` and draws only the exposed edge cells (jumps over 40 cells redraw the row); all other rows are kept. Each tile's nametable/attribute/palette lookups are done once for both cell rows (pair drawing). Host: framebuffer hashes identical to the old renderer on 3000 frames at picture gaps 1, 2, 3, 5, 7. Hardware (2026-11-29, `MIN_RENDER_GAP` 3): render 6-8 ms per picture (was 40-49 ms, plan 0.7 ms, background 5 ms, sprites 0.5 ms); running 37 fps 61%, 12 p/s, 8+20 ms; standing 45-47 fps 74-78%, 14-15 p/s, 6+11 ms (render+encode). The ANSI encode (11-20 ms) is now the larger share. `PPU_PROF` in `nes/ppu.h` adds plan/background/sprite microseconds to the title (too wide for a narrow PuTTY window). Status bar (2026-11-29): rows above the sprite 0 split use `s_quad_h` (FRAM, built at boot): a 4x4 block lights up from `HUD_THRESH` (6) non-zero pixels instead of a majority; playfield rows are bit-identical to before on the host (3000 frames, gaps 1 and 3). A 2x2 block per 8x8 glyph cannot be legible; real fix would be Unicode quadrant blocks in the encoder for those rows. `MIN_RENDER_GAP` re-tuned to 2 after the CPU (51 cyc/op) and encoder speed-ups: walking right, gap 2 = 18-22 p/s at 63-78%; gap 3 = 13-16 p/s at 69-82%; gap 4 = 10-12 p/s at 74-87%. Readable status bar (2026-11-29): rows above the split are sent as Braille cells (U+2800..28FF, 2x4 dots of 2x2 NES px, fg ink colour on bg) instead of half blocks. Quadrant blocks would only give 4x2 dots per glyph (cells are 4x8 NES px), Braille gives 4x4, enough for digits and letters. Per tile `s_dots[512]` (16 dots, lit from 2 of 4 pixels) and `s_ink[512]` in FRAM; `render_hud_row` fills `s_hud_dots/s_hud_col` (FRAM) only for HUD rows whose picture rows changed; `frame_hint_t` carries them to the encoder, which keeps the last dots per cell in `s_prev_d` and does not row-shift HUD rows. Sprites (the HUD coin) are not drawn into Braille cells. Host `ansi.sh` decodes the Braille cells and checks them exactly (0 mismatches, steps 1-3); `tools/capture.py` renders the whole picture at 128x120. Cost on hardware: about 1-2 ms render, 0 encode (walking: 16-18 p/s, 55-62% vs 17-20 p/s, 57-67% with `HUD_BRAILLE 0`, same conditions). Needs a PuTTY font with Braille glyphs (PuTTY falls back to a symbol font; unverified in PuTTY itself, the board output was decoded by capture.py only). Not done: moving `s_nt`/`s_quad` into RAM (no room: about 270 bytes of RAM and 240 of LEA RAM are free).
- [x] Encoding (`nes/render_ansi.c`): a cell with equal top and bottom is a space on a background colour (1 byte); only the changed SGR half is sent; `▄` reuses swapped colours with no SGR; cursor moves pick the cheapest of CUP / CUF / CR / LF / pending-wrap; row shift with `ESC[nP` / `ESC[n@` when a row moves by whole cells (`frame_hint_t` from `ppu_frame_hint()`; rows with a split-straddling scroll, vertical scroll changes or shifts above 16 cells are not shifted; a shift is used only if it saves cells); shifted-in columns are redrawn; one row is re-sent every 16th frame as a resync safety net. The terminal is exactly 64 columns, so DCH/ICH blanks at the edges are always redrawn.
- Host check (`tools/host_test/ansi.sh`, 3000 frames of title and gameplay, presenting every 1st/2nd/3rd frame): the decoded VT grid equals the framebuffer on every frame. Bytes per frame, old to new: avg 222 to 56 (step 1), 418 to 89 (step 2); while scrolling avg 2463 to 327, p95 4622 to 475.
- Encoder CPU cut (2026-11-29): `s_prev` is one 16-bit word per cell (top | bottom<<8), so a cell costs one load/compare/store; host ansi.sh still exact. Hardware (capture.py, walking right in 1-1): encode 16-19 ms to 12-15 ms per picture, 38-44 fps (62-72%), 12-14 p/s; title screen 49 fps (81%).
- [ ] Target: about 150–400 bytes per gameplay frame, so roughly 15–25 fps at 115200 (limited by game speed) and about 0.5–1 s for a full redraw.

### Phase 5: input (no NES controller available)
- [x] Add `input_ops_t` and OR all sources together (`nes/input.h`; sources: UART keyboard, LaunchPad S1=Start / S2=A).
- [x] **Keyboard over UART is the main input for now, so do it right after Phase 1:**
  - Hold a key until about 70 ms pass with no repeat, with about 300 ms of grace after the first press to cover Windows' initial repeat delay.
  - Set Windows' keyboard repeat delay to its shortest and repeat rate to its fastest.
  - Add toggle keys for things the terminal can't hold together: "run lock" (B held), and "hold direction" (keeps Left or Right pressed until the opposite key or a stop key).
  - Implemented in `nes/input.h` (`KBD_GRACE_MS` 400 (`KBD_GRACE_A_MS` 650 for jump), `KBD_REPEAT_MS` 70, `KBD_TOGGLE_MIN_MS` 400; tune there). Arrow keys (`ESC [ A-D`) work. Keys: WASD/arrows = D-pad, J = A, K = B, Enter = Start, Space = Select, **L** = run lock (toggle B), **Q / E** = latch Left / Right, **X** = release the latch. Opposite directions release each other. Timing test: `tools/host_test/input_test.c`. Awaiting hands-on feel feedback to tune.
  - Only the last key held auto-repeats, so jump height and running jumps stay approximate. That's a terminal limit.
- [x] **Exact keys:** the inline terminal (`play.bat`, default) sends the real key state (`GetAsyncKeyState`, only while its window has focus) as pad packets (`0x1E`, `0x40|lo`, `0x50|hi`); `nes/input.h` decodes them and, while fresh (250 ms), bypasses the hold heuristics and latches. PuTTY keeps using the heuristics. Tested on the board with `capture.py` `pad:` steps (Mario runs right); the terminal's focus detection and key reads were only run unattended, not with a real keyboard.
- [ ] For the screen phase, wire 8 tactile buttons to GPIO with internal pull-ups (D-pad, A, B, Start, Select). It costs a few cents. The LaunchPad's S1 and S2 can cover two of them.
- [ ] Optional later: a clone NES pad (3 pins: latch, clock and data; CD4021-based pads run at 3.3 V) plugs into the same `input_ops_t` slot.
- [ ] Even with the LCD, PuTTY can stay connected as a keyboard-only input.

### Phase 6: high-baud terminal (FTDI)
- [x] UART TX by DMA channel 0 (trigger 15 = UCA0TXIFG; MSP430FR5994 numbering, not 17) straight from the 8 KB FRAM ring; wrap-around is a second chunk started from the DMA ISR. The first byte of a chunk is fired with DMAREQ (the trigger is an edge; TXIFG is already set when idle). `uart_write` copies with interrupts on, so a long critical section no longer overruns RX.
- [x] 1 Mbaud (`UART_BAUD` in `nes/link_config.h`, 16 MHz / 16, UCOS16), FTDI on COM6. RX of pad packets: no errors (`rxerr` shows in the title only when nonzero).
- [x] `MIN_RENDER_GAP` 2 -> 1: pictures/s 25-28 -> 45-60, speed 75-97% (now CPU-bound: render 5 + encode 3-7 ms).
- [x] 2 Mbaud tried (N=8): hundreds of RX errors, and no speed gain (CPU-bound). Stay at 1 Mbaud.
- [x] FTDI latency timer 1 ms: set by hand in Device Manager.
- [x] **Pacing and adaptive picture rate (2026-11-29).** Measured first: emulation 5.9-7.5 ms per frame (28 cyc/op), a picture 10-17 ms (render 5-8 + encode 3-10), so presenting every frame is 16-24 ms > 16.7 ms. The real loss was the pacing: a late frame reset the deadline (`deadline = now`), so the time saved by the frames without a picture was burnt in the busy wait (`o` = 4-6 ms per frame while the game ran at 80%). Now a late frame keeps its deadline (up to 3 frames of debt, then restart), and a picture is taken when it fits in the slack (`pic_est`, 1.25x margin) or after at most 2 frames (`MAX_RENDER_GAP`). Result running right in 1-1 (capture.py): 94-100% speed (was 75-97%) at 28-36 p/s (was 45-60), 28 cyc/op; title screen 100%. Title adds `e<ms*10>` and `o<ms*10>`. Host run.sh/ansi.sh unchanged and exact (main.c only).
- [x] 256-colour palette (done in Phase 4). 128 columns wide: see Phase 7.

### Phase 7: native 256x240 picture (`DISPLAY_NATIVE`)
With the 1 Mbaud link there is bandwidth for the NES's full resolution. A second picture mode, next to the 128x120 octant mode, selected at run time (Ctrl+N) or at build time (`DISPLAY_NATIVE_DEFAULT`):
- **Geometry:** 128x60 terminal cells; a cell is an octant of 2x4 NES pixels, one pixel per sub-block, two colours per cell. A tile is 4x2 cells. Horizontal scroll moves in 2-pixel steps (one cell), vertical in 4-pixel rows, sprites are drawn at pixel resolution. DECSLRM margins 1-128. The status bar needs no special case: pixels are exact.
- **Code:** `nes/ppu_nat.inc` (renderer, same plan / ring / dirty-cell scheme as `ppu_oct.inc`), `nes/render_nat.inc` (encoder, same diff / DCH / ICH scheme as `render_oct.inc`), `nes/native.h` (memory map). Hooks in the shared files are short `if (g_native)` lines. Per-tile table `NAT_BGN`: 8 cells per tile, 16 bits each, built at boot.
- **Memory:** low FRAM and SRAM are full, so everything big (101 KB: framebuffer 61 KB, previous cells 23 KB, cell flags 7.5 KB, tile table 8 KB) is one block of upper FRAM at `0x29C00..0x42800`, taken out of the `FRAM2` region in the linker script and reached through a constant pointer (`NAT_MEM`); the code that uses it is ordinary C. It lies in the MPU's read/execute segment, so `main()` makes segment 3 writable at boot (the save slot's open/close then restores that state). RAM cost: 5 bytes. FRAM2 left for code: about 2.7 KB (`FRAM2` is now `0x10000..0x29C00`; the native code is about 12 KB). New constants must go to FRAM2 too (`#pragma DATA_SECTION(x, ".const_hi")`), because low FRAM has no room even for a 50-byte string.
- **Host check:** `tools/host_test/ansi.sh` runs both modes (3000 frames of title and gameplay, presenting every 1st/2nd/3rd frame, terminals exactly the picture wide and wider): the decoded VT grid equals the framebuffer on every frame, nothing past the right margin. Native only: `CHECKFULL=1 ansi_test_n.exe` also checks that the incremental framebuffer equals a full redraw.
- **Host estimate (SMB 1-1 script: walking, running, jumping, some leftward scroll):** bytes per picture, every 2nd frame presented: 128x120 mode 204 B average, scrolling pictures 577 B (p95 849); native 538 B average, scrolling pictures 1450 B (p95 2280), 3.3 KB worst. At 30 pictures per second that is at most about 45 KB/s of the 100 KB/s link. Work per picture (every 2nd frame): about 170 background cells drawn, about 280 cells reduced and diffed, about 70 sprite pixel rows (180 pixels); CPU time is the risk, measured on the board below.
- [x] Host code and tests, decoders (`capture.py` reads the mode from the init string; `ansi_test.c -DNATIVE_TEST`), launcher (`play.bat native`: 128x62 window, 7 pt font).
- [x] Board measurement (2026-11-29, `capture.py live --reset --seconds 12 --keys "wait:3,tap:enter,wait:3,pad:R+B:5"`, rebased on the adaptive-pacing commit): native **74-79% speed, 22 pictures/s**, 60-100 B per picture, render about 11 ms + encode about 17 ms; the first full repaint is one 45 KB picture that takes about 1.7 s. 128x120 on the same build: 91-100% speed, 28-43 pictures/s. Native misses the bar (85% speed, 20 pictures/s while running at the same speed), so **128x120 stays the default** and native is opt-in (Ctrl+N, `DISPLAY_NATIVE_DEFAULT 1`, `play.bat native`).
- **Root cause of the garbled native picture on the first boards (2026-11-29):** block offsets were added to a pointer (`NAT_MEM + 0x12C00UL`), and pointer arithmetic is 16 bits wide here, so previous-cell arrays, flags and the tile table all aliased into the framebuffer; the 74-79% numbers above were measured on that broken build. After the fix (`NAT_AT`, verified by a UART dump and a clean capture): native running right in 1-1 is **34-54% speed at 10-20 pictures/s**, 0.9-1.2 KB and 40-50 ms encode per picture while scrolling (every row shifts each picture), 100% when standing; 128x120 stays 95-100%. Native remains opt-in.
- [ ] **Next: native scroll speed.** Running right in native is 34-54% speed (10-20 pictures/s, 40-50 ms encode per picture): `cell_reduce_n` costs about 150 us per 3+ colour sprite cell (about 90 per picture) and every row shifts each picture (DCH/ICH on 60 rows). Ideas: cheaper colour reduction (cache or luma snap), skip reduction of unchanged cells, fewer shifted rows.
- Optimisations done after the first native run: per-row spans of flagged cells (`NAT_DLO/DHI/OLO/OHI`) instead of scanning 128 cells, and one attribute lookup per tile in the palette-dirty loop (render pre-phase 10 ms -> 5 ms).
- [ ] **Next for native:** about 95 cells per picture (Mario and other sprites against sky) take the 3+ colour path of `cell_reduce_n`, about 2,600 cycles each = about 16 of the 17 ms of encode. Ideas: snap each distinct colour once instead of each pixel (tried, not measured), a distance table, skipping sprite cells whose sprite did not change (compare OAM with the last picture), cheaper `render_sprites_n` (3 ms) and `draw_cells_n` call overhead.

### Phase 6.5: sound (software mixer through PWM)
Do this after the incremental renderer, which frees the CPU time it needs, and before the LCD. None of its hardware conflicts with the screen.

- [ ] **Hardware:** one timer PWM pin (Timer_B or Timer_A output) → RC low-pass (about 1 kΩ + 10–22 nF) → a PAM8302-style amp board → a small speaker. Headphones work through a series capacitor. Pick a pin that doesn't clash with the UART, the LaunchPad buttons, or the SPI port reserved for the LCD.
- [ ] **PWM:** 8-bit at 62.5 kHz (16 MHz / 256), with about 11–16k samples per second.
- [ ] **No interrupt per sample:** DMA, triggered by the timer, copies samples into the PWM compare register from a double buffer. The emulator refills one half per frame (about 250 samples). Buffers go in RAM if there's room, otherwise FRAM.
- [ ] **APU registers `$4000-$4017`:** store writes in `bus.c`. Pulse 1 and 2 (duty, volume or envelope, sweep, length), triangle (linear counter, length), noise (15-bit LFSR, both modes), and the `$4015` status read and write. The sample channel (DMC) can wait; SMB likely doesn't use it.
- [ ] **Clocking:** the frame counter's quarter-frame and half-frame clocks (envelopes, sweeps, length and linear counters) run on emulated frames, so they stay in step with the game's music logic.
- [ ] **Synthesis in real time, not emulated time:** fill the buffer from the current register state at the output rate, so the output never runs out of samples while the game runs slower than real time. Pitch stays correct, and tempo follows the game's speed.
- [ ] **Mixing:** the NES non-linear mixer as two small lookup tables (pulse: 31 entries; triangle, noise and DMC: 203 entries) in FRAM, scaled to 8 bits.
- [ ] **Host check:** `tools/host_test` writes the samples to a WAV file, so you can listen before flashing.
- [ ] **Budget:** about 5% CPU; about 5–15% of a 5-hour window on Sonnet.
- [ ] **Fallbacks:** if PWM hiss is a problem, a 12-bit SPI DAC (an MCP4921 or similar) on its own SPI port (B0–B3) with the same software. If CPU is short, timer tones: hardware square waves per channel (period plus duty in up mode) at about 0% CPU, but with no volume envelopes and no noise.

### Phase 7: screen
- [ ] Panel: a 320x240 ILI9341 or ST7789 on SPI. NES 256x240 fits at 1:1 with side borders.
- [ ] SPI with DMA at about 8 MHz (≈ 1 MB/s). A full 16-bit redraw is about 123 KB, so about 8 fps. Updates therefore have to be incremental, as with PuTTY.
- [ ] Hardware scroll: rotate the panel so NES x lies along the panel's scroll axis. Each scroll step then costs the new column plus redrawing the status bar (about 16–20 KB), so about 50 fps on the SPI side.
- [ ] Render line by line into a double-buffered line buffer in LEA RAM. There's no room for a framebuffer, and the panel's own memory serves as one.
- [ ] Fall back to rendering at 2x downscale (128x120 shown as 2x2 blocks) if CPU time is short.

### Save states (done)

One slot in upper FRAM (0x42800, carved out of FRAM2 in the linker file, outside the load image), F5 = save, F9 = load, see README. Notes for whoever touches this next:
- The MPU makes the code segment (where the slot sits) read/execute only; `ss_save` opens it around the copy through `MPUSAM`. A write without that is silently dropped.
- The slot must be above 64 KB: FRAM below that is full (payload 4.4 KB). Pointers are 20 bits, so the slot is reached through a constant pointer; the restricted data model only limits direct symbol references.
- Any new emulation state (mapper registers, APU) must be added to `cpu6502_state`, `nes_bus_state` or `ppu_state`, and `SS_VERSION` bumped.
- The renderer's framebuffer is a ring (`s_roff`): the bytes of `s_fb` after a load are laid out differently from before, the picture is the same. The host test compares the picture with the ring undone.
- The host harness's framebuffer was sized for the old 64x60 mode and overflowed (random crashes at -O2); fixed with `FB_SIZE`.
- DSLite `load` wipes the slot; a BOR (`PMMCTL0 = PMMPW | PMMSWBOR`) and power-off do not (tested).

Terminal width (done): the encoder must not depend on a 64-column terminal (no autowrap, ICH preceded by deleting the last n cells so nothing is pushed past column 64); `ansi.sh` and `capture.py --term-width 100` check it.

### Later
- [ ] Cartridge types UxROM, CNROM and MMC1 (FRAM holds about 200 KB of ROM).
- [ ] Cartridge save RAM at `$6000-$7FFF` in FRAM, which keeps saves across power cycles.
- [ ] Unofficial opcodes (correct lengths at least).

---

## Memory budget (8 KB SRAM = 4 KB RAM + 4 KB LEA)

| Item | Size | Where |
|---|---|---|
| NES RAM | 2048 | RAM |
| Stack | 512 | RAM |
| Driver and emulator state, UART buffers | ~600 | RAM |
| Nametables | 2048 | LEA |
| OAM + palette + dirty bitmap | ~330 | LEA |
| Line buffers / DMA buffers | ~1200 | LEA |
| Terminal previous-frame cells (3840 B) | — | FRAM (only accessed when diffing) |

## Phase 5 - picture fidelity
- Step 1 (done): xterm 256-colour output (`ESC[38;5;N` / `48;5;N`), `k_nes_to_ansi` generated by `tools/gen_palette.py` (FCEUX NES palette, nearest in CIE Lab, 16..254). Cost: SGR 4-5 B larger, walking right 12-20 p/s (was 15-20), 51-57 cyc/op. Compare `capture/before_16col.png` / `capture/step1_256col.png`.
- Step 2 (done, modest): sprites use their own quadrant table `s_quad_s` (FRAM, 512 B): a quadrant is lit from `SPR_THR`=5 of 16 pixels non-zero (transparent pixels never win), so Mario/enemies keep their silhouette instead of eroding. Background keeps the plain majority (`BG_THR` 0). No per-frame cost. At 64x60 a small Mario is only 4x4 pixels, so more detail needs hi-res (step 3).
- Step 3 (hi-res 128x120, NOT implemented - estimate only): every picture-sized buffer and the whole planner in `ppu.c` (`s_plan`, 7-bit scroll cells, `draw_cells`, sprite placement) assume 4-NES-pixel cells; making them 2-pixel cells is a rewrite of the renderer, not a switch. Estimate from the measured numbers: cells x4 -> render ~4x (28 ms), encode ~4x (60 ms), bytes while scrolling ~1.4 KB/picture (1.7 KB full-row DCH + new column) -> 115200: ~4-5 p/s (UART bound ~8 p/s), 1 Mbaud: CPU bound ~8-10 p/s. Unplayable at 115200. Better next step at equal cost: a hybrid per cell - the existing Braille path (2x4 dots of 2x2 NES pixels, same 4x8-pixel footprint, same 3 bytes/cell, same 64x30 terminal) for cells that contain sprite/high-contrast detail (Mario, enemies, "?" blocks), half blocks elsewhere. Needs a dot-resolution sprite/tile table (FRAM) and a per-cell choice in `display_present`; no change in terminal size.
- Octants (done, `DISPLAY_OCTANTS 1`, default): each terminal cell (64x30) is a Unicode octant = 2x4 dots of 2x2 NES pixels, two colours per cell, so 128x120 detail at the same terminal size. 252 of 256 patterns have a glyph (`tools/gen_octants.py` reads Unicode 16 `UnicodeData.txt` into `nes/octants.h`; the 4 single-dot patterns would need U+1CEA0.. and snap to the 2-dot pattern). The framebuffer is 128x120 NES indices in FRAM (15 KB), background dots come from per-tile-half tables (`s_bgd`, majority; a "thin" table where any non-zero pixel lights the dot is used above the sprite 0 split so the status bar text survives), sprites from `s_spd` at 2-pixel resolution. Background scroll stays in 4-pixel (cell) steps and vertical scroll in tile rows, so rows still shift with DCH/ICH; for a pure-scroll row the encoder sends the shift and only computes the cells that scroll in. `cell_reduce` (render_oct.inc) picks the two most frequent colours (others snap by RGB distance) and the encoder uses the complement glyph when the swapped colours are already set. The status bar is just octant cells now (HUD_BRAILLE off). Font: Cascadia Mono PL. Host check exact (`ansi.sh`). Cost: walking right 42-55% speed (was 55-63%), 11-16 p/s (was 12-20), render 14-20 ms + encode 23-31 ms (was 7+16), 300-500 B/picture while scrolling. Ideas: DMA for the 4 dot-row shifts, a dirty column span for sprite-only rows, a cheaper `cell_reduce` for 2-colour cells.
- Octant speed-up (done): profiling showed ~25 us per cell for both drawing and reducing, and 4-10 full rows per picture. Fixes, all keeping the framebuffer identical to the old renderer (host check: logical fb hash equal over 3000 frames, decoded grid exact): (1) sprites no longer redraw whole rows: per-row cell flags (`s_oldc`/`s_dirc`) restore the background only where sprites were (moved with the scroll) and recompute only the cells they cover; (2) nametable writes flag only the cells that show the written tiles instead of whole rows; (3) a bg palette-entry change flags only the tiles using that palette (only the backdrop colour redraws everything); (4) horizontal scroll moves no data: each framebuffer row is a 64-cell ring (`s_roff`) and the encoder's previous-cell arrays are rings too (`s_poff`), so only the cells that scroll in are drawn/computed/sent; (5) uniform-cell and flat-tile fast paths. Result walking right: 73-81% speed (was 42-55%), 11-21 p/s (avg ~16), render 5-10 ms + encode 6-13 ms. Remaining: the planner (~4 ms) and per-row encoder overhead (~8 ms while scrolling).
