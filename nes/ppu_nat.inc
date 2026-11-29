/* Native renderer (included by ppu.c when DISPLAY_NATIVE): the framebuffer is 256x240, one NES palette index per
 * pixel (FB_BG_OPAQUE on non-zero background pixels). A terminal cell is 2x4 pixels (128 x 60 cells), a tile is 4x2
 * cells. Background scroll is in 2-px cells (the terminal can shift whole cells only), vertical scroll in 4-px
 * rows; sprites sit at pixel resolution. Same structure as ppu_oct.inc (plan, rings, dirty cells), but all its
 * big arrays are in the NAT_MEM block (native.h). */

/* Per tile and cell (cy*4+cx, cell = 2x4 px): the 8 pixels, 2 bits each, pixel (dx,dy) at bit 2*(dy*2+dx). Boot only. */
#ifdef NAT_COUNT
unsigned long g_cnt_draw, g_cnt_spr_rows, g_cnt_spr_px, g_cnt_cell, g_cnt_scan;   /* host test: work per picture */
#define NAT_CNT(v, n) ((v) += (n))
#else
#define NAT_CNT(v, n) ((void)0)
#endif

static void build_native(void)
{
    uint16_t t;
    uint16_t *tab = NAT_BGN;
    for (t = 0u; t < 512u; t++)
    {
        uint16_t off = (uint16_t)(t << 4);
        uint8_t  cy, cx, dy, dx;
        for (cy = 0u; cy < 2u; cy++)
        {
            for (cx = 0u; cx < 4u; cx++)
            {
                uint16_t w = 0u;
                for (dy = 0u; dy < 4u; dy++)
                {
                    uint8_t lo = s_chr[off + (uint8_t)((cy << 2) + dy)];
                    uint8_t hi = s_chr[off + (uint8_t)((cy << 2) + dy) + 8u];
                    for (dx = 0u; dx < 2u; dx++)
                    {
                        uint8_t sh = (uint8_t)(7u - ((cx << 1) + dx));
                        uint8_t c  = (uint8_t)(((lo >> sh) & 1u) | (((hi >> sh) & 1u) << 1));
                        w |= (uint16_t)((uint16_t)c << (uint8_t)(((dy << 1) | dx) << 1));
                    }
                }
                tab[(t << 3) | (uint8_t)((cy << 2) | cx)] = w;
            }
        }
    }
}

void ppu_native_enter(void)
{
    nat_set(NAT_ROFF, 0, N_ROWS);
    nat_set(NAT_DUSED, 0, N_ROWS);
    nat_set(NAT_FLG, 0, (uint16_t)(N_ROWS * N_W));
    nat_set(NAT_DLO, 255, N_ROWS); nat_set(NAT_DHI, 0, N_ROWS);
    nat_set(NAT_OLO, 255, N_ROWS); nat_set(NAT_OHI, 0, N_ROWS);
    memset(s_spr_rows, 0, sizeof(s_spr_rows));
    s_all_dirty = true;
}

/* Cells c0..c1 of terminal row (4 px high) yt (in 4-px rows, 0..119 across both vertical tables); o = row of the
 * framebuffer ring, off = its offset, xbase = scroll in 2-px cells */
static void draw_cells_n(uint8_t *o, uint8_t off, uint8_t xbase, uint8_t c0, uint8_t c1, uint8_t yt)
{
    uint8_t  nt_y  = (yt >= 60u) ? 2u : 0u;
    uint8_t  y4    = (nt_y != 0u) ? (uint8_t)(yt - 60u) : yt;
    uint8_t  ty    = (uint8_t)(y4 >> 1);
    uint16_t t_off = (uint16_t)((uint16_t)ty << 5);
    uint16_t a_off = (uint16_t)(0x03C0u + ((uint16_t)(ty >> 2) << 3));
    uint8_t  ash_y = (uint8_t)((ty & 2u) << 1);
    uint16_t cyo   = (uint16_t)((y4 & 1u) << 2);
    uint8_t  xc    = (uint8_t)(xbase + c0);
    const uint16_t *tab = NAT_BGN;
    const uint8_t *cl = s_bgc[0];
    uint16_t tb = 0u;
    uint8_t  c;

    NAT_CNT(g_cnt_draw, (uint8_t)(c1 - c0 + 1u));
    for (c = c0; c <= c1; c++)
    {
        uint16_t d;
        uint8_t *p;
        if (((xc & 3u) == 0u) || (c == c0))
        {
            uint16_t base = s_ntb[nt_y | (uint8_t)(xc >> 7)];
            uint8_t  tx   = (uint8_t)((xc & 0x7Fu) >> 2);
            uint8_t  tile = s_nt[base + t_off + tx];
            uint8_t  attr = s_nt[base + a_off + (tx >> 2)];
            cl = s_bgc[(attr >> (ash_y | (tx & 2u))) & 3u];
            tb = (uint16_t)(((s_bgt + tile) << 3) | cyo);
        }
        d = tab[tb + (xc & 3u)];
        p = o + (((uint8_t)(c + off) & 127u) << 1);
        if (d == 0u)    /* flat cell: background colour 0 everywhere */
        {
            uint16_t v = (uint16_t)(cl[0] * 0x0101u);
            ((uint16_t *)p)[0] = v; ((uint16_t *)(p + N_PW))[0] = v;
            ((uint16_t *)(p + 2u * N_PW))[0] = v; ((uint16_t *)(p + 3u * N_PW))[0] = v;
            xc = (uint8_t)(xc + 1u);
            continue;
        }
        p[0]             = cl[d & 3u];          p[1]               = cl[(d >> 2) & 3u];
        p[N_PW]          = cl[(d >> 4) & 3u];   p[N_PW + 1u]       = cl[(d >> 6) & 3u];
        p[2u * N_PW]     = cl[(d >> 8) & 3u];   p[2u * N_PW + 1u]  = cl[(d >> 10) & 3u];
        p[3u * N_PW]     = cl[(d >> 12) & 3u];  p[3u * N_PW + 1u]  = cl[d >> 14];
        xc = (uint8_t)(xc + 1u);
    }
}

static void render_sprites_n(uint8_t *fb)
{
    bool     tall    = (s_ctrl & 0x20u) != 0u;
    uint8_t  h       = tall ? 16u : 8u;
    uint16_t sp_tile = (s_ctrl & 0x08u) ? 256u : 0u;
    const uint8_t *roff = NAT_ROFF;
    int8_t   i;

    for (i = 63; i >= 0; i--)
    {
        uint8_t sy   = s_oam[(uint8_t)(i << 2)];
        uint8_t tile = s_oam[(uint8_t)((i << 2) + 1)];
        uint8_t attr = s_oam[(uint8_t)((i << 2) + 2)];
        uint8_t sx   = s_oam[(uint8_t)((i << 2) + 3)];
        uint16_t bank = sp_tile;
        uint8_t  tnum = tile;
        uint8_t  pal  = (uint8_t)(16u + ((attr & 0x03u) << 2));
        bool     behind = (attr & 0x20u) != 0u;
        bool     hflip  = (attr & 0x40u) != 0u;
        bool     vflip  = (attr & 0x80u) != 0u;
        uint8_t  col[4];
        uint8_t  dy;
        if (sy >= 239u) { continue; }
        if (tall) { bank = (tile & 1u) ? 256u : 0u; tnum = (uint8_t)(tile & 0xFEu); }
        col[1] = (uint8_t)(s_pal[pal + 1u] & 0x3Fu);
        col[2] = (uint8_t)(s_pal[pal + 2u] & 0x3Fu);
        col[3] = (uint8_t)(s_pal[pal + 3u] & 0x3Fu);

        for (dy = 0u; dy < h; dy++)
        {
            uint16_t y = (uint16_t)((uint16_t)sy + 1u + dy);
            uint8_t  sr = vflip ? (uint8_t)(h - 1u - dy) : dy;
            uint16_t co;
            uint8_t  lo, hi, m, dx, r;
            uint8_t *row;
            if (y >= 240u) { break; }
            co = (uint16_t)((uint16_t)(bank + tnum + (sr >> 3)) << 4) + (uint8_t)(sr & 7u);
            lo = s_chr[co];
            hi = s_chr[co + 8u];
            m  = (uint8_t)(lo | hi);
            NAT_CNT(g_cnt_spr_rows, 1u);
            if (m == 0u) { continue; }
            r   = (uint8_t)(y >> 2);
            row = fb + (uint16_t)((uint16_t)r << 10) + (uint16_t)((uint16_t)(y & 3u) << 8);
            for (dx = 0u; dx < 8u; dx++)
            {
                uint8_t  bit = hflip ? dx : (uint8_t)(7u - dx);
                uint16_t x   = (uint16_t)((uint16_t)sx + dx);
                uint8_t  c;
                uint8_t *dp;
                if (x >= N_PW) { break; }
                if (((m >> bit) & 1u) == 0u) { continue; }
                NAT_CNT(g_cnt_spr_px, 1u);
                c  = (uint8_t)(((lo >> bit) & 1u) | (((hi >> bit) & 1u) << 1));
                dp = &row[(uint8_t)((((uint8_t)(x >> 1) + roff[r]) & 127u) << 1) | (uint8_t)(x & 1u)];
                if (behind && ((*dp & FB_BG_OPAQUE) != 0u)) { continue; }
                *dp = (uint8_t)(col[c] | (*dp & FB_BG_OPAQUE));
            }
        }
    }
}

static void ppu_render_frame_n(uint8_t *fb)
{
    bool    bg_on  = ((s_mask & 0x08u) != 0u) && (s_chr != NULL);
    bool    spr_on = ((s_mask & 0x10u) != 0u) && (s_chr != NULL);
    uint8_t ctrl_k = (uint8_t)(s_ctrl & 0x38u);
    uint8_t mask_k = (uint8_t)(s_mask & 0x18u);
    uint8_t split  = s_split_row;                     /* terminal rows: the sprite 0 estimate is already in 4-px rows */
    uint8_t ytop   = s_top_ycell;                     /* 4-px rows, 0..119 */
    bool    all    = s_all_dirty || (fb != s_l_fb) || (ctrl_k != s_l_ctrl) || (mask_k != s_l_mask) ||
                     (ytop != s_l_y) || (split != s_l_sr);
    uint8_t n, r, k;
    uint8_t bg_col = (uint8_t)(s_pal[0] & 0x3Fu);
    uint8_t *flg   = NAT_FLG;
    uint8_t *dused = NAT_DUSED;
    uint8_t *dlo = NAT_DLO, *dhi = NAT_DHI, *olo = NAT_OLO, *ohi = NAT_OHI;
#define MARK0(rr, cc) do { fl[cc] |= 1u; dused[rr] = 1u; if ((cc) < dlo[rr]) { dlo[rr] = (cc); } if ((cc) > dhi[rr]) { dhi[rr] = (cc); } } while (0)
    uint8_t *roff  = NAT_ROFF;

    for (n = 0u; n < 4u; n++) { s_ntb[n] = mirror_nt((uint16_t)(0x2000u + ((uint16_t)n << 10))); }
    s_bgt = (s_ctrl & 0x10u) ? 256u : 0u;
    for (n = 0u; n < 4u; n++)
    {
        s_bgc[n][0] = bg_col;
        for (k = 1u; k < 4u; k++) { s_bgc[n][k] = (uint8_t)((s_pal[(n << 2) + k] & 0x3Fu) | FB_BG_OPAQUE); }
    }

    if (all)
    {
        memset(s_plan, PLAN_FULL, sizeof(s_plan));
    }
    else
    {
        for (r = 0u; r < N_ROWS; r++)
        {
            int8_t pl = 0;
            if (bg_on)
            {
                uint8_t xn = (r < split) ? s_top_x2 : s_split_x2;
                uint8_t xo = (r < s_l_sr) ? s_l_xt : s_l_xs;
                uint8_t d  = (uint8_t)(xn - xo);
                if (d != 0u)
                {
                    int8_t dx = (int8_t)d;       /* the scroll is modulo 256 cells */
                    pl = ((dx > 64) || (dx < -64)) ? (int8_t)PLAN_FULL : dx;
                }
            }
            s_plan[r] = pl;
        }
    }

    /* Cell flags: bit 0 = redraw this render (nametable / palette / sprite cells), bit 1 = sprite pixels at the last
     * render (moved with the scroll, then redrawn) */
    for (r = 0u; r < N_ROWS; r++)
    {
        uint8_t *fl = &flg[(uint16_t)r * N_W];
        if (dused[r] != 0u)
        {
            for (k = dlo[r]; (k <= dhi[r]) && (k < N_W); k++) { fl[k] &= (uint8_t)~1u; }
            dused[r] = 0u; dlo[r] = 255u; dhi[r] = 0u;
        }
        if (bg_on && (s_plan[r] != PLAN_FULL))
        {
            uint8_t yt = (uint8_t)(ytop + r);
            uint8_t nt_y, ty, p0, p1, xb, nh;
            if (yt >= 120u) { yt = (uint8_t)(yt - 120u); }
            nt_y = (yt >= 60u) ? 2u : 0u;
            ty   = (uint8_t)(((nt_y != 0u) ? (uint8_t)(yt - 60u) : yt) >> 1);
            p0   = (uint8_t)(s_ntb[nt_y] >> 10);
            p1   = (uint8_t)(s_ntb[nt_y | 1u] >> 10);
            xb   = (r < split) ? s_top_x2 : s_split_x2;
            for (nh = 0u; nh < 2u; nh++)     /* nametable halves side by side */
            {
                uint8_t p = (nh != 0u) ? p1 : p0;
                uint8_t tx;
                if (s_ntr[p][ty] == 0u) { continue; }
                for (tx = s_cmin[p]; (tx <= s_cmax[p]) && (tx < 32u); tx++)
                {
                    uint8_t c = (uint8_t)((uint8_t)((nh << 7) + (tx << 2)) - xb);
                    for (k = 0u; k < 4u; k++, c++)
                    {
                        if (c < N_W) { MARK0(r, c); }
                    }
                }
            }
            if (s_pal_dirty != 0u)
            {
                uint8_t c = 0u, xc = xb;
                while (c < N_W)       /* one attribute lookup per tile (up to 4 cells) */
                {
                    uint8_t  tx   = (uint8_t)((xc & 0x7Fu) >> 2);
                    uint8_t  rl   = (uint8_t)(4u - (xc & 3u));
                    uint16_t base = s_ntb[nt_y | (uint8_t)(xc >> 7)];
                    uint8_t  attr = s_nt[base + 0x03C0u + ((uint16_t)(ty >> 2) << 3) + (tx >> 2)];
                    if (((s_pal_dirty >> ((attr >> (((ty & 2u) << 1) | (tx & 2u))) & 3u)) & 1u) != 0u)
                    {
                        uint8_t j;
                        for (j = 0u; (j < rl) && (c + j < N_W); j++) { uint8_t u = (uint8_t)(c + j); MARK0(r, u); }
                    }
                    c = (uint8_t)(c + rl);
                    xc = (uint8_t)(xc + rl);
                    if (c == 0u) { break; }
                }
            }
        }
        if (s_spr_rows[r] != 0u)
        {
            if (s_plan[r] != PLAN_FULL)
            {
                uint8_t c;
                for (c = olo[r]; (c <= ohi[r]) && (c < N_W); c++)
                {
                    if ((fl[c] & 2u) != 0u)
                    {
                        int16_t nc = (int16_t)((int16_t)c - (int16_t)s_plan[r]);
                        fl[c] &= (uint8_t)~2u;
                        if ((nc >= 0) && (nc < (int16_t)N_W)) { uint8_t u = (uint8_t)nc; MARK0(r, u); }
                    }
                }
            }
            for (k = olo[r]; (k <= ohi[r]) && (k < N_W); k++) { fl[k] &= (uint8_t)~2u; }   /* (also the cells shifted out) */
            olo[r] = 255u; ohi[r] = 0u;
            s_spr_rows[r] = 0u;
        }
    }
    if (spr_on)
    {
        uint8_t h = ((s_ctrl & 0x20u) != 0u) ? 16u : 8u;   /* pixel rows */
        int8_t  i;
        for (i = 0; i < 64; i++)
        {
            uint8_t  sy = s_oam[(uint8_t)(i << 2)];
            uint16_t y0, y1;
            uint8_t  sx, c0, c1, c;
            if (sy >= 239u) { continue; }
            sx = s_oam[(uint8_t)((i << 2) + 3)];
            y0 = (uint16_t)((uint16_t)sy + 1u);
            y1 = (uint16_t)(y0 + h - 1u);
            c0 = (uint8_t)(sx >> 1);
            c1 = (uint8_t)(((uint16_t)sx + 7u) >> 1);          /* 8 px starting at an odd x touch 5 cells */
            if (c1 >= N_W) { c1 = N_W - 1u; }
            for (k = (uint8_t)(y0 >> 2); (k <= (uint8_t)(y1 >> 2)) && (k < N_ROWS); k++)
            {
                uint8_t *fl = &flg[(uint16_t)k * N_W];
                s_spr_rows[k] = 1u;
                for (c = c0; c <= c1; c++)
                {
                    fl[c] |= 2u;
                    if (c < olo[k]) { olo[k] = c; }
                    if (c > ohi[k]) { ohi[k] = c; }
                    if (s_plan[k] != PLAN_FULL) { MARK0(k, c); }
                }
            }
        }
    }

    /* Background */
    for (r = 0u; r < N_ROWS; r++)
    {
        int8_t   pl  = s_plan[r];
        uint8_t  yt  = (uint8_t)(ytop + r);
        uint8_t  xb  = (r < split) ? s_top_x2 : s_split_x2;
        uint8_t *out = fb + (uint16_t)((uint16_t)r << 10);
        if (yt >= 120u) { yt = (uint8_t)(yt - 120u); }
        if ((pl == 0) && (dused[r] == 0u)) { continue; }
        if (!bg_on)
        {
            nat_set(out, bg_col, 4u * N_PW);
        }
        else if (pl == PLAN_FULL)
        {
            draw_cells_n(out, roff[r], xb, 0u, N_W - 1u, yt);
        }
        else
        {
            if (pl != 0)
            {
                uint8_t m = (uint8_t)((pl > 0) ? pl : -pl);
                roff[r] = (uint8_t)((uint8_t)(roff[r] + (uint8_t)pl) & 127u);
                if (pl > 0) { draw_cells_n(out, roff[r], xb, (uint8_t)(N_W - m), N_W - 1u, yt); }
                else        { draw_cells_n(out, roff[r], xb, 0u, (uint8_t)(m - 1u), yt); }
            }
            if (dused[r] != 0u)    /* restore the background where sprites were (runs of flagged cells) */
            {
                const uint8_t *fl = &flg[(uint16_t)r * N_W];
                uint8_t c = dlo[r];
                while ((c <= dhi[r]) && (c < N_W))
                {
                    uint8_t c0;
                    if ((fl[c] & 1u) == 0u) { c++; continue; }
                    c0 = c;
                    while ((c < N_W) && ((fl[c] & 1u) != 0u)) { c++; }
                    draw_cells_n(out, roff[r], xb, c0, (uint8_t)(c - 1u), yt);
                }
            }
        }
    }

    if (spr_on) { render_sprites_n(fb); }

    s_l_xt      = s_top_x2;
    s_l_xs      = s_split_x2;
    s_l_sr      = split;
    s_l_y       = ytop;
    s_l_ctrl    = ctrl_k;
    s_l_mask    = mask_k;
    s_l_fb      = fb;
    s_all_dirty = false;
    s_pal_dirty = 0u;
    memset(s_ntr, 0, sizeof(s_ntr));
    s_cmin[0] = s_cmin[1] = 255u;
    s_cmax[0] = s_cmax[1] = 0u;
}

static void ppu_frame_hint_n(frame_hint_t *h)
{
    h->x_top     = s_top_x2;
    h->x_split   = s_split_x2;
    h->split_row = s_l_sr;
    h->y         = s_l_y;
    h->plan      = s_plan;
    h->dirc      = NAT_FLG;
    h->dused     = NAT_DUSED;
    h->roff      = NAT_ROFF;
    h->hud_rows  = 0u;
    h->hud_dots  = 0;
    h->hud_col   = 0;
}
