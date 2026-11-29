/* Octant encoder (included by render_ansi.c when DISPLAY_OCTANTS). The framebuffer is 128x120 dots (NES palette
 * index per dot); a terminal cell is 2x4 dots, drawn as a space or an octant glyph in two colours. */
#define DOT_W 128u
#if DISPLAY_NATIVE
static void display_init_n(void);
static void display_present_n(const uint8_t *fb, const frame_hint_t *hint);
#endif
#ifdef PPU_PROF
#include "drivers/msp430/timer.h"
uint32_t disp_prof_red;
uint16_t disp_prof_cells, disp_prof_rows, disp_prof_fast, disp_prof_emit;
#endif

#pragma PERSISTENT(s_prev_m)
static uint8_t s_prev_m[DISP_W * DISP_ROWS] = { 0 };    /* octant pattern last sent per cell (0xFF = unknown) */
#pragma PERSISTENT(s_poff)
static uint8_t s_poff[DISP_ROWS] = { 0 };               /* prev ring offset: terminal column c is at (c + s_poff[r]) & 63 */
static bool    s_force;                                 /* compute every row, whatever the hint says */

/* Reduce the 2x4 dots at p to (fg, bg, pattern) in xterm/ANSI colours; bit i of the pattern = dot i (row-major)
 * shows fg. Cells with more than two colours keep the two most frequent and snap the others to the nearer one. */
static void cell_reduce(const uint8_t *p, uint8_t *fgp, uint8_t *bgp, uint8_t *maskp)
{
    uint8_t a[8], i;
    uint8_t bg, fg, mask = 0u;
    bool    many = false;
    {   /* uniform cell (sky, ground fill): one colour, no pattern */
        const uint16_t *w = (const uint16_t *)p;
        uint16_t w0 = (uint16_t)(w[0] & 0x3F3Fu);
        if (((uint8_t)w0 == (uint8_t)(w0 >> 8)) && ((w[DOT_W / 2u] & 0x3F3Fu) == w0) &&
            ((w[DOT_W] & 0x3F3Fu) == w0) && ((w[3u * DOT_W / 2u] & 0x3F3Fu) == w0))
        {
            bg = k_nes_to_ansi[(uint8_t)w0];
            *fgp = bg; *bgp = bg; *maskp = 0u;
            return;
        }
    }

    a[0] = (uint8_t)(p[0] & 63u);           a[1] = (uint8_t)(p[1] & 63u);
    a[2] = (uint8_t)(p[DOT_W] & 63u);       a[3] = (uint8_t)(p[DOT_W + 1u] & 63u);
    a[4] = (uint8_t)(p[2u * DOT_W] & 63u);  a[5] = (uint8_t)(p[2u * DOT_W + 1u] & 63u);
    a[6] = (uint8_t)(p[3u * DOT_W] & 63u);  a[7] = (uint8_t)(p[3u * DOT_W + 1u] & 63u);
    bg = a[0]; fg = bg;
    for (i = 1u; i < 8u; i++)
    {
        if (a[i] != bg)
        {
            if (fg == bg) { fg = a[i]; }
            if (a[i] == fg) { mask |= (uint8_t)(1u << i); } else { many = true; }
        }
    }
    if (many)
    {
        uint8_t col[8], cnt[8], nc = 0u, j, b1 = 0u, b2;
        uint8_t ca, cb;
        for (i = 0u; i < 8u; i++)
        {
            for (j = 0u; j < nc; j++) { if (col[j] == a[i]) { break; } }
            if (j == nc) { col[nc] = a[i]; cnt[nc] = 0u; nc++; }
            cnt[j]++;
        }
        for (j = 1u; j < nc; j++) { if (cnt[j] > cnt[b1]) { b1 = j; } }
        b2 = (b1 == 0u) ? 1u : 0u;
        for (j = 0u; j < nc; j++) { if ((j != b1) && (cnt[j] > cnt[b2])) { b2 = j; } }
        ca = col[b1]; cb = col[b2];
        mask = 0u;
        {
            uint8_t sn[8], sbg;
            for (i = 0u; i < 8u; i++)
            {
                if ((a[i] == ca) || (a[i] == cb)) { sn[i] = a[i]; }
                else
                {
                    int16_t da = 0, db = 0;
                    for (j = 0u; j < 3u; j++)
                    {
                        int16_t x = (int16_t)k_nes_rgb[a[i]][j];
                        int16_t u = (int16_t)(x - (int16_t)k_nes_rgb[ca][j]);
                        int16_t v = (int16_t)(x - (int16_t)k_nes_rgb[cb][j]);
                        da = (int16_t)(da + ((u < 0) ? -u : u));
                        db = (int16_t)(db + ((v < 0) ? -v : v));
                    }
                    sn[i] = (db < da) ? cb : ca;
                }
            }
            sbg = sn[0];
            fg = (sbg == ca) ? cb : ca;
            bg = sbg;
            for (i = 1u; i < 8u; i++) { if (sn[i] != bg) { mask |= (uint8_t)(1u << i); } }
        }
    }
    fg = k_nes_to_ansi[fg];
    bg = k_nes_to_ansi[bg];
    if (fg == bg) { mask = 0u; }
    if (mask == 0xFFu) { bg = fg; mask = 0u; }
    else if (mask != 0u) { mask = k_oct_snap[mask]; }
    if (mask == 0u) { fg = bg; }
    *fgp = fg; *bgp = bg; *maskp = mask;
}

static void emit_glyph(uint8_t mask)
{
    const uint8_t *g = k_oct[mask];
    uint8_t n = (g[0] < 0x80u) ? 1u : ((g[0] == 0xE2u) ? 3u : 4u), i;
    for (i = 0u; i < n; i++) { emit((char)g[i]); }
}

static void emit_oct(uint8_t fg, uint8_t bg, uint8_t mask)
{
    if (mask == 0u)
    {
        if (s_cur_bg != bg) { emit_sgr(false, 0u, true, bg); s_cur_bg = bg; }
        emit(' ');
    }
    else
    {
        uint8_t inv = (uint8_t)~mask;
        uint8_t ca  = (uint8_t)((s_cur_fg != fg) + (s_cur_bg != bg));
        uint8_t cb  = (uint8_t)((s_cur_fg != bg) + (s_cur_bg != fg));
        bool    nf, nb;
        if ((cb < ca) && (k_oct[inv][0] != 0u))   /* the swapped colours are already set: draw the complement */
        {
            uint8_t t = fg; fg = bg; bg = t; mask = inv;
        }
        nf = (s_cur_fg != fg);
        nb = (s_cur_bg != bg);
        if (nf || nb) { emit_sgr(nf, fg, nb, bg); s_cur_fg = fg; s_cur_bg = bg; }
        emit_glyph(mask);
    }
    s_cc++;
}

void display_init(void)
{
#if DISPLAY_NATIVE
    if (g_native) { display_init_n(); return; }
#endif
    memset(s_prev, 0xFF, sizeof(s_prev));
    memset(s_prev_m, 0xFF, sizeof(s_prev_m));
    memset(s_poff, 0, sizeof(s_poff));
    /* margins 1-64 (DECLRMM + DECSLRM): a wider terminal's DCH/ICH then stay inside the picture; PuTTY ignores both */
    const char *init = "\x1b[0m\x1b[?69h\x1b[1;64s\x1b[2J\x1b[H\x1b[?25l";
    uart_write_all(UART_A0, init, (uint16_t)strlen(init));
    s_cur_fg = 0xFFu; s_cur_bg = 0xFFu;
    s_cr = 0u; s_cc = 0u;
    s_have_hint = false;
    s_frame_n = 0u;
    s_force = true;
}

/* Cells the row moved since the last presented frame: >0 = content moves left (DCH) */
static int8_t row_shift(uint8_t r, const frame_hint_t *h)
{
    uint8_t xn = (r < h->split_row) ? h->x_top : h->x_split;
    uint8_t xp = (r < s_hint.split_row) ? s_hint.x_top : s_hint.x_split;
    int8_t  d  = (int8_t)((xn - xp) & 0x7F);
    if (d > 64) { d = (int8_t)(d - 128); }
    return ((d > MAX_SHIFT) || (d < -MAX_SHIFT)) ? 0 : d;
}

void display_present(const uint8_t *fb, const frame_hint_t *hint)
{
#if DISPLAY_NATIVE
    if (g_native) { display_present_n(fb, hint); return; }
#endif
    uint8_t  r, c;
    uint16_t nw[DISP_W];
    uint8_t  nm[DISP_W];
    bool     can_shift = (hint != 0) && s_have_hint && (hint->y == s_hint.y);
    uint8_t  resync_row = 0xFFu;

    s_pos = 0u;
    /* Safety net: re-send one row every 16th frame, so line noise can't leave stale cells for long */
    if ((s_frame_n & 15u) == 0u) { resync_row = (uint8_t)((s_frame_n >> 4) % DISP_ROWS); }
    s_frame_n++;

    for (r = 0u; r < DISP_ROWS; r++)
    {
        const uint8_t *fr = &fb[(uint16_t)r * (4u * DOT_W)];
        uint8_t   ro = (hint != 0 && hint->roff != 0) ? hint->roff[r] : 0u;
        uint8_t   po = s_poff[r];
        uint16_t *pw = &s_prev[(uint16_t)((uint16_t)r * DISP_W)];
        uint8_t  *pm = &s_prev_m[(uint16_t)((uint16_t)r * DISP_W)];
        uint8_t   n0 = 0u;
        int8_t    d  = 0;

        if (r == resync_row) { memset(pw, 0xFF, DISP_W * 2u); memset(pm, 0xFF, DISP_W); po = 0u; s_poff[r] = 0u; }
        if (can_shift) { d = row_shift(r, hint); }

        if (!s_force && (r != resync_row) && (hint != 0) && (hint->plan != 0))
        {
            int8_t pl = hint->plan[r];
            if ((pl == 0) && (hint->dused[r] == 0u)) { continue; }
            if ((pl == 0) || ((d != 0) && (pl == d)))
            {
                /* Nothing but a pure scroll and sprite cells changed in this row: the terminal shifts the old cells,
                 * only the |d| cells that scroll in and the flagged cells are computed and sent. */
#ifdef PPU_PROF
                uint32_t tp0 = timer_cyc_now();
#endif
                const uint8_t *fl = &hint->dirc[(uint16_t)r * DISP_W];
                uint8_t n  = (uint8_t)((pl > 0) ? pl : -pl);
                uint8_t c0 = (pl > 0) ? (uint8_t)(DISP_W - n) : 0u;
                if (pl != 0)
                {
                    flush_if_needed();
                    move_to(r, 0u, false);
                    if (pl > 0) { emit_csi_n(n, 'P'); } else { emit_ich(r, n); }
                    po = (uint8_t)((uint8_t)(po + (uint8_t)pl) & 63u);   /* the old cells slide along; no data moves */
                    s_poff[r] = po;
                    for (c = c0; c < (uint8_t)(c0 + n); c++) { pw[(uint8_t)(c + po) & 63u] = 0xFFFFu; pm[(uint8_t)(c + po) & 63u] = 0xFFu; }
                }
                {
                    bool scan = (hint->dused[r] != 0u);   /* only sprite / tile rows have flags to look at */
                    uint8_t cend = scan ? (uint8_t)DISP_W : (uint8_t)(c0 + n);
                    for (c = scan ? 0u : c0; c < cend; c++)
                {
                    uint8_t fg, bg, m;
                    uint8_t pi = (uint8_t)(c + po) & 63u;
                    if (scan && (fl[c] == 0u) && ((uint8_t)(c - c0) >= n)) { continue; }
#ifdef PPU_PROF
                    disp_prof_cells++;
#endif
                    cell_reduce(&fr[((uint8_t)(c + ro) & 63u) << 1], &fg, &bg, &m);
                    {
                        uint16_t w = (uint16_t)(fg | ((uint16_t)bg << 8));
                        if ((pw[pi] == w) && (pm[pi] == m)) { continue; }
                        pw[pi] = w;
                        pm[pi] = m;
                    }
                    flush_if_needed();
                    move_to(r, c, true);
                    emit_oct(fg, bg, m);
                }
                }
#ifdef PPU_PROF
                disp_prof_fast = (uint16_t)(disp_prof_fast + (uint16_t)((timer_cyc_now() - tp0) / 16u / 8u));
#endif
                continue;
            }
        }

        if (po != 0u)    /* back to plain column order before the generic path */
        {
            for (c = 0u; c < DISP_W; c++) { nw[c] = pw[(uint8_t)(c + po) & 63u]; nm[c] = pm[(uint8_t)(c + po) & 63u]; }
            for (c = 0u; c < DISP_W; c++) { pw[c] = nw[c]; pm[c] = nm[c]; }
            s_poff[r] = 0u;
        }

        for (c = 0u; c < DISP_W; c++)
        {
            uint8_t fg, bg, m;
#ifdef PPU_PROF
            uint32_t tq = timer_cyc_now();
#endif
            cell_reduce(&fr[((uint8_t)(c + ro) & 63u) << 1], &fg, &bg, &m);
#ifdef PPU_PROF
            disp_prof_red += timer_cyc_now() - tq; disp_prof_cells++;
#endif
            nw[c] = (uint16_t)(fg | ((uint16_t)bg << 8));
            nm[c] = m;
            n0 += (uint8_t)((pw[c] != nw[c]) || (pm[c] != m));
        }

        if (n0 == 0u) { continue; }
#ifdef PPU_PROF
        disp_prof_rows++;
#endif

        if ((d != 0) && (n0 > 2u))
        {
            uint8_t n  = (uint8_t)((d > 0) ? d : -d);
            uint8_t n1 = n;   /* the cells shifted in are always redrawn */
            if (d > 0)
            {
                for (c = 0u; c < (uint8_t)(DISP_W - n); c++) { n1 += (uint8_t)((pw[c + n] != nw[c]) || (pm[c + n] != nm[c])); }
            }
            else
            {
                for (c = n; c < DISP_W; c++) { n1 += (uint8_t)((pw[c - n] != nw[c]) || (pm[c - n] != nm[c])); }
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
                    memmove(pm, pm + n, (size_t)(DISP_W - n));
                    memset(pm + (DISP_W - n), 0xFF, n);
                }
                else
                {
                    emit_ich(r, n);
                    memmove(pw + n, pw, (size_t)(DISP_W - n) * 2u);
                    memset(pw, 0xFF, (size_t)n * 2u);
                    memmove(pm + n, pm, (size_t)(DISP_W - n));
                    memset(pm, 0xFF, n);
                }
            }
        }

        for (c = 0u; c < DISP_W; c++)
        {
            uint16_t w = nw[c];
            if ((pw[c] == w) && (pm[c] == nm[c])) { continue; }
            pw[c] = w;
            pm[c] = nm[c];
            flush_if_needed();
            move_to(r, c, true);
#ifdef PPU_PROF
            disp_prof_emit++;
#endif
            emit_oct((uint8_t)w, (uint8_t)(w >> 8), nm[c]);
        }
    }

#ifdef PPU_PROF
    { uint32_t ts = timer_cyc_now();
    if (s_pos > 0u) { send(s_pos); }
    disp_prof_emit = (uint16_t)(disp_prof_emit + (uint16_t)((timer_cyc_now() - ts) / 16u / 8u)); s_pos = 0u; }
#endif
    s_force = false;
    if (hint != 0) { s_hint = *hint; s_have_hint = true; } else { s_have_hint = false; }
    if (s_pos > 0u) { send(s_pos); }
}
