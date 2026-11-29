/* Host test of nes/render_ansi.c: runs SMB, presents every STEP-th frame, decodes the ANSI stream with a
 * small VT interpreter (CUP, CUF, CR, LF, SGR, DCH, ICH, U+2580/2584, space, autowrap) and checks the decoded
 * 64x30 grid equals the renderer's framebuffer. Prints bytes per presented frame (avg, p95 overall/scrolling). */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#define CPU6502_HOST_TEST 1
#define CPU6502_TRACE()
#define CPU6502_IDLE_ENABLED 1
#include "nes/cpu6502.c"
#include "nes/bus.c"
#include "nes/ppu.h"
#include "nes/rom_data.h"
#include "nes/render_ansi.c"

/* -DNATIVE_TEST: native 256x240 mode (128 x 60 cells) instead of the 128x120 octant mode (64 x 30 cells) */
#ifdef NATIVE_TEST
#define PW 128                  /* picture width in cells */
#define H 60
#else
#define PW 64
#define H 30
#endif
#ifndef TERM_W
#define TERM_W PW               /* terminal width: build with -DTERM_W=100 to check the encoder in a wider terminal */
#endif
#define W TERM_W
static uint8_t g_ch[H][W], g_fg[H][W], g_bg[H][W], g_dots[H][W];
static int lm = 0, rm = W - 1, m69;   /* left/right margins (DECSLRM) once DECLRMM (?69h) is on */
static int vr, vc, wrap; static uint8_t sfg = 7, sbg = 0;
static uint8_t g_stream[1 << 19]; static int g_n;
void uart_write_all(uart_id_t id, const void *d, uint16_t n) { memcpy(g_stream + g_n, d, n); g_n += n; }
bool uart_tx_idle(uart_id_t id) { return true; }

static void blank(int r, int c) { g_ch[r][c] = ' '; g_fg[r][c] = sfg; g_bg[r][c] = sbg; g_dots[r][c] = 0; }
static void put(uint8_t ch, uint8_t dots)
{
    if (wrap) { vc = 0; vr++; wrap = 0; if (vr >= H) { fprintf(stderr, "scrolled!\n"); exit(2); } }
    g_ch[vr][vc] = ch; g_fg[vr][vc] = sfg; g_bg[vr][vc] = sbg; g_dots[vr][vc] = dots;
    if (vc == rm) wrap = 1; else vc++;
}
static void decode(const uint8_t *s, int n)
{
    int i = 0;
    while (i < n) {
        uint8_t b = s[i];
        if (b == 0x1b) {
            if (s[i + 1] != '[') { fprintf(stderr, "bad esc\n"); exit(2); }
            i += 2; int p[8] = {0}, np = 0, have = 0; if (s[i] == '?') { if (!strncmp((const char *)s + i, "?69h", 4)) m69 = 1; while (s[i] < 0x40) i++; i++; continue; }
            while (s[i] < 0x40) { if (s[i] == ';') { np++; } else { p[np] = p[np] * 10 + s[i] - '0'; have = 1; } i++; }
            np++; uint8_t f = s[i++]; int p0 = p[0] ? p[0] : 1;
            if (f == 's') { if (m69 && np > 0) { lm = p[0] - 1; rm = p[1] - 1; vr = 0; vc = 0; wrap = 0; } }
            else if (f == 'H') { vr = (p[0] ? p[0] : 1) - 1; vc = (np > 1 && p[1] ? p[1] : 1) - 1; wrap = 0; if (vr >= H || vc >= W) { fprintf(stderr, "cup oob\n"); exit(2);} }
            else if (f == 'C') { if (wrap) { fprintf(stderr, "CUF in wrap\n"); } vc += p0; if (vc > W - 1) vc = W - 1; wrap = 0; }
            else if (f == 'P') { wrap = 0; for (int c = vc; c <= rm; c++) { if (c + p0 <= rm) { g_ch[vr][c] = g_ch[vr][c + p0]; g_fg[vr][c] = g_fg[vr][c + p0]; g_bg[vr][c] = g_bg[vr][c + p0]; g_dots[vr][c] = g_dots[vr][c + p0]; } else blank(vr, c); } }
            else if (f == '@') { wrap = 0; for (int c = rm; c >= vc; c--) { if (c - p0 >= vc) { g_ch[vr][c] = g_ch[vr][c - p0]; g_fg[vr][c] = g_fg[vr][c - p0]; g_bg[vr][c] = g_bg[vr][c - p0]; g_dots[vr][c] = g_dots[vr][c - p0]; } else blank(vr, c); } }
            else if (f == 'J') { sfg = 7; for (int r = 0; r < H; r++) for (int c = 0; c < W; c++) blank(r, c); }
            else if (f == 'm') {
                if (!have) { sfg = 7; sbg = 0; }
                for (int k = 0; k < np; k++) { int v = p[k];
                    if (v == 0) { sfg = 7; sbg = 0; }
                    else if ((v == 38 || v == 48) && k + 2 < np && p[k + 1] == 5) { if (v == 38) sfg = p[k + 2]; else sbg = p[k + 2]; k += 2; }
                    else if (v >= 30 && v <= 37) sfg = v - 30; else if (v >= 90 && v <= 97) sfg = v - 90 + 8;
                    else if (v >= 40 && v <= 47) sbg = v - 40; else if (v >= 100 && v <= 107) sbg = v - 100 + 8;
                    else { fprintf(stderr, "bad sgr %d\n", v); exit(2); } }
            } else { fprintf(stderr, "bad csi %c\n", f); exit(2); }
        } else if (b == '\r') { vc = (vc >= lm) ? lm : 0; wrap = 0; i++; }
        else if (b == '\n') { vr++; if (vr >= H) { fprintf(stderr, "LF scrolled\n"); exit(2);} i++; }
        else if (b == ' ') { put(' ', 0); i++; }
#if DISPLAY_OCTANTS
        else if (b == 0xE2 || b == 0xF0) {
            int len = (b == 0xE2) ? 3 : 4, p, found = -1;
            for (p = 1; p < 256; p++) if (k_oct[p][0] == b && !memcmp(k_oct[p], s + i, len) && (len == 3 || k_oct[p][3] == s[i + 3])) { found = p; break; }
            if (found < 0) { fprintf(stderr, "bad glyph at %d\n", i); exit(2); }
            put('O', (uint8_t)found); i += len;
        }
#endif
        else if (b == 0xE2 && s[i + 1] == 0x96) { put(s[i + 2] == 0x80 ? 'U' : 'L', 0); i += 3; }
        else if (b == 0xE2 && s[i + 1] >= 0xA0 && s[i + 1] <= 0xA3) { put('B', (uint8_t)(((s[i + 1] - 0xA0) << 6) | (s[i + 2] - 0x80))); i += 3; }
        else { fprintf(stderr, "bad byte %02x\n", b); exit(2); }
    }
}
static int cmp(const void *a, const void *b) { return *(int *)a - *(int *)b; }
static int p95(int *v, int n) { if (!n) return 0; qsort(v, n, sizeof(int), cmp); return v[(int)(n * 0.95)]; }

int main(int argc, char **argv)
{
    int frames = argc > 1 ? atoi(argv[1]) : 3000, step = argc > 2 ? atoi(argv[2]) : 1;
    static int all[8000], scr[8000]; int na = 0, ns = 0; long tot = 0, totscr = 0;
    uint8_t pad_prev = 0;
#ifdef NATIVE_TEST
    g_native = true; ppu_native_enter();
#endif
    nes_bus_init(k_rom_prg, ROM_PRG_SIZE, k_rom_chr, ROM_VERT_MIRROR != 0);
    cpu6502_reset();
    display_init(); decode(g_stream, g_n); g_n = 0;   /* the init string sets the margins */
    const char *init = "\x1b[2J"; decode((const uint8_t *)init, 4);
    uint8_t px_prev = 0, last_x = 0; int bad = 0;
    for (int f = 0; f < frames; f++) {
        uint8_t pad = 0;
        if (f >= 100 && f < 104) pad |= NES_BTN_START;
        if (f >= 180) pad |= NES_BTN_RIGHT;
        if (f >= 180 && (f % 50) < 20) pad |= NES_BTN_A;
        if (f >= 400 && (f % 90) < 30) pad |= NES_BTN_B;
        if (f >= 1500 && f < 1530) pad = NES_BTN_LEFT;   /* some leftward scroll */
        nes_bus_set_pad1(pad);
        ppu_exit_vblank();
        uint16_t cyc = cpu6502_run(3500u);
        ppu_set_sprite0_hit();
        if (cyc < 29780u - 2273u) (void)cpu6502_run((uint16_t)(29780u - 2273u - cyc));
        if (ppu_enter_vblank()) cpu6502_nmi();
        (void)cpu6502_run(2273u);
        if (f % step) continue;
#ifdef NATIVE_TEST
        uint8_t *fb = NAT_FB;
        static uint8_t lf[N_FB_SIZE];
#else
        static uint8_t fb[FB_SIZE];
#endif
        ppu_render_frame(fb);
        frame_hint_t h; ppu_frame_hint(&h);
#ifdef NATIVE_TEST
        for (int y = 0; y < 240; y++) for (int c = 0; c < 128; c++) { int sc = (c + h.roff[y >> 2]) & 127; lf[y * 256 + c * 2] = fb[y * 256 + sc * 2]; lf[y * 256 + c * 2 + 1] = fb[y * 256 + sc * 2 + 1]; }
#elif DISPLAY_OCTANTS
        static uint8_t lf[FB_SIZE];
        for (int y = 0; y < 120; y++) for (int c = 0; c < 64; c++) { int sc = (c + (h.roff ? h.roff[y >> 2] : 0)) & 63; lf[y * 128 + c * 2] = fb[y * 128 + sc * 2]; lf[y * 128 + c * 2 + 1] = fb[y * 128 + sc * 2 + 1]; }
#endif
#ifdef NATIVE_TEST
        if (getenv("CHECKFULL") && (f % 7) == 0) {   /* the incremental framebuffer must equal a full redraw */
            static uint8_t lf2[N_FB_SIZE];
            host_force_full(); ppu_render_frame(fb); ppu_frame_hint(&h);
            for (int y = 0; y < 240; y++) for (int c = 0; c < 128; c++) { int sc = (c + h.roff[y >> 2]) & 127; lf2[y * 256 + c * 2] = fb[y * 256 + sc * 2]; lf2[y * 256 + c * 2 + 1] = fb[y * 256 + sc * 2 + 1]; }
            for (int i = 0; i < 61440; i++) if ((lf[i] & 0xBF) != (lf2[i] & 0xBF) && ((lf[i] ^ lf2[i]) & 0x3F)) { if (bad++ < 5) fprintf(stderr, "FB != FULL f%d px %d,%d\n", f, i % 256, i / 256); break; }
        }
#endif
        g_n = 0; display_present(fb, &h);
        decode(g_stream, g_n);
        if (getenv("DUMP")) { FILE *df = fopen(getenv("DUMP"), f == 0 ? "wb" : "ab"); fwrite(g_stream, 1, g_n, df); fclose(df); }   /* whole stream, for tools/capture.py */
        for (int r = 0; r < H; r++) for (int c = PW; c < W; c++)
            if ((g_ch[r][c] != 0 && g_ch[r][c] != ' ') || g_dots[r][c] != 0) { if (bad++ < 5) fprintf(stderr, "JUNK past the picture f%d r%d c%d\n", f, r, c); }
#if DISPLAY_OCTANTS
        for (int r = 0; r < H; r++) for (int c = 0; c < PW; c++) {
            uint8_t fg, bg, m;
#ifdef NATIVE_TEST
            cell_reduce_n(&lf[r * 4 * 256 + c * 2], &fg, &bg, &m);
#else
            cell_reduce(&lf[r * 4 * 128 + c * 2], &fg, &bg, &m);
#endif
            int ok = 1;
            for (int i = 0; i < 8; i++) {
                uint8_t want = (m >> i) & 1 ? fg : bg, got;
                if (g_ch[r][c] == 'O') got = (g_dots[r][c] >> i) & 1 ? g_fg[r][c] : g_bg[r][c]; else got = g_bg[r][c];
                if (g_ch[r][c] != 'O' && g_ch[r][c] != ' ') ok = 0;
                if (got != want) ok = 0;
            }
            if (!ok && bad++ < 5) fprintf(stderr, "MISMATCH f%d r%d c%d\n", f, r, c);
        }
#else
        for (int r = 0; r < H; r++) for (int c = 0; c < PW; c++) {
            uint8_t t = k_nes_to_ansi[fb[(2 * r) * 64 + c] & 63], b = k_nes_to_ansi[fb[(2 * r + 1) * 64 + c] & 63];
            int ok;
            if (r < h.hud_rows) {
                uint16_t col = h.hud_col[r * 64 + c]; uint8_t fa = k_nes_to_ansi[col & 63], ba = k_nes_to_ansi[(col >> 8) & 63], dt = h.hud_dots[r * 64 + c];
                if (dt == 0 || fa == ba) ok = g_ch[r][c] == ' ' && g_bg[r][c] == ba;
                else ok = g_ch[r][c] == 'B' && g_fg[r][c] == fa && g_bg[r][c] == ba && g_dots[r][c] == dt;
                if (!ok && bad++ < 5) fprintf(stderr, "HUD MISMATCH f%d r%d c%d\n", f, r, c);
                continue;
            }
            if (t == b) ok = (g_bg[r][c] == t) && (g_ch[r][c] == ' ' || g_fg[r][c] == t || 1) && (g_ch[r][c] == ' ');
            else if (g_ch[r][c] == 'U') ok = g_fg[r][c] == t && g_bg[r][c] == b;
            else ok = (g_ch[r][c] == 'L') && g_bg[r][c] == t && g_fg[r][c] == b;
            if (!ok && bad++ < 5) fprintf(stderr, "MISMATCH f%d r%d c%d\n", f, r, c);
        }
#endif
        if (getenv("FBHASH")) { uint32_t hh = 2166136261u; for (int i = 0; i < (int)sizeof lf; i++) hh = (hh ^ (lf[i] & 63)) * 16777619u; printf("%d %08x" "\n", f, hh); }
#ifdef NAT_COUNT
        { extern unsigned long g_cnt_draw, g_cnt_spr_rows, g_cnt_spr_px, g_cnt_cell; static unsigned long ad, asr, asp, ac; static int nfr;
          ad += g_cnt_draw; asr += g_cnt_spr_rows; asp += g_cnt_spr_px; ac += g_cnt_cell; g_cnt_draw = g_cnt_spr_rows = g_cnt_spr_px = g_cnt_cell = 0; nfr++;
          if (f == frames - 1 || (f + step) >= frames) printf("per picture: bg cells drawn %lu, cells reduced %lu, sprite rows %lu, sprite pixels %lu\n", ad / nfr, ac / nfr, asr / nfr, asp / nfr); }
#endif
        all[na++] = g_n; tot += g_n;
        if (f > 180 && (h.x_split != last_x)) { scr[ns++] = g_n; totscr += g_n; }
        last_x = h.x_split;
    }
    printf("step %d: presented %d, mismatches %d, avg %ld B/f, p95 %d; scrolling: %d frames avg %ld p95 %d\n",
           step, na, bad, tot / na, p95(all, na), ns, ns ? totscr / ns : 0, p95(scr, ns));
    return bad != 0;
}
