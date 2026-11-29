#include "nes/display.h"
#include "nes/native.h"
#include "drivers/msp430/uart.h"
#include <string.h>

/* ANSI_256 = 1: NES colour -> xterm 256-colour index (16..254, nearest in CIE Lab; see tools/gen_palette.py),
 * sent as ESC[38;5;Nm / ESC[48;5;Nm. 0: 16 ANSI colours. */
#ifndef ANSI_256
#define ANSI_256 1
#endif
#if ANSI_256
static const uint8_t k_nes_to_ansi[64] = {
   240, 17, 18, 18, 53, 89, 52, 52,235, 22, 22, 22,236, 16, 16, 16,
   246, 26, 20, 56, 91,125, 88, 94, 58, 22, 28, 22, 23, 16, 16, 16,
   254, 75,105,134,207,205,167,172,142,112, 76, 42, 38,237, 16, 16,
   254,153,146,182,219,218,181,180,186,149,150,115,152,247, 16, 16
};
#else
/* Map 64 NES palette indices -> ANSI 16-color index (0..7 normal, 8..15 bright) */
static const uint8_t k_nes_to_ansi[64] = {
    7, 4, 4, 5, 5, 1, 1, 3, 3, 2, 2, 2, 6, 0, 0, 0,
    7, 6, 4, 5, 5, 1, 1, 3, 3, 2, 2, 2, 6, 0, 0, 0,
   15,14,12,13,13, 9, 9,11,11,10,10,10,14, 8, 0, 0,
   15,14,12,13,13, 9, 9,11,11,10,10,10,14, 7, 0, 0
};
#endif

/* Previous frame in FRAM for cell-level diffing: what the terminal shows */
/* One word per cell: ANSI top colour | bottom colour << 8; 0xFFFF = unknown (never a real pair) */
#pragma PERSISTENT(s_prev)
static uint16_t s_prev[DISP_W * (DISP_H / 2u)] = { 0 };
/* Braille dots last sent to the first HUD_MAX_ROWS rows (0 = a plain half-block cell) */
#pragma PERSISTENT(s_prev_d)
static uint8_t s_prev_d[HUD_MAX_ROWS * DISP_W] = { 0 };
#pragma PERSISTENT(s_tx_scratch)
static char s_tx_scratch[256] = { 0 };
static uint32_t s_tx_bytes;

/* What the terminal currently has set (kept across frames) */
static uint8_t      s_cur_fg = 0xFFu;   /* SGR colours; 0xFF = unknown */
static uint8_t      s_cur_bg = 0xFFu;
static uint8_t      s_cr;               /* cursor row */
static uint8_t      s_cc;               /* cursor column; DISP_W = wrap pending after the last column */
static frame_hint_t s_hint;
static bool         s_have_hint;
static uint8_t      s_frame_n;
static uint16_t     s_pos;

#define MAX_SHIFT 16

#if DISPLAY_NATIVE
#define CUR_W (g_native ? N_W : DISP_W)    /* terminal columns of the picture in the current mode */
#else
#define CUR_W DISP_W
#endif

static void send(uint16_t n)
{
    uart_write_all(UART_A0, s_tx_scratch, n);
    s_tx_bytes += n;
}

bool display_ready(void)
{
    return uart_tx_idle(UART_A0);
}

uint32_t display_tx_bytes(void)
{
    return s_tx_bytes;
}

static void emit(char ch) { s_tx_scratch[s_pos++] = ch; }

static uint8_t digits(uint8_t v) { return (v >= 100u) ? 3u : ((v >= 10u) ? 2u : 1u); }

static void emit_num(uint8_t v)
{
    if (v >= 100u) { emit((char)('0' + (v / 100u))); v %= 100u; emit((char)('0' + (v / 10u))); }
    else if (v >= 10u) { emit((char)('0' + (v / 10u))); }
    emit((char)('0' + (v % 10u)));
}

/* ESC [ n final, with the parameter omitted when it is 1 (the default) */
static void emit_csi_n(uint8_t n, char fin)
{
    emit('\x1b'); emit('[');
    if (n > 1u) { emit_num(n); }
    emit(fin);
}

static void flush_if_needed(void)
{
    if (s_pos >= (uint16_t)(sizeof(s_tx_scratch) - 48u))
    {
        send(s_pos);
        s_pos = 0u;
    }
}

/* Cheapest way to put the cursor at (r, c); will_print = a character is printed next */
static void move_to(uint8_t r, uint8_t c, bool will_print)
{
    uint8_t best = (uint8_t)(4u + digits((uint8_t)(r + 1u)) + digits((uint8_t)(c + 1u)));
    uint8_t mode = 0u;   /* 0 CUP, 1 CUF, 2 CR, 3 CR/LF */

    if (r == s_cr)
    {
        if ((c == s_cc) && (s_cc < CUR_W)) { return; }
        if ((c > s_cc) && (s_cc < CUR_W))
        {
            uint8_t g = (uint8_t)(c - s_cc);
            uint8_t cost = (uint8_t)(3u + ((g > 1u) ? digits(g) : 0u));
            if (cost < best) { best = cost; mode = 1u; }
        }
        if ((c == 0u) && (best > 1u)) { best = 1u; mode = 2u; }
    }
    else if ((r > s_cr) && (c == 0u))
    {
        uint8_t dr = (uint8_t)(r - s_cr);
        /* No reliance on autowrap: the terminal may be wider than DISP_W columns */
        uint8_t cost = (uint8_t)(dr + ((s_cc != 0u) ? 1u : 0u));
        if (cost < best) { best = cost; mode = 3u; }
    }

    switch (mode)
    {
    case 0u:
        emit('\x1b'); emit('[');
        emit_num((uint8_t)(r + 1u)); emit(';'); emit_num((uint8_t)(c + 1u)); emit('H');
        break;
    case 1u: emit_csi_n((uint8_t)(c - s_cc), 'C'); break;
    case 2u: emit('\r'); break;
    case 3u:
    {
        uint8_t i;
        if (s_cc != 0u) { emit('\r'); }
        for (i = s_cr; i < r; i++) { emit('\n'); }
        break;
    }
    default: break;
    }
    s_cr = r;
    s_cc = c;
}

/* Scroll row r right by n cells (new content enters at the left). The last n cells are deleted first,
 * so nothing is pushed past column DISP_W when the terminal is wider than the picture. */
static void emit_ich(uint8_t r, uint8_t n)
{
    move_to(r, (uint8_t)(CUR_W - n), false);
    emit_csi_n(n, 'P');
    emit('\r');
    emit_csi_n(n, '@');
    s_cc = 0u;
}

#if ANSI_256
static void emit_sgr(bool has_fg, uint8_t fg, bool has_bg, uint8_t bg)
{
    emit(''); emit('[');
    if (has_fg) { emit('3'); emit('8'); emit(';'); emit('5'); emit(';'); emit_num(fg); }
    if (has_fg && has_bg) { emit(';'); }
    if (has_bg) { emit('4'); emit('8'); emit(';'); emit('5'); emit(';'); emit_num(bg); }
    emit('m');
}
#else
static void emit_sgr(bool has_fg, uint8_t fg, bool has_bg, uint8_t bg)
{
    emit('\x1b'); emit('[');
    if (has_fg) { emit_num((fg < 8u) ? (uint8_t)(30u + fg) : (uint8_t)(82u + fg)); }
    if (has_fg && has_bg) { emit(';'); }
    if (has_bg) { emit_num((bg < 8u) ? (uint8_t)(40u + bg) : (uint8_t)(92u + bg)); }
    emit('m');
}
#endif

#if DISPLAY_OCTANTS
#include "nes/octants.h"
#include "nes/render_oct.inc"
#if DISPLAY_NATIVE
#include "nes/render_nat.inc"
#endif
#else
static void emit_cell_char(uint8_t t, uint8_t b)
{
    if (t == b)
    {
        /* Same colour top and bottom: a space on that background */
        if (s_cur_bg != t) { emit_sgr(false, 0u, true, t); s_cur_bg = t; }
        emit(' ');
    }
    else if ((s_cur_fg == b) && (s_cur_bg == t))
    {
        /* Colours already swapped: lower half block U+2584, no SGR */
        emit('\xE2'); emit('\x96'); emit('\x84');
    }
    else
    {
        bool nf = (s_cur_fg != t);
        bool nb = (s_cur_bg != b);
        if (nf || nb) { emit_sgr(nf, t, nb, b); s_cur_fg = t; s_cur_bg = b; }
        emit('\xE2'); emit('\x96'); emit('\x80');   /* U+2580 upper half block */
    }
    s_cc++;
}

/* Braille cell U+2800 + dots: lit dots in the foreground colour */
static void emit_braille(uint8_t fg, uint8_t bg, uint8_t dots)
{
    bool nf = (s_cur_fg != fg);
    bool nb = (s_cur_bg != bg);
    if (nf || nb) { emit_sgr(nf, fg, nb, bg); s_cur_fg = fg; s_cur_bg = bg; }
    emit('\xE2'); emit((char)(0xA0u | (dots >> 6))); emit((char)(0x80u | (dots & 0x3Fu)));
    s_cc++;
}

void display_init(void)
{
    memset(s_prev, 0xFF, sizeof(s_prev));
    memset(s_prev_d, 0xFF, sizeof(s_prev_d));
    const char *init = "\x1b[0m\x1b[?69h\x1b[1;64s\x1b[2J\x1b[H\x1b[?25l";
    uart_write_all(UART_A0, init, (uint16_t)strlen(init));
    s_cur_fg = 0xFFu; s_cur_bg = 0xFFu;
    s_cr = 0u; s_cc = 0u;
    s_have_hint = false;
    s_frame_n = 0u;
}

/* Cells the row moved since the last presented frame: >0 = content moves left (DCH) */
static int8_t row_shift(uint8_t r, const frame_hint_t *h)
{
    uint8_t y0 = (uint8_t)(r * 2u), y1 = (uint8_t)(y0 + 1u);
    uint8_t xn0 = (y0 < h->split_row) ? h->x_top : h->x_split;
    uint8_t xn1 = (y1 < h->split_row) ? h->x_top : h->x_split;
    uint8_t xp0 = (y0 < s_hint.split_row) ? s_hint.x_top : s_hint.x_split;
    uint8_t xp1 = (y1 < s_hint.split_row) ? s_hint.x_top : s_hint.x_split;
    int8_t  d;
    if ((xn0 != xn1) || (xp0 != xp1)) { return 0; }
    d = (int8_t)((xn0 - xp0) & 0x7F);
    if (d > 64) { d = (int8_t)(d - 128); }
    return ((d > MAX_SHIFT) || (d < -MAX_SHIFT)) ? 0 : d;
}

void display_present(const uint8_t *fb, const frame_hint_t *hint)
{
    uint8_t  r, c;
    uint16_t nw[DISP_W];
    uint8_t  nd[DISP_W];
    bool     can_shift = (hint != 0) && s_have_hint && (hint->y == s_hint.y);
    uint8_t  resync_row = 0xFFu;

    s_pos = 0u;
    /* Safety net: re-send one row every 16th frame, so line noise can't leave stale cells for long */
    if ((s_frame_n & 15u) == 0u) { resync_row = (uint8_t)((s_frame_n >> 4) % (DISP_H / 2u)); }
    s_frame_n++;

    for (r = 0u; r < (DISP_H / 2u); r++)
    {
        const uint8_t *ft = &fb[(uint16_t)((uint16_t)(r * 2u) * DISP_W)];
        const uint8_t *fbm = ft + DISP_W;
        uint16_t *pw = &s_prev[(uint16_t)((uint16_t)r * DISP_W)];
        uint8_t  n0 = 0u;
        int8_t   d  = can_shift ? row_shift(r, hint) : 0;
        uint8_t *pd = (r < HUD_MAX_ROWS) ? &s_prev_d[(uint16_t)((uint16_t)r * DISP_W)] : 0;
        bool     hud = (hint != 0) && (r < hint->hud_rows);

        if (r == resync_row) { memset(pw, 0xFF, DISP_W * 2u); }
        if (hud) { d = 0; }

        for (c = 0u; c < DISP_W; c++)
        {
            uint16_t w;
            uint8_t  dt = 0u;
            if (hud)
            {
                uint16_t col = hint->hud_col[(uint16_t)r * DISP_W + c];
                uint8_t  fa  = k_nes_to_ansi[col & 0x3Fu];
                uint8_t  ba  = k_nes_to_ansi[(col >> 8) & 0x3Fu];
                dt = hint->hud_dots[(uint16_t)r * DISP_W + c];
                if ((dt == 0u) || (fa == ba)) { dt = 0u; fa = ba; }
                w = (uint16_t)(fa | ((uint16_t)ba << 8));
            }
            else
            {
                w = (uint16_t)(k_nes_to_ansi[ft[c] & 0x3Fu] | ((uint16_t)k_nes_to_ansi[fbm[c] & 0x3Fu] << 8));
            }
            nw[c] = w;
            nd[c] = dt;
            n0 += (uint8_t)((pw[c] != w) || ((pd != 0) && (pd[c] != dt)));
        }

        if (n0 == 0u) { continue; }   /* row unchanged: nothing to shift or send */

        if ((d != 0) && (n0 > 2u))
        {
            uint8_t n  = (uint8_t)((d > 0) ? d : -d);
            uint8_t n1 = n;   /* the cells shifted in are always redrawn */
            if (d > 0)
            {
                for (c = 0u; c < (uint8_t)(DISP_W - n); c++) { n1 += (uint8_t)(pw[c + n] != nw[c]); }
            }
            else
            {
                for (c = n; c < DISP_W; c++) { n1 += (uint8_t)(pw[c - n] != nw[c]); }
            }
            if ((uint8_t)(n1 + 2u) < n0)
            {
                flush_if_needed();
                move_to(r, 0u, false);
                if (d > 0)
                {
                    emit_csi_n(n, 'P');
                    memmove(pw, pw + n, (size_t)(DISP_W - n) * 2u);
                    memset(pw + (DISP_W - n), 0xFF, (size_t)n * 2u);
                }
                else
                {
                    emit_ich(r, n);
                    memmove(pw + n, pw, (size_t)(DISP_W - n) * 2u);
                    memset(pw, 0xFF, (size_t)n * 2u);
                }
            }
        }

        for (c = 0u; c < DISP_W; c++)
        {
            uint16_t w = nw[c];
            if ((pw[c] == w) && ((pd == 0) || (pd[c] == nd[c]))) { continue; }
            pw[c] = w;
            if (pd != 0) { pd[c] = nd[c]; }
            flush_if_needed();
            move_to(r, c, true);
            if (nd[c] != 0u) { emit_braille((uint8_t)w, (uint8_t)(w >> 8), nd[c]); }
            else             { emit_cell_char((uint8_t)w, (uint8_t)(w >> 8)); }
        }
    }

    if (hint != 0) { s_hint = *hint; s_have_hint = true; } else { s_have_hint = false; }
    if (s_pos > 0u) { send(s_pos); }
}
#endif
