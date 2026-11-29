#include <msp430.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/board/board.h"
#include "drivers/msp430/cs.h"
#include "drivers/msp430/uart.h"
#include "nes/link_config.h"
#include "drivers/msp430/timer.h"
#include "drivers/msp430/hal_common.h"
#include "nes/cpu6502.h"
#include "nes/ppu.h"
#include "nes/bus.h"
#include "nes/display.h"
#include "nes/native.h"
#include "nes/input.h"
#include "nes/savestate.h"
#include "nes/rom_data.h"

/* Runs before the boot copy of the .TI.ramfunc code into LEA RAM. The watchdog
 * (about 32 ms at the reset clock) is not held yet at that point, and the copy
 * of more than about 3.5 KB takes longer: the board would reset in a loop. */
int _system_pre_init(void)
{
    WDTCTL = WDTPW | WDTHOLD;
    return 1;
}

#define FRAME_CYCLES    29780u
#define VBLANK_CYCLES   2273u
#define SPRITE0_CYCLES  3500u           /* CPU cycles from frame top to the HUD sprite 0 hit */
#define MIN_RENDER_GAP  1u              /* frames to wait after a picture before the next one */
#define MAX_RENDER_GAP  2u              /* never skip more than this many frames: at least 30 pictures/s */
#define MAX_CATCHUP_FRAMES 3u           /* debt in frames before the pacing gives up catching up */
#define FRAME_MCLK      (MCLK_HZ / 60u)  /* 60 Hz pacing */
#define MCLK_HZ         16000000ul
#define STATS_PERIOD    MCLK_HZ          /* window title update, in MCLK cycles (~1 s) */

/* TX ring big enough for a whole frame of ANSI output, so display_present()
 * normally just queues bytes and returns. FRAM: no room in SRAM. */
#pragma PERSISTENT(s_uart_tx_buf)
static uint8_t s_uart_tx_buf[8192] = { 0 };
static char s_title[64];

#pragma PERSISTENT(s_fb)
static uint8_t s_fb[FB_SIZE] = { 0 };

static volatile bool s_repaint;
static volatile bool s_native_toggle;   /* Ctrl+N: switch between the 128x120 and the native 256x240 picture */
static volatile bool s_reset;      /* Ctrl+R, or S1+S2 held: power-cycle the emulated console */

static volatile uint16_t s_rx_errors;   /* RX framing/overrun errors since boot */

static bool on_uart_rx(uart_id_t id, uint8_t b, bool err)
{
    (void)id;
    if (err) { s_rx_errors++; return false; }            /* framing/overrun: drop the byte */
    if (b == 0x0Cu) { s_repaint = true; return true; }   /* Ctrl+L: full repaint */
    if (b == 0x0Eu) { s_native_toggle = true; return true; }   /* Ctrl+N: picture mode */
    if (b == 0x12u) { s_reset = true; return true; }     /* Ctrl+R: reset the console */
    if (b == 0x14u) { s_kbd_cmd = KCMD_SAVE; return true; }   /* Ctrl+T: save state (fallback for F5) */
    if (b == 0x19u) { s_kbd_cmd = KCMD_LOAD; return true; }   /* Ctrl+Y: load state (fallback for F9) */
    kbd_rx(b, timer_cyc_now());
    return true;
}

static uint8_t src_uart_kbd(void) { return kbd_poll(timer_cyc_now()); }

static uint8_t src_launchpad(void)
{
    uint8_t pad = 0u;
    if (board_s1_pressed()) { pad |= NES_BTN_START; }
    if (board_s2_pressed()) { pad |= NES_BTN_A; }
    return pad;
}

/* Controller sources, OR'd together. Add GPIO buttons / NES pad here. */
static const input_ops_t k_inputs[] = { { src_uart_kbd }, { src_launchpad } };

#if DISPLAY_NATIVE
#pragma DATA_SECTION(k_msg_nat, ".const_hi")
static const char k_msg_nat[] = "NATIVE 256x240";
#pragma DATA_SECTION(k_msg_oct, ".const_hi")
static const char k_msg_oct[] = "128x120";
#endif
static const char *s_msg;           /* save state feedback, shown in the title for a few seconds */
static uint8_t     s_msg_n;

static uint16_t put_dec(uint16_t pos, uint32_t v)
{
    char     tmp[10];
    uint16_t n = 0u;
    do
    {
        tmp[n++] = (char)('0' + (uint8_t)(v % 10u));
        v /= 10u;
    } while ((v != 0u) && (n < sizeof(tmp)));
    while ((n > 0u) && (pos < sizeof(s_title)))
    {
        s_title[pos++] = tmp[--n];
    }
    return pos;
}

static uint16_t put_str(uint16_t pos, const char *str)
{
    while ((*str != '\0') && (pos < sizeof(s_title))) { s_title[pos++] = *str++; }
    return pos;
}

/*
 * PuTTY window title (OSC 0): emulated fps, % of real speed (60 fps = 100%),
 * UART bytes per rendered frame, MCLK cycles per 6502 instruction (emulation
 * time only, rendering/UART excluded), share of 6502 time skipped as idle.
 * Integer math, called ~once a second.
 */
static void stats_report(uint32_t elapsed, uint16_t frames, uint16_t rendered,
                         uint32_t tx_bytes, uint32_t rend_cyc, uint32_t pres_cyc, uint32_t emu_cyc, uint32_t instrs, uint32_t idle_cyc)
{
    uint32_t ms    = elapsed / (MCLK_HZ / 1000u);
    uint32_t fps10 = (ms != 0u) ? (((uint32_t)frames * 10000u) / ms) : 0u;
    uint16_t pos   = put_str(0u, "]0;NES ");
    if (s_msg_n != 0u) { s_msg_n--; pos = put_str(pos, s_msg); pos = put_str(pos, " "); }
    pos = put_dec(pos, fps10 / 10u);
    pos = put_str(pos, ".");
    pos = put_dec(pos, fps10 % 10u);
    pos = put_str(pos, "fps ");
    pos = put_dec(pos, fps10 / 6u);
    pos = put_str(pos, "% ");
    pos = put_dec(pos, (rendered != 0u) ? (tx_bytes / rendered) : 0u);
    pos = put_str(pos, "B/f ");
    pos = put_dec(pos, (instrs != 0u) ? (emu_cyc / instrs) : 0u);
    pos = put_str(pos, "cyc/op ");
    pos = put_dec(pos, (frames != 0u) ? ((idle_cyc * 100u) / ((uint32_t)frames * FRAME_CYCLES)) : 0u);
    pos = put_str(pos, "%idle ");
    pos = put_dec(pos, ((uint32_t)rendered * 1000ul) / ms);
    pos = put_str(pos, "p/s ");
    pos = put_dec(pos, (rendered != 0u) ? (rend_cyc / rendered / (MCLK_HZ / 1000u)) : 0u);
    pos = put_str(pos, "+");
    pos = put_dec(pos, (rendered != 0u) ? (pres_cyc / rendered / (MCLK_HZ / 1000u)) : 0u);
    pos = put_str(pos, "ms e");
    pos = put_dec(pos, (frames != 0u) ? (emu_cyc / frames / (MCLK_HZ / 10000u)) : 0u);   /* emulation ms per frame x10 */
    pos = put_str(pos, " o");
    pos = put_dec(pos, (frames != 0u) ? ((elapsed - emu_cyc - rend_cyc - pres_cyc) / frames / (MCLK_HZ / 10000u)) : 0u);   /* rest of the loop ms per frame x10 */
    if (s_rx_errors != 0u) { pos = put_str(pos, " rxerr "); pos = put_dec(pos, s_rx_errors); }
#ifdef PPU_PROF
    extern uint32_t disp_prof_red;
    extern uint16_t disp_prof_cells, disp_prof_rows, disp_prof_fast, disp_prof_emit;
    if (ppu_prof_n != 0u)
    {
        pos = put_str(pos, " pl");
        pos = put_dec(pos, ppu_prof_plan / ppu_prof_n / 16u);
        pos = put_str(pos, " bg");
        pos = put_dec(pos, ppu_prof_bg / ppu_prof_n / 16u);
        pos = put_str(pos, " sp");
        pos = put_dec(pos, ppu_prof_spr / ppu_prof_n / 16u);
        pos = put_str(pos, "us f");
        pos = put_dec(pos, ppu_prof_full / ppu_prof_n);
        pos = put_str(pos, " s");
        pos = put_dec(pos, ppu_prof_shift / ppu_prof_n);
        pos = put_str(pos, " red");
        pos = put_dec(pos, disp_prof_red / ppu_prof_n / 16u);
        pos = put_str(pos, "us c");
        pos = put_dec(pos, disp_prof_cells / ppu_prof_n);
        pos = put_str(pos, " r");
        pos = put_dec(pos, disp_prof_rows / ppu_prof_n);
        pos = put_str(pos, " fs");
        pos = put_dec(pos, disp_prof_fast / ppu_prof_n);
        pos = put_str(pos, " e");
        pos = put_dec(pos, disp_prof_emit / ppu_prof_n);
        { extern uint16_t ppu_why[6]; uint8_t q; for (q = 0u; q < 6u; q++) { pos = put_str(pos, " w"); pos = put_dec(pos, ppu_why[q]); ppu_why[q] = 0u; } }
        disp_prof_red = 0u; disp_prof_cells = disp_prof_rows = disp_prof_fast = disp_prof_emit = 0u;
    }
    ppu_prof_plan = ppu_prof_bg = ppu_prof_spr = 0u;
    ppu_prof_full = ppu_prof_shift = ppu_prof_n = 0u;
#endif
    pos = put_str(pos, "\007");
    uart_write_all(UART_A0, s_title, pos);
}

/* F5 / F9: at a frame boundary, copy the machine to / from the FRAM slot */
static void state_cmd(uint8_t cmd)
{
    uint16_t id = ss_rom_id(k_rom_prg, ROM_PRG_SIZE, k_rom_chr, (uint16_t)sizeof(k_rom_chr));
    uint8_t  r  = (cmd == KCMD_SAVE) ? ss_save(id) : ss_load(id);
    if (cmd == KCMD_LOAD && r == SS_OK) { display_init(); s_repaint = false; }
    s_msg = (r == SS_OK) ? ((cmd == KCMD_SAVE) ? "SAVED" : "LOADED") : (r == SS_BADROM) ? "OTHER ROM" : (r == SS_FULL) ? "SAVE FAILED" : "NO STATE";
    s_msg_n = 3u;
    uint16_t pos = put_str(0u, "\033]0;NES ");
    pos = put_str(pos, s_msg);
    pos = put_str(pos, "");
    uart_write_all(UART_A0, s_title, pos);
}

#if CPU_SELFTEST
/*
 * CPU_SELFTEST 1 (nes/cpu6502.h, debug build, CPU_ASM 1): at boot, compare the
 * assembly core with the C handlers opcode by opcode, then run SMB with the
 * host test's scripted input (tools/host_test/harness.c pad_for) and print
 * per-frame hashes of RAM and of the CPU+PPU state. Compare with the host:
 * python tools/cpu_verify.py. No picture, no pacing.
 */
#define VERIFY_FRAMES 1500u
static uint16_t st_hex(uint16_t pos, uint32_t v);
static void st_line(const char *s, uint16_t n)
{
    uint16_t pos = st_hex(0u, timer_cyc_now() / 16000u);   /* ms since boot */
    s_title[pos++] = ' ';
    uart_write_all(UART_A0, s_title, pos);
    uart_write_all(UART_A0, s, n);
}

static uint8_t st_pad(uint16_t f)
{
    uint8_t b = 0u;
    if (f >= 100u && f < 104u) { b |= NES_BTN_START; }
    if (f >= 180u) { b |= NES_BTN_RIGHT; }
    if (f >= 180u && (f % 50u) < 20u) { b |= NES_BTN_A; }
    if (f >= 400u && (f % 90u) < 30u) { b |= NES_BTN_B; }
    return b;
}

static uint32_t s_vh;
static void st_fnv(void *p, uint16_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--) { s_vh = (s_vh ^ *b++) * 16777619ul; }
}

static uint16_t st_hex(uint16_t pos, uint32_t v)
{
    uint8_t k;
    for (k = 8u; k > 0u; k--)
    {
        uint8_t d = (uint8_t)((v >> (4u * (k - 1u))) & 0xFu);
        s_title[pos++] = (char)((d < 10u) ? ('0' + d) : ('a' + d - 10u));
    }
    return pos;
}

static void selftest_main(void)
{
    uart_write_all(UART_A0, "\r\nST start\r\n", 12u);
#if CPU_ASM
    (void)cpu6502_selftest(16u, st_line);
#endif
    nes_bus_init(k_rom_prg, ROM_PRG_SIZE, k_rom_chr, ROM_VERT_MIRROR != 0);
    cpu6502_reset();
    uint32_t emu = 0u;
    uint16_t f;
    for (f = 0u; f < VERIFY_FRAMES; f++)
    {
        nes_bus_set_pad1(st_pad(f));
        uint32_t t = timer_cyc_now();
        ppu_exit_vblank();
        uint16_t cyc = cpu6502_run(SPRITE0_CYCLES);
        ppu_set_sprite0_hit();
        if (cyc < (uint16_t)(FRAME_CYCLES - VBLANK_CYCLES)) { (void)cpu6502_run((uint16_t)(FRAME_CYCLES - VBLANK_CYCLES - cyc)); }
        if (ppu_enter_vblank()) { cpu6502_nmi(); }
        (void)cpu6502_run(VBLANK_CYCLES);
        emu += timer_cyc_now() - t;
        uint16_t pos = put_str(0u, "V ");
        pos = put_dec(pos, f);
        pos = put_str(pos, " ram=");
        s_vh = 2166136261ul; st_fnv(nes_ram, sizeof(nes_ram));
        pos = st_hex(pos, s_vh);
        pos = put_str(pos, " cs=");
        s_vh = 2166136261ul; cpu6502_state(st_fnv, false); ppu_state(st_fnv, false);
        pos = st_hex(pos, s_vh);
        pos = put_str(pos, "\r\n");
        uart_write_all(UART_A0, s_title, pos);
    }
    uint16_t pos = put_str(0u, "V end cyc/op ");
    pos = put_dec(pos, (cpu6502_instrs != 0u) ? (emu / cpu6502_instrs) : 0u);
    pos = put_str(pos, " instrs ");
    pos = put_dec(pos, cpu6502_instrs);
    pos = put_str(pos, "\r\n");
    uart_write_all(UART_A0, s_title, pos);
    for (;;) { }
}
#endif

int main(void)
{
    board_init(NULL);
    cs_config_t cs_cfg = { CS_DCO_16MHZ, CS_DIV_1, true, true, 1000u };
    (void)cs_init(&cs_cfg);

    board_uart_pins(true);
    uart_config_t u_cfg = { UART_BAUD, UART_CLK_SMCLK, s_uart_tx_buf, sizeof(s_uart_tx_buf), on_uart_rx, UART_TX_DMA };
    (void)uart_init(UART_A0, &u_cfg);
    __enable_interrupt();

#if DISPLAY_NATIVE
    g_native = (DISPLAY_NATIVE_DEFAULT != 0);
    /* The native picture's buffers (nes/native.h) are in the MPU's read/execute segment: make it writable for good */
    MPUCTL0 = MPUPW | MPUENA; MPUSAM |= 0x0200u; MPUCTL0 = MPUPW | MPUENA; MPUCTL0_H = 0u;
#endif
    nes_bus_init(k_rom_prg, ROM_PRG_SIZE, k_rom_chr, ROM_VERT_MIRROR != 0);
#if DISPLAY_NATIVE
    if (g_native) { ppu_native_enter(); }
#endif
    display_init();

    cpu6502_reset();

    timer_cyc_start();
#if CPU_SELFTEST
    selftest_main();
#endif
    uint32_t st_t0     = timer_cyc_now();
    uint32_t st_tx0    = display_tx_bytes();
    uint32_t st_emu    = 0u;
    uint16_t st_frames = 0u;
    uint16_t st_rend   = 0u;
    uint32_t st_rcyc   = 0u;
    uint32_t st_pcyc   = 0u;

    uint8_t  gap      = 0u;
    uint32_t pic_est  = 0u;     /* smoothed cost of one picture (render + encode), MCLK cycles */
    uint32_t deadline = timer_cyc_now();
    uint8_t  both_held = 0u;
    for (;;)
    {
        /* Reset: Ctrl+R from the terminal, or both LaunchPad buttons held for about 1 s.
         * Same as power-on: RAM, PPU and CPU are reinitialised and the screen is repainted. */
        if (board_s1_pressed() && board_s2_pressed())
        {
            if (both_held < 60u) { both_held++; }
            if (both_held == 60u) { s_reset = true; both_held = 61u; }
        }
        else
        {
            both_held = 0u;
        }
        if (s_reset)
        {
            s_reset = false;
            nes_bus_init(k_rom_prg, ROM_PRG_SIZE, k_rom_chr, ROM_VERT_MIRROR != 0);
            cpu6502_reset();
            display_init();
            gap = 0u;
            deadline = timer_cyc_now();
        }

#if DISPLAY_NATIVE
        if (s_native_toggle)    /* full repaint in the other picture mode */
        {
            s_native_toggle = false;
            g_native = !g_native;
            if (g_native) { ppu_native_enter(); }
            display_init();
            s_repaint = false;
            s_msg = g_native ? k_msg_nat : k_msg_oct;
            s_msg_n = 3u;
            gap = 0u;
            deadline = timer_cyc_now();
        }
#endif
        if (s_kbd_cmd != 0u)
        {
            uint8_t cmd = s_kbd_cmd;
            s_kbd_cmd = 0u;
            state_cmd(cmd);
            gap = 0u;
            deadline = timer_cyc_now();
        }

        uint32_t t_emu = timer_cyc_now();

        /* Update controller from all input sources */
        uint8_t pad = 0u;
        uint8_t k;
        for (k = 0u; k < (uint8_t)(sizeof(k_inputs) / sizeof(k_inputs[0])); k++)
        {
            pad |= k_inputs[k].poll();
        }
        nes_bus_set_pad1(pad);

        /* Top of frame (~32 scanlines before HUD Sprite 0 Hit). A $2002 poll
         * loop here (SMB waiting for the hit) ends the run early: idle skip. */
        ppu_exit_vblank();
        uint16_t cyc = cpu6502_run(SPRITE0_CYCLES);

        /* Trigger Sprite 0 Hit so SMB unblocks and runs game logic + demo timer */
        ppu_set_sprite0_hit();
        if (cyc < (uint16_t)(FRAME_CYCLES - VBLANK_CYCLES))
        {
            (void)cpu6502_run((uint16_t)(FRAME_CYCLES - VBLANK_CYCLES - cyc));
        }

        /* VBlank + NMI (~2,273 CPU cycles) */
        if (ppu_enter_vblank())
        {
            cpu6502_nmi();
        }
        (void)cpu6502_run(VBLANK_CYCLES);

        st_emu   += timer_cyc_now() - t_emu;
        st_frames++;

        /* Render only when the previous frame has drained from the UART: a
         * busy link drops the frame (and its render cost) instead of
         * stalling the emulation. */
        if (gap < MAX_RENDER_GAP) { gap++; }
        /* Adaptive: a picture is taken when it fits in the time left before the
         * next frame boundary (the emulation is ahead of real time), or when
         * MAX_RENDER_GAP frames have passed since the last one. */
        bool want = (gap >= MAX_RENDER_GAP);
        if (!want && (gap >= MIN_RENDER_GAP))
        {
            want = ((int32_t)(deadline + FRAME_MCLK - timer_cyc_now()) > (int32_t)(pic_est + (pic_est >> 2)));
        }
        if (want && display_ready())
        {
            gap = 0u;
            uint32_t t_r = timer_cyc_now();
            uint32_t t_r0 = t_r;
            board_led1_toggle();
#if DISPLAY_NATIVE
            uint8_t *fbp = g_native ? NAT_FB : s_fb;
#else
            uint8_t *fbp = s_fb;
#endif
            ppu_render_frame(fbp);
            st_rcyc += timer_cyc_now() - t_r;
            t_r = timer_cyc_now();
            frame_hint_t hint;
            ppu_frame_hint(&hint);
            if (s_repaint)
            {
                /* Ctrl+L: clear the terminal and resend every cell */
                s_repaint = false;
                display_init();
            }
            display_present(fbp, &hint);
            uint32_t t_e = timer_cyc_now();
            st_pcyc += t_e - t_r;
            st_rend++;
            pic_est = (pic_est * 3u + (t_e - t_r0)) >> 2;
        }

        /* 60 Hz pacing: wait for the frame boundary if we are early; if late, keep the
         * deadline (a picture frame is long, the frames after it are short) up to
         * MAX_CATCHUP_FRAMES of debt, then restart the schedule. */
        deadline += FRAME_MCLK;
        uint32_t now = timer_cyc_now();
        if ((int32_t)(deadline - now) > 0)
        {
            while ((int32_t)(deadline - timer_cyc_now()) > 0) { }
            now = timer_cyc_now();
        }
        else if ((int32_t)(now - deadline) > (int32_t)(MAX_CATCHUP_FRAMES * FRAME_MCLK))
        {
            deadline = now;     /* hopelessly late (save state, reset): restart the schedule */
        }
        /* else: a little late, keep the deadline so the next (cheaper) frames catch up */

        /* Stats title only when the UART is idle; otherwise retry next frame */
        if (((now - st_t0) >= STATS_PERIOD) && display_ready())
        {
            uint32_t tx = display_tx_bytes();
            stats_report(now - st_t0, st_frames, st_rend, tx - st_tx0, st_rcyc, st_pcyc, st_emu, cpu6502_instrs,
                         cpu6502_idle_cycles);
            st_t0     = now;
            st_tx0    = tx;
            st_emu    = 0u;
            cpu6502_instrs      = 0u;
            cpu6502_idle_cycles = 0u;
            st_frames = 0u;
            st_rend   = 0u;
            st_rcyc   = 0u;
            st_pcyc   = 0u;
        }
    }
}
