/* Octant mode renderer (included by ppu.c when DISPLAY_OCTANTS): the framebuffer is 128x120 dots (NES palette
 * index, FB_BG_OPAQUE on non-zero background dots); a terminal row (30) is 4 dot rows = one tile row, a terminal
 * column (64) is 2 dots = half a tile. Background scroll is in 4-px terminal columns, vertical scroll in whole
 * tile rows; sprites sit at dot (2-px) resolution. */
#define DOT_W 128u
#define DOT_H 120u

static void draw_cells_o(uint8_t *o, uint8_t xbase, uint8_t c0, uint8_t c1, uint8_t yt, const uint16_t *tab)
{
    uint8_t  nt_y  = (yt >= 30u) ? 2u : 0u;
    uint8_t  ty    = (nt_y != 0u) ? (uint8_t)(yt - 30u) : yt;
    uint16_t t_off = (uint16_t)((uint16_t)ty << 5);
    uint16_t a_off = (uint16_t)(0x03C0u + ((uint16_t)(ty >> 2) << 3));
    uint8_t  ash_y = (uint8_t)((ty & 2u) << 1);
    uint8_t  xc    = (uint8_t)((xbase + c0) & 0x7Fu);
    const uint8_t *cl = s_bgc[0];
    uint16_t tb = 0u;
    uint8_t  c;

    for (c = c0; c <= c1; c++)
    {
        uint16_t d;
        uint8_t *p;
        if (((xc & 1u) == 0u) || (c == c0))
        {
            uint16_t base = s_ntb[nt_y | (uint8_t)(xc >> 6)];
            uint8_t  tx   = (uint8_t)((xc & 0x3Fu) >> 1);
            uint8_t  tile = s_nt[base + t_off + tx];
            uint8_t  attr = s_nt[base + a_off + (tx >> 2)];
            cl = s_bgc[(attr >> (ash_y | (tx & 2u))) & 3u];
            tb = (uint16_t)((s_bgt + tile) << 1);
        }
        d = tab[tb + (xc & 1u)];
        p = o + (c << 1);
        if (d == 0u)    /* flat half tile: background colour 0 everywhere */
        {
            uint16_t v = (uint16_t)(cl[0] * 0x0101u);
            ((uint16_t *)p)[0] = v; ((uint16_t *)(p + DOT_W))[0] = v;
            ((uint16_t *)(p + 2u * DOT_W))[0] = v; ((uint16_t *)(p + 3u * DOT_W))[0] = v;
            xc = (uint8_t)((xc + 1u) & 0x7Fu);
            continue;
        }
        p[0]              = cl[d & 3u];          p[1]                = cl[(d >> 2) & 3u];
        p[DOT_W]          = cl[(d >> 4) & 3u];   p[DOT_W + 1u]       = cl[(d >> 6) & 3u];
        p[2u * DOT_W]     = cl[(d >> 8) & 3u];   p[2u * DOT_W + 1u]  = cl[(d >> 10) & 3u];
        p[3u * DOT_W]     = cl[(d >> 12) & 3u];  p[3u * DOT_W + 1u]  = cl[d >> 14];
        xc = (uint8_t)((xc + 1u) & 0x7Fu);
    }
}

static void render_sprites_o(uint8_t *fb)
{
    bool     tall    = (s_ctrl & 0x20u) != 0u;
    uint8_t  nt      = tall ? 2u : 1u;             /* tiles high */
    uint16_t sp_tile = (s_ctrl & 0x08u) ? 256u : 0u;
    int8_t   i;

    for (i = 63; i >= 0; i--)
    {
        uint8_t sy   = s_oam[(uint8_t)(i << 2)];
        uint8_t tile = s_oam[(uint8_t)((i << 2) + 1)];
        uint8_t attr = s_oam[(uint8_t)((i << 2) + 2)];
        uint8_t sx   = s_oam[(uint8_t)((i << 2) + 3)];
        if (sy >= 239u) { continue; }

        uint16_t bank = sp_tile;
        uint8_t  tnum = tile;
        if (tall) { bank = (tile & 1u) ? 256u : 0u; tnum = (uint8_t)(tile & 0xFEu); }
        uint8_t px     = (uint8_t)(sx >> 1);
        uint8_t py     = (uint8_t)((uint16_t)(sy + 1u) >> 1);
        uint8_t pal    = (uint8_t)(16u + ((attr & 0x03u) << 2));
        bool    behind = (attr & 0x20u) != 0u;
        bool    hflip  = (attr & 0x40u) != 0u;
        bool    vflip  = (attr & 0x80u) != 0u;
        uint8_t col[4];
        uint8_t t, dy, dx;
        col[1] = (uint8_t)(s_pal[pal + 1u] & 0x3Fu);
        col[2] = (uint8_t)(s_pal[pal + 2u] & 0x3Fu);
        col[3] = (uint8_t)(s_pal[pal + 3u] & 0x3Fu);

        for (t = 0u; t < nt; t++)
        {
            uint32_t sd = s_spd[bank + (uint8_t)(tnum + (vflip ? (uint8_t)(nt - 1u - t) : t))];
            for (dy = 0u; dy < 4u; dy++)
            {
                uint8_t  y  = (uint8_t)(py + (t << 2) + dy);
                uint8_t  sr = vflip ? (uint8_t)(3u - dy) : dy;
                uint8_t *row;
                if (y >= DOT_H) { break; }
                row = &fb[(uint16_t)y * DOT_W];
                for (dx = 0u; dx < 4u; dx++)
                {
                    uint8_t x = (uint8_t)(px + dx);
                    uint8_t c = (uint8_t)((sd >> (((uint8_t)(sr << 2) | (hflip ? (uint8_t)(3u - dx) : dx)) << 1)) & 3u);
                    if ((c == 0u) || (x >= DOT_W)) { continue; }
                    if (behind && ((row[x] & FB_BG_OPAQUE) != 0u)) { continue; }
                    row[x] = (uint8_t)(col[c] | (row[x] & FB_BG_OPAQUE));
                }
            }
        }
    }
}

void ppu_render_frame(uint8_t *fb)
{
    bool    bg_on  = ((s_mask & 0x08u) != 0u) && (s_chr != NULL);
    bool    spr_on = ((s_mask & 0x10u) != 0u) && (s_chr != NULL);
    uint8_t ctrl_k = (uint8_t)(s_ctrl & 0x38u);
    uint8_t mask_k = (uint8_t)(s_mask & 0x18u);
    uint8_t split  = (s_split_row >= DISP_H) ? (uint8_t)DISP_ROWS : (uint8_t)(s_split_row >> 1);
    uint8_t ytop   = (uint8_t)(s_top_ycell >> 1);
    bool    all    = s_all_dirty || (fb != s_l_fb) || (ctrl_k != s_l_ctrl) || (mask_k != s_l_mask) ||
                     (ytop != s_l_y) || (split != s_l_sr);
    uint8_t n, r, k;
    uint8_t bg_col = (uint8_t)(s_pal[0] & 0x3Fu);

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
        uint8_t lo[2][2], hi[2][2];
        for (k = 0u; k < 2u; k++)
        {
            uint8_t x = (k == 0u) ? s_top_xcell : s_split_xcell;
            vis_range(x, 0u, &lo[k][0], &hi[k][0]);
            vis_range(x, 1u, &lo[k][1], &hi[k][1]);
        }
        for (r = 0u; r < DISP_ROWS; r++)
        {
            int8_t  pl = 0;
            uint8_t yt = (uint8_t)(ytop + r);
            if (yt >= 60u) { yt = (uint8_t)(yt - 60u); }
            if (bg_on)
            {
                uint8_t reg  = (r < split) ? 0u : 1u;
                uint8_t nt_y = (yt >= 30u) ? 2u : 0u;
                uint8_t ty   = (nt_y != 0u) ? (uint8_t)(yt - 30u) : yt;
                if (tile_dirty(nt_y, ty, lo[reg][0], hi[reg][0]) ||
                    tile_dirty((uint8_t)(nt_y | 1u), ty, lo[reg][1], hi[reg][1]))
                {
                    pl = PLAN_FULL;
                }
                else
                {
                    uint8_t xn = (reg == 0u) ? s_top_xcell : s_split_xcell;
                    uint8_t xo = (r < s_l_sr) ? s_l_xt : s_l_xs;
                    uint8_t d  = (uint8_t)((xn - xo) & 0x7Fu);
                    if (d != 0u)
                    {
                        int8_t dx = (d < 64u) ? (int8_t)d : (int8_t)((int8_t)d - 128);
                        pl = ((dx > 40) || (dx < -40)) ? (int8_t)PLAN_FULL : dx;
                    }
                }
            }
            s_plan[r] = pl;
        }
    }

    /* Terminal rows holding sprites now or at the last render are redrawn */
    {
        int8_t i;
        for (r = 0u; r < DISP_ROWS; r++) { if (s_spr_rows[r] != 0u) { s_plan[r] = PLAN_FULL; } }
        memset(s_spr_rows, 0, sizeof(s_spr_rows));
        if (spr_on)
        {
            uint8_t h = ((s_ctrl & 0x20u) != 0u) ? 8u : 4u;   /* dot rows */
            for (i = 0; i < 64; i++)
            {
                uint8_t sy = s_oam[(uint8_t)(i << 2)];
                uint8_t y0, y1;
                if (sy >= 239u) { continue; }
                y0 = (uint8_t)((uint16_t)(sy + 1u) >> 1);
                y1 = (uint8_t)(y0 + h - 1u);
                for (k = (uint8_t)(y0 >> 2); (k <= (uint8_t)(y1 >> 2)) && (k < DISP_ROWS); k++)
                {
                    s_spr_rows[k] = 1u; s_plan[k] = PLAN_FULL;
                }
            }
        }
    }

    /* Background */
    for (r = 0u; r < DISP_ROWS; r++)
    {
        int8_t   pl  = s_plan[r];
        uint8_t  yt  = (uint8_t)(ytop + r);
        uint8_t  xb  = (r < split) ? s_top_xcell : s_split_xcell;
        uint8_t *out = &fb[(uint16_t)r * (4u * DOT_W)];
        const uint16_t *tab = ((r < split) && (split < DISP_ROWS)) ? s_bgd[1] : s_bgd[0];
        if (yt >= 60u) { yt = (uint8_t)(yt - 60u); }
        if (pl == 0) { continue; }
        if (!bg_on)
        {
            memset(out, bg_col, 4u * DOT_W);
        }
        else if (pl == PLAN_FULL)
        {
            draw_cells_o(out, xb, 0u, DISP_W - 1u, yt, tab);
        }
        else
        {
            uint8_t m = (uint8_t)((pl > 0) ? pl : -pl);
            for (k = 0u; k < 4u; k++)
            {
                uint8_t *q = out + (uint16_t)k * DOT_W;
                uint8_t  nw = (uint8_t)((DOT_W / 2u) - m);        /* words kept */
                uint16_t *w = (uint16_t *)q;
                uint8_t  j;
                if (pl > 0) { for (j = 0u; j < nw; j++) { w[j] = w[j + m]; } }
                else        { for (j = nw; j-- > 0u; ) { w[j + m] = w[j]; } }
            }
            if (pl > 0) { draw_cells_o(out, xb, (uint8_t)(DISP_W - m), DISP_W - 1u, yt, tab); }
            else        { draw_cells_o(out, xb, 0u, (uint8_t)(m - 1u), yt, tab); }
        }
    }

    if (spr_on) { render_sprites_o(fb); }

    s_l_xt      = s_top_xcell;
    s_l_xs      = s_split_xcell;
    s_l_sr      = split;
    s_l_y       = ytop;
    s_l_ctrl    = ctrl_k;
    s_l_mask    = mask_k;
    s_l_fb      = fb;
    s_all_dirty = false;
    memset(s_ntr, 0, sizeof(s_ntr));
    s_cmin[0] = s_cmin[1] = 255u;
    s_cmax[0] = s_cmax[1] = 0u;
}

void ppu_frame_hint(frame_hint_t *h)
{
    h->x_top     = s_top_xcell;
    h->x_split   = s_split_xcell;
    h->split_row = s_l_sr;
    h->y         = s_l_y;
    h->plan      = s_plan;
    h->hud_rows  = 0u;
    h->hud_dots  = 0;
    h->hud_col   = 0;
}
