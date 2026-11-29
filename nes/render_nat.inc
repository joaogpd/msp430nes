/* Native encoder (included by render_ansi.c after render_oct.inc, when DISPLAY_NATIVE): the framebuffer is 256x240
 * (a ring of 128 cells of 2x4 pixels per terminal row, 60 rows); each cell is drawn as a space or an octant glyph in
 * two colours, one pixel per octant sub-block. Same scheme as render_oct.inc (diff against what the terminal shows,
 * shift rows with DCH/ICH on a scroll); the previous-cell arrays live in the NAT_MEM block (native.h). */
#ifdef NAT_COUNT
extern unsigned long g_cnt_cell;
#define NAT_CNT(v, n) ((v) += (n))
#else
#define NAT_CNT(v, n) ((void)0)
#endif
#define NAT_MAX_SHIFT 40
#define NAT_RESYNC    ((uint8_t *)(NAT_MEM + 0x188C0UL))   /* row the safety net re-sends next */

/* Reduce the 2x4 pixels at p (rows N_PW apart) to (fg, bg, pattern); see cell_reduce in render_oct.inc */
static void cell_reduce_n(const uint8_t *p, uint8_t *fgp, uint8_t *bgp, uint8_t *maskp)
{
    uint8_t a[8], i;
    uint8_t bg, fg, mask = 0u;
    bool    many = false;
    NAT_CNT(g_cnt_cell, 1u);
    {   /* uniform cell (sky, ground fill): one colour, no pattern */
        const uint16_t *w = (const uint16_t *)p;
        uint16_t w0 = (uint16_t)(w[0] & 0x3F3Fu);
        if (((uint8_t)w0 == (uint8_t)(w0 >> 8)) && ((w[N_PW / 2u] & 0x3F3Fu) == w0) &&
            ((w[N_PW] & 0x3F3Fu) == w0) && ((w[3u * N_PW / 2u] & 0x3F3Fu) == w0))
        {
            bg = k_nes_to_ansi[(uint8_t)w0];
            *fgp = bg; *bgp = bg; *maskp = 0u;
            return;
        }
    }

    a[0] = (uint8_t)(p[0] & 63u);           a[1] = (uint8_t)(p[1] & 63u);
    a[2] = (uint8_t)(p[N_PW] & 63u);        a[3] = (uint8_t)(p[N_PW + 1u] & 63u);
    a[4] = (uint8_t)(p[2u * N_PW] & 63u);   a[5] = (uint8_t)(p[2u * N_PW + 1u] & 63u);
    a[6] = (uint8_t)(p[3u * N_PW] & 63u);   a[7] = (uint8_t)(p[3u * N_PW + 1u] & 63u);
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

/* In FRAM2 (section .const_hi): low FRAM has no room for more constants */
#pragma DATA_SECTION(k_init_n, ".const_hi")
static const char k_init_n[] = "\x1b[0m\x1b[?69h\x1b[1;128s\x1b[2J\x1b[H\x1b[?25l";

static void display_init_n(void)
{
    nat_set((uint8_t *)NAT_PREV, 0xFF, (uint16_t)(N_W * N_ROWS * 2u));
    nat_set(NAT_PREVM, 0xFF, (uint16_t)(N_W * N_ROWS));
    nat_set(NAT_POFF, 0, N_ROWS);
    *NAT_RESYNC = 0u;
    /* margins 1-128: a wider terminal's DCH/ICH then stay inside the picture */
    uart_write_all(UART_A0, k_init_n, (uint16_t)(sizeof(k_init_n) - 1u));
    s_cur_fg = 0xFFu; s_cur_bg = 0xFFu;
    s_cr = 0u; s_cc = 0u;
    s_have_hint = false;
    s_frame_n = 0u;
    s_force = true;
}

/* Cells the row moved since the last presented frame: >0 = content moves left (DCH) */
static int8_t row_shift_n(uint8_t r, const frame_hint_t *h)
{
    uint8_t xn = (r < h->split_row) ? h->x_top : h->x_split;
    uint8_t xp = (r < s_hint.split_row) ? s_hint.x_top : s_hint.x_split;
    int8_t  d  = (int8_t)(uint8_t)(xn - xp);
    return ((d > NAT_MAX_SHIFT) || (d < -NAT_MAX_SHIFT)) ? 0 : d;
}

static void display_present_n(const uint8_t *fb, const frame_hint_t *hint)
{
    uint8_t  r, c;
    uint16_t *nw = NAT_NW;
    uint8_t  *nm = NAT_NM;
    bool     can_shift = (hint != 0) && s_have_hint && (hint->y == s_hint.y);
    uint8_t  resync_row = 0xFFu;

    s_pos = 0u;
    /* Safety net: re-send one row every 16th frame, so line noise can't leave stale cells for long */
    if ((s_frame_n & 15u) == 0u)
    {
        resync_row = *NAT_RESYNC;
        *NAT_RESYNC = (uint8_t)((resync_row + 1u) % N_ROWS);
    }
    s_frame_n++;

    for (r = 0u; r < N_ROWS; r++)
    {
        const uint8_t *fr = &fb[(uint16_t)((uint16_t)r << 10)];
        uint8_t   ro = (hint != 0 && hint->roff != 0) ? hint->roff[r] : 0u;
        uint8_t   po = NAT_POFF[r];
        uint16_t *pw = &NAT_PREV[(uint16_t)((uint16_t)r * N_W)];
        uint8_t  *pm = &NAT_PREVM[(uint16_t)((uint16_t)r * N_W)];
        uint8_t   n0 = 0u;
        int8_t    d  = 0;

        if (r == resync_row) { nat_set((uint8_t *)pw, 0xFF, N_W * 2u); nat_set(pm, 0xFF, N_W); po = 0u; NAT_POFF[r] = 0u; }
        if (can_shift) { d = row_shift_n(r, hint); }

        if (!s_force && (r != resync_row) && (hint != 0) && (hint->plan != 0))
        {
            int8_t pl = hint->plan[r];
            if ((pl == 0) && (hint->dused[r] == 0u)) { continue; }
            if ((pl == 0) || ((d != 0) && (pl == d)))
            {
                /* Nothing but a pure scroll and sprite cells changed in this row: the terminal shifts the old cells,
                 * only the |d| cells that scroll in and the flagged cells are computed and sent. */
                const uint8_t *fl = &hint->dirc[(uint16_t)((uint16_t)r * N_W)];
                uint8_t n  = (uint8_t)((pl > 0) ? pl : -pl);
                uint8_t c0 = (pl > 0) ? (uint8_t)(N_W - n) : 0u;
                if (pl != 0)
                {
                    flush_if_needed();
                    move_to(r, 0u, false);
                    if (pl > 0) { emit_csi_n(n, 'P'); } else { emit_ich(r, n); }
                    po = (uint8_t)((uint8_t)(po + (uint8_t)pl) & 127u);   /* the old cells slide along; no data moves */
                    NAT_POFF[r] = po;
                    for (c = c0; c < (uint8_t)(c0 + n); c++) { pw[(uint8_t)(c + po) & 127u] = 0xFFFFu; pm[(uint8_t)(c + po) & 127u] = 0xFFu; }
                }
                {
                    /* look only at the span of flagged cells (and the cells that scrolled in) */
                    uint8_t lo = (hint->dused[r] != 0u) ? NAT_DLO[r] : 255u;
                    uint8_t hi = (hint->dused[r] != 0u) ? NAT_DHI[r] : 0u;
                    if (pl != 0)
                    {
                        if (c0 < lo) { lo = c0; }
                        if ((uint8_t)(c0 + n - 1u) > hi) { hi = (uint8_t)(c0 + n - 1u); }
                    }
                    for (c = lo; (c <= hi) && (c < N_W); c++)
                    {
                        uint8_t fg, bg, m;
                        uint8_t pi = (uint8_t)(c + po) & 127u;
                        if (((fl[c] & 1u) == 0u) && ((uint8_t)(c - c0) >= n)) { continue; }
                        cell_reduce_n(&fr[((uint8_t)(c + ro) & 127u) << 1], &fg, &bg, &m);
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
                continue;
            }
        }

        if (po != 0u)    /* back to plain column order before the generic path */
        {
            for (c = 0u; c < N_W; c++) { nw[c] = pw[(uint8_t)(c + po) & 127u]; nm[c] = pm[(uint8_t)(c + po) & 127u]; }
            for (c = 0u; c < N_W; c++) { pw[c] = nw[c]; pm[c] = nm[c]; }
            NAT_POFF[r] = 0u;
        }

        for (c = 0u; c < N_W; c++)
        {
            uint8_t fg, bg, m;
            cell_reduce_n(&fr[((uint8_t)(c + ro) & 127u) << 1], &fg, &bg, &m);
            nw[c] = (uint16_t)(fg | ((uint16_t)bg << 8));
            nm[c] = m;
            n0 += (uint8_t)((pw[c] != nw[c]) || (pm[c] != m));
        }

        if (n0 == 0u) { continue; }

        if ((d != 0) && (n0 > 2u))
        {
            uint8_t n  = (uint8_t)((d > 0) ? d : -d);
            uint8_t n1 = n;   /* the cells shifted in are always redrawn */
            if (d > 0)
            {
                for (c = 0u; c < (uint8_t)(N_W - n); c++) { n1 += (uint8_t)((pw[c + n] != nw[c]) || (pm[c + n] != nm[c])); }
            }
            else
            {
                for (c = n; c < N_W; c++) { n1 += (uint8_t)((pw[c - n] != nw[c]) || (pm[c - n] != nm[c])); }
            }
            if ((uint8_t)(n1 + 2u) < n0)
            {
                flush_if_needed();
                move_to(r, 0u, false);
                if (d > 0)
                {
                    emit_csi_n(n, 'P');
                    nat_move((uint8_t *)pw, (uint8_t *)(pw + n), (uint16_t)(N_W - n) * 2u);
                    nat_set((uint8_t *)(pw + (N_W - n)), 0xFF, (uint16_t)n * 2u);
                    nat_move(pm, pm + n, (uint16_t)(N_W - n));
                    nat_set(pm + (N_W - n), 0xFF, n);
                }
                else
                {
                    emit_ich(r, n);
                    nat_move((uint8_t *)(pw + n), (uint8_t *)pw, (uint16_t)(N_W - n) * 2u);
                    nat_set((uint8_t *)pw, 0xFF, (uint16_t)n * 2u);
                    nat_move(pm + n, pm, (uint16_t)(N_W - n));
                    nat_set(pm, 0xFF, n);
                }
            }
        }

        for (c = 0u; c < N_W; c++)
        {
            uint16_t w = nw[c];
            if ((pw[c] == w) && (pm[c] == nm[c])) { continue; }
            pw[c] = w;
            pm[c] = nm[c];
            flush_if_needed();
            move_to(r, c, true);
            emit_oct((uint8_t)w, (uint8_t)(w >> 8), nm[c]);
        }
    }

    s_force = false;
    if (hint != 0) { s_hint = *hint; s_have_hint = true; } else { s_have_hint = false; }
    if (s_pos > 0u) { send(s_pos); }
}
