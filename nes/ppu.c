#include "nes/ppu.h"
#include "nes/display.h"
#include <string.h>
#ifdef PPU_PROF
#include "drivers/msp430/timer.h"
#endif

/* PPU memory in FRAM */
#pragma PERSISTENT(s_nt)
static uint8_t s_nt[2048] = { 0 };
#pragma PERSISTENT(s_oam)
static uint8_t s_oam[256] = { 0 };

#pragma PERSISTENT(s_quad)
static uint8_t        s_quad[512] = { 0 };
/* Same, for the status bar (rows above the sprite 0 split): a quadrant lights up from HUD_THRESH
 * foreground pixels instead of a majority, so thin glyph strokes survive. */
#pragma PERSISTENT(s_quad_h)
static uint8_t        s_quad_h[512] = { 0 };
#ifndef HUD_THRESH
#define HUD_THRESH 6u
#endif
static uint8_t        s_pal[32];
static const uint8_t *s_chr;
static bool           s_vert_mirror;

/* PPU registers */
static uint8_t  s_ctrl;
static uint8_t  s_mask;
static uint8_t  s_status;
static uint8_t  s_oam_addr;
static uint8_t  s_vram_buf;

/* Loopy internal registers: v = current VRAM address, t = temporary address
 * (yyy NN YYYYY XXXXX), x = fine X scroll, w = shared $2005/$2006 write toggle */
static uint16_t s_v;
static uint16_t s_t;
static uint8_t  s_fine_x;
static bool     s_w;

/* Scroll snapshots for the renderer, in 4-px display cells:
 * top   = state at frame start (t copied to v at the pre-render line),
 * split = horizontal state at the end of a frame whose sprite 0 hit fired
 *         (the game's post-hit $2005/$2000 writes), from s_split_row down. */
static uint8_t  s_top_xcell;    /* 0..127 across both horizontal nametables */
static uint8_t  s_top_ycell;    /* 0..119 across both vertical nametables */
static uint8_t  s_split_xcell;
static uint8_t  s_split_row;    /* DISP_H = no split */
static uint8_t  s_hit_row;      /* row estimate latched at the sprite 0 hit */
static bool     s_hit;

static uint16_t mirror_nt(uint16_t addr)
{
    uint16_t a = (uint16_t)((addr - 0x2000u) & 0x0FFFu);
    uint16_t table = a >> 10;
    uint16_t off   = a & 0x03FFu;
    if (s_vert_mirror)
    {
        return (uint16_t)(((table & 1u) << 10) | off);
    }
    return (uint16_t)(((table >> 1) << 10) | off);
}

static uint8_t s_ntr[2][30];
static uint8_t s_cmin[2] = { 255u, 255u };
static uint8_t s_cmax[2];
static bool    s_all_dirty = true;
static void nt_dirty(uint16_t phys);

static uint8_t ppu_vram_read(uint16_t addr)
{
    addr &= 0x3FFFu;
    if (addr < 0x2000u) { return s_chr ? s_chr[addr] : 0u; }
    if (addr < 0x3F00u) { return s_nt[mirror_nt(addr)]; }
    uint8_t p = (uint8_t)(addr & 0x1Fu);
    if ((p & 0x13u) == 0x10u) { p &= 0x0Fu; }
    return s_pal[p];
}

static void ppu_vram_write(uint16_t addr, uint8_t v)
{
    addr &= 0x3FFFu;
    if (addr < 0x2000u) { return; }
    if (addr < 0x3F00u)
    {
        uint16_t m = mirror_nt(addr);
        if (s_nt[m] != v) { s_nt[m] = v; nt_dirty(m); }
        return;
    }
    uint8_t p = (uint8_t)(addr & 0x1Fu);
    if ((p & 0x13u) == 0x10u) { p &= 0x0Fu; }
    v &= 0x3Fu;
    if (s_pal[p] != v) { s_pal[p] = v; s_all_dirty = true; }
}

/* Dirty tracking for the incremental renderer. Nametable writes mark the tile
 * row (s_ntr) and a column interval (s_cmin..s_cmax) per physical table; a
 * palette change or a mode/vertical-scroll change redraws everything. */

static void nt_dirty(uint16_t phys)
{
    uint8_t  t   = (uint8_t)(phys >> 10);
    uint16_t off = (uint16_t)(phys & 0x03FFu);
    uint8_t  r0, r1, c0, c1, r;
    if (off < 0x03C0u)
    {
        r0 = r1 = (uint8_t)(off >> 5);
        c0 = c1 = (uint8_t)(off & 31u);
    }
    else
    {
        uint8_t a = (uint8_t)(off - 0x03C0u);        /* attribute byte: 4x4 tiles */
        r0 = (uint8_t)((a >> 3) << 2);
        r1 = (uint8_t)(r0 + 3u);
        c0 = (uint8_t)((a & 7u) << 2);
        c1 = (uint8_t)(c0 + 3u);
    }
    if (r1 > 29u) { r1 = 29u; }
    for (r = r0; r <= r1; r++) { s_ntr[t][r] = 1u; }
    if (c0 < s_cmin[t]) { s_cmin[t] = c0; }
    if (c1 > s_cmax[t]) { s_cmax[t] = c1; }
}

static void build_quads(void);

void ppu_reset(const uint8_t *chr_rom, bool vertical_mirror)
{
    s_chr         = chr_rom;
    if (s_chr) { build_quads(); }
    s_vert_mirror = vertical_mirror;
    s_ctrl        = 0u;
    s_mask        = 0u;
    s_status      = 0u;
    s_oam_addr    = 0u;
    s_vram_buf    = 0u;
    s_v           = 0u;
    s_t           = 0u;
    s_fine_x      = 0u;
    s_w           = false;
    s_top_xcell   = 0u;
    s_top_ycell   = 0u;
    s_split_xcell = 0u;
    s_split_row   = DISP_H;
    s_hit_row     = DISP_H;
    s_hit         = false;
    memset(s_pal, 0x0Fu, sizeof(s_pal));
    s_all_dirty   = true;
}

uint8_t ppu_cpu_read(uint16_t reg)
{
    uint8_t ret = 0u;
    switch (reg & 7u)
    {
    case 2u: /* PPUSTATUS */
        ret = s_status;
        s_status &= (uint8_t)~0x80u;
        s_w = false;
        break;
    case 4u: /* OAMDATA */
        ret = s_oam[s_oam_addr];
        break;
    case 7u: /* PPUDATA */
        if ((s_v & 0x3FFFu) >= 0x3F00u)
        {
            ret = ppu_vram_read(s_v);
            s_vram_buf = ppu_vram_read((uint16_t)(s_v - 0x1000u));
        }
        else
        {
            ret = s_vram_buf;
            s_vram_buf = ppu_vram_read(s_v);
        }
        s_v = (uint16_t)(s_v + ((s_ctrl & 0x04u) ? 32u : 1u));
        break;
    default:
        break;
    }
    return ret;
}

void ppu_cpu_write(uint16_t reg, uint8_t v)
{
    switch (reg & 7u)
    {
    case 0u:
        s_ctrl = v;
        s_t = (uint16_t)((s_t & 0x73FFu) | ((uint16_t)(v & 0x03u) << 10));
        break;
    case 1u: s_mask = v; break;
    case 3u: s_oam_addr = v; break;
    case 4u: s_oam[s_oam_addr++] = v; break;
    case 5u:
        if (!s_w)
        {
            s_t = (uint16_t)((s_t & 0x7FE0u) | (uint16_t)(v >> 3));
            s_fine_x = (uint8_t)(v & 0x07u);
        }
        else
        {
            s_t = (uint16_t)((s_t & 0x0C1Fu) | ((uint16_t)(v & 0x07u) << 12) | ((uint16_t)(v & 0xF8u) << 2));
        }
        s_w = !s_w;
        break;
    case 6u:
        if (!s_w)
        {
            s_t = (uint16_t)((s_t & 0x00FFu) | ((uint16_t)(v & 0x3Fu) << 8));
        }
        else
        {
            s_t = (uint16_t)((s_t & 0x7F00u) | v);
            s_v = s_t;
        }
        s_w = !s_w;
        break;
    case 7u:
        ppu_vram_write(s_v, v);
        s_v = (uint16_t)(s_v + ((s_ctrl & 0x04u) ? 32u : 1u));
        break;
    default:
        break;
    }
}

void ppu_oam_dma(const uint8_t *page256)
{
    uint16_t i;
    for (i = 0u; i < 256u; i++)
    {
        s_oam[(uint8_t)(s_oam_addr + i)] = page256[i];
    }
}

/* Scroll position of a loopy address + fine X, in 4-px cells */
static uint8_t xcell_of(uint16_t t, uint8_t fine_x)
{
    uint16_t x = (uint16_t)(((t & 0x0400u) >> 2) | ((t & 0x001Fu) << 3) | fine_x);   /* 0..511 */
    return (uint8_t)(x >> 2);
}

static uint8_t ycell_of(uint16_t t)
{
    uint16_t coarse = (uint16_t)((t >> 5) & 0x1Fu);
    if (coarse >= 30u) { coarse = (uint16_t)(coarse - 30u); }   /* attribute rows: approximate */
    uint16_t y = (uint16_t)(((t & 0x0800u) ? 240u : 0u) + (coarse << 3) + ((t >> 12) & 0x07u));
    return (uint8_t)(y >> 2);                                   /* 0..119 */
}

void ppu_set_sprite0_hit(void)
{
    if ((s_mask & 0x18u) == 0x18u)
    {
        uint16_t h   = (s_ctrl & 0x20u) ? 16u : 8u;
        uint16_t row = (uint16_t)(((uint16_t)s_oam[0] + 1u + h) >> 2);   /* first row after sprite 0 */
        s_status |= 0x40u;
        s_hit     = true;
        s_hit_row = (row < DISP_H) ? (uint8_t)row : (uint8_t)DISP_H;
    }
}

bool ppu_enter_vblank(void)
{
    /* End of the visible frame: horizontal scroll now in t is what the game
     * set after the sprite 0 hit (it is reloaded into v on every scanline). */
    if (s_hit)
    {
        s_split_xcell = xcell_of(s_t, s_fine_x);
        s_split_row   = s_hit_row;
    }
    else
    {
        s_split_row = DISP_H;
    }
    s_status |= 0x80u;
    return (s_ctrl & 0x80u) != 0u;
}

void ppu_exit_vblank(void)
{
    s_status &= (uint8_t)~0xC0u;
    s_hit = false;
    /* Pre-render line: v = t when rendering is on; this is the frame's top scroll */
    s_top_xcell = xcell_of(s_t, s_fine_x);
    s_top_ycell = ycell_of(s_t);
    if ((s_mask & 0x18u) != 0u) { s_v = s_t; }
}

/* Popcount of a nibble */
static const uint8_t k_pc4[16] = { 0u, 1u, 1u, 2u, 1u, 2u, 2u, 3u, 1u, 2u, 2u, 3u, 2u, 3u, 3u, 4u };

/*
 * Majority colour (0..3) of the 4x4 quadrant (qx, qy) of an 8x8 tile.
 * Ties go to a non-zero colour, so thin strokes survive against colour 0.
 * With thr != 0: the dominant non-zero colour if at least thr pixels are non-zero, else 0.
 * Only used at boot to fill s_quad and s_quad_h.
 */
static uint8_t sample_tile_quad(uint16_t chr_off, uint8_t qx, uint8_t qy, uint8_t thr)
{
    const uint8_t *p = &s_chr[chr_off + ((uint16_t)qy << 2)];
    uint8_t shift = (qx == 0u) ? 4u : 0u;
    uint8_t n1 = 0u, n2 = 0u, n3 = 0u;
    uint8_t r;
    for (r = 0u; r < 4u; r++)
    {
        uint8_t a = (uint8_t)((p[r] >> shift) & 0x0Fu);
        uint8_t b = (uint8_t)((p[r + 8u] >> shift) & 0x0Fu);
        n3 = (uint8_t)(n3 + k_pc4[a & b]);
        n1 = (uint8_t)(n1 + k_pc4[a & (uint8_t)~b & 0x0Fu]);
        n2 = (uint8_t)(n2 + k_pc4[b & (uint8_t)~a & 0x0Fu]);
    }
    uint8_t best = 1u;
    uint8_t bn   = n1;
    if (n2 > bn) { best = 2u; bn = n2; }
    if (n3 > bn) { best = 3u; bn = n3; }
    if (thr != 0u) { return ((uint8_t)(n1 + n2 + n3) >= thr) ? best : 0u; }
    uint8_t n0 = (uint8_t)(16u - (uint8_t)(n1 + n2 + n3));
    return (bn >= n0) ? best : 0u;
}

/* Quadrant colours of all 512 CHR tiles, 2 bits each: quadrant (qy*2+qx) at bits 2*(qy*2+qx) */
static void build_quads(void)
{
    uint16_t t;
    for (t = 0u; t < 512u; t++)
    {
        uint16_t off = (uint16_t)(t << 4);
        uint8_t  v = 0u, h = 0u, q;
        for (q = 0u; q < 4u; q++)
        {
            v |= (uint8_t)(sample_tile_quad(off, (uint8_t)(q & 1u), (uint8_t)(q >> 1), 0u) << (q << 1));
            h |= (uint8_t)(sample_tile_quad(off, (uint8_t)(q & 1u), (uint8_t)(q >> 1), HUD_THRESH) << (q << 1));
        }
        s_quad[t] = v;
        s_quad_h[t] = h;
    }
}

/*
 * fb cells hold NES palette indices; bit 7 marks an opaque background pixel
 * (used for sprite priority, masked off by the display).
 */
#define FB_BG_OPAQUE 0x80u

/* Per-render background context */
#define PLAN_FULL 127
static uint16_t s_ntb[4];          /* offset in s_nt of each of the 4 logical nametables */
static uint8_t  s_bgc[4][4];       /* [palette][colour] -> fb value (bg colour, or palette | opaque flag) */
static const uint8_t *s_qtab;       /* quadrant table of the rows being drawn (s_quad or s_quad_h) */
static uint16_t s_bgt;             /* background pattern table base (tile index) */
static int8_t   s_plan[DISP_H];    /* 0 = keep row, PLAN_FULL = redraw, else horizontal shift in cells */
static uint8_t  s_spr_rows[DISP_H];/* rows covered by sprites at the last render */

/* Scroll and mode at the last render, to detect what changed */
static uint8_t        s_l_xt, s_l_xs, s_l_sr, s_l_y, s_l_ctrl, s_l_mask;
static const uint8_t *s_l_fb;

#ifdef PPU_PROF
uint32_t ppu_prof_plan, ppu_prof_bg, ppu_prof_spr;
uint16_t ppu_prof_full, ppu_prof_shift, ppu_prof_n;
#endif

/*
 * Draw cells c0..c1 of one display row (o1 == NULL), or of the two rows of a
 * tile (o0 = even cell row, o1 = odd one, ycell even), starting at scroll
 * xbase. Each tile's nametable, attribute and palette lookups are done once.
 */
static void draw_cells(uint8_t *o0, uint8_t *o1, uint8_t xbase, uint8_t c0, uint8_t c1, uint8_t ycell)
{
    uint8_t  nt_y  = (ycell >= 60u) ? 2u : 0u;
    uint8_t  yc    = (nt_y != 0u) ? (uint8_t)(ycell - 60u) : ycell;
    uint8_t  ty    = (uint8_t)(yc >> 1);
    uint8_t  sh0   = (o1 != NULL) ? 0u : (uint8_t)((yc & 1u) << 2);
    uint16_t t_off = (uint16_t)((uint16_t)ty << 5);
    uint16_t a_off = (uint16_t)(0x03C0u + ((uint16_t)(ty >> 2) << 3));
    uint8_t  ash_y = (uint8_t)((ty & 2u) << 1);
    uint8_t  c     = c0;
    uint8_t  xc    = (uint8_t)((xbase + c0) & 0x7Fu);

    while (c <= c1)
    {
        uint16_t base = s_ntb[nt_y | (uint8_t)(xc >> 6)];
        uint8_t  tx   = (uint8_t)((xc & 0x3Fu) >> 1);
        uint8_t  tile = s_nt[base + t_off + tx];
        uint8_t  attr = s_nt[base + a_off + (tx >> 2)];
        const uint8_t *cl = s_bgc[(attr >> (ash_y | (tx & 2u))) & 3u];
        uint8_t  qb   = s_qtab[s_bgt + tile];
        uint8_t  q0   = (uint8_t)(qb >> sh0);
        if ((xc & 1u) != 0u)            /* only the first tile of a row can start on its second cell */
        {
            o0[c] = cl[(q0 >> 2) & 3u];
            if (o1 != NULL) { o1[c] = cl[qb >> 6]; }
            c++; xc++;
        }
        else
        {
            o0[c] = cl[q0 & 3u];
            if (o1 != NULL) { o1[c] = cl[(qb >> 4) & 3u]; }
            if (c < c1)
            {
                o0[c + 1u] = cl[(q0 >> 2) & 3u];
                if (o1 != NULL) { o1[c + 1u] = cl[qb >> 6]; }
            }
            c = (uint8_t)(c + 2u); xc = (uint8_t)(xc + 2u);
        }
        xc &= 0x7Fu;
    }
}

/* Columns of table half nh (0/1) that are visible in a window starting at scroll xcell */
static void vis_range(uint8_t xcell, uint8_t nh, uint8_t *lo, uint8_t *hi)
{
    uint8_t d = (uint8_t)(((uint8_t)(nh << 5) - (uint8_t)(xcell >> 1)) & 63u);
    if (d <= 32u) { *lo = 0u; *hi = (d == 0u) ? 31u : (uint8_t)(32u - d); }
    else          { *lo = (uint8_t)(64u - d); *hi = 31u; }
}

static bool tile_dirty(uint8_t nt, uint8_t ty, uint8_t lo, uint8_t hi)
{
    uint8_t p = (uint8_t)(s_ntb[nt] >> 10);   /* physical table 0/1 */
    return (s_ntr[p][ty] != 0u) && (s_cmin[p] <= hi) && (s_cmax[p] >= lo);
}

static void render_sprites(uint8_t *fb)
{
    bool     tall   = (s_ctrl & 0x20u) != 0u;
    uint8_t  h      = tall ? 4u : 2u;              /* sprite height in cells */
    uint16_t sp_tile = (s_ctrl & 0x08u) ? 256u : 0u;
    int8_t   i;

    /* Lowest OAM index has priority: draw 63..0 so it lands last */
    for (i = 63; i >= 0; i--)
    {
        uint8_t sy   = s_oam[(uint8_t)(i << 2)];
        uint8_t tile = s_oam[(uint8_t)((i << 2) + 1)];
        uint8_t attr = s_oam[(uint8_t)((i << 2) + 2)];
        uint8_t sx   = s_oam[(uint8_t)((i << 2) + 3)];
        if (sy >= 239u) { continue; }

        uint16_t bank = sp_tile;
        uint8_t  tnum = tile;
        if (tall)
        {
            bank = (tile & 1u) ? 256u : 0u;
            tnum = (uint8_t)(tile & 0xFEu);
        }
        uint8_t px      = (uint8_t)(sx >> 2);
        uint8_t py      = (uint8_t)((uint16_t)(sy + 1u) >> 2);
        uint8_t pal_idx = (uint8_t)(16u + ((attr & 0x03u) << 2));
        bool    behind  = (attr & 0x20u) != 0u;
        bool    hflip   = (attr & 0x40u) != 0u;
        uint8_t col[4];
        col[1] = (uint8_t)(s_pal[pal_idx + 1u] & 0x3Fu);
        col[2] = (uint8_t)(s_pal[pal_idx + 2u] & 0x3Fu);
        col[3] = (uint8_t)(s_pal[pal_idx + 3u] & 0x3Fu);

        uint8_t qy, qx;
        for (qy = 0u; qy < h; qy++)
        {
            uint8_t y = (uint8_t)(py + qy);
            if (y >= DISP_H) { continue; }
            uint8_t  sq = (attr & 0x80u) ? (uint8_t)(h - 1u - qy) : qy;    /* V flip (whole sprite) */
            uint8_t  qb = (uint8_t)(s_quad[bank + (uint8_t)(tnum + (sq >> 1))] >> ((sq & 1u) << 2));
            uint8_t *row = &fb[(uint16_t)y * DISP_W];
            for (qx = 0u; qx < 2u; qx++)
            {
                uint8_t x = (uint8_t)(px + qx);
                if (x >= DISP_W) { continue; }
                uint8_t c = (uint8_t)(((hflip != (qx != 0u)) ? (qb >> 2) : qb) & 3u);
                if (c == 0u) { continue; }
                if (behind && ((row[x] & FB_BG_OPAQUE) != 0u)) { continue; }
                row[x] = (uint8_t)(col[c] | (row[x] & FB_BG_OPAQUE));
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
    bool    all    = s_all_dirty || (fb != s_l_fb) || (ctrl_k != s_l_ctrl) || (mask_k != s_l_mask) ||
                     (s_top_ycell != s_l_y) || (s_split_row != s_l_sr);
    uint8_t n, r, k;
    uint8_t bg_col = (uint8_t)(s_pal[0] & 0x3Fu);
#ifdef PPU_PROF
    uint32_t t0 = timer_cyc_now();
#endif

    for (n = 0u; n < 4u; n++) { s_ntb[n] = mirror_nt((uint16_t)(0x2000u + ((uint16_t)n << 10))); }
    s_bgt = (s_ctrl & 0x10u) ? 256u : 0u;
    for (n = 0u; n < 4u; n++)
    {
        s_bgc[n][0] = bg_col;
        for (k = 1u; k < 4u; k++) { s_bgc[n][k] = (uint8_t)((s_pal[(n << 2) + k] & 0x3Fu) | FB_BG_OPAQUE); }
    }

    /* Which rows need work */
    if (all)
    {
        memset(s_plan, PLAN_FULL, sizeof(s_plan));
    }
    else
    {
        uint8_t lo[2][2], hi[2][2];
        uint8_t ycell = s_top_ycell;
        for (k = 0u; k < 2u; k++)
        {
            uint8_t x = (k == 0u) ? s_top_xcell : s_split_xcell;
            vis_range(x, 0u, &lo[k][0], &hi[k][0]);
            vis_range(x, 1u, &lo[k][1], &hi[k][1]);
        }
        for (r = 0u; r < DISP_H; r++)
        {
            int8_t pl = 0;
            if (bg_on)
            {
                uint8_t reg  = (r < s_split_row) ? 0u : 1u;
                uint8_t nt_y = (ycell >= 60u) ? 2u : 0u;
                uint8_t ty   = (uint8_t)(((nt_y != 0u) ? (uint8_t)(ycell - 60u) : ycell) >> 1);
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
            ycell = (ycell >= 119u) ? 0u : (uint8_t)(ycell + 1u);
        }
    }

    /* Rows holding sprites now or at the last render are redrawn */
    {
        uint8_t h = ((s_ctrl & 0x20u) != 0u) ? 4u : 2u;
        int8_t  i;
        for (r = 0u; r < DISP_H; r++) { if (s_spr_rows[r] != 0u) { s_plan[r] = PLAN_FULL; } }
        memset(s_spr_rows, 0, sizeof(s_spr_rows));
        if (spr_on)
        {
            for (i = 0; i < 64; i++)
            {
                uint8_t sy = s_oam[(uint8_t)(i << 2)];
                if (sy >= 239u) { continue; }
                uint8_t py = (uint8_t)((uint16_t)(sy + 1u) >> 2);
                for (k = 0u; k < h; k++)
                {
                    uint8_t y = (uint8_t)(py + k);
                    if (y < DISP_H) { s_spr_rows[y] = 1u; s_plan[y] = PLAN_FULL; }
                }
            }
        }
    }
#ifdef PPU_PROF
    uint32_t t1 = timer_cyc_now();
    ppu_prof_plan += t1 - t0;
#endif

    /* Background */
    {
        uint8_t ycell = s_top_ycell;
        for (r = 0u; r < DISP_H; )
        {
            int8_t   pl   = s_plan[r];
            s_qtab = ((r < s_split_row) && (s_split_row < DISP_H)) ? s_quad_h : s_quad;
            uint8_t  xb   = (r < s_split_row) ? s_top_xcell : s_split_xcell;
            uint8_t *out  = &fb[(uint16_t)r * DISP_W];
            uint8_t  step = 1u;
            if (pl == 0)
            {
                /* keep */
            }
            else if (!bg_on)
            {
                memset(out, bg_col, DISP_W);
            }
            else if (pl == PLAN_FULL)
            {
                uint8_t yc = (ycell >= 60u) ? (uint8_t)(ycell - 60u) : ycell;
                if (((yc & 1u) == 0u) && ((uint8_t)(r + 1u) < DISP_H) && (s_plan[r + 1u] == PLAN_FULL) &&
                    (((uint8_t)(r + 1u) < s_split_row) == (r < s_split_row)))
                {
                    draw_cells(out, out + DISP_W, xb, 0u, DISP_W - 1u, ycell);
                    step = 2u;
#ifdef PPU_PROF
                    ppu_prof_full += 2u;
#endif
                }
                else
                {
                    draw_cells(out, NULL, xb, 0u, DISP_W - 1u, ycell);
#ifdef PPU_PROF
                    ppu_prof_full++;
#endif
                }
            }
            else if (pl > 0)
            {
                memmove(out, out + pl, (uint16_t)(DISP_W - (uint8_t)pl));
                draw_cells(out, NULL, xb, (uint8_t)(DISP_W - (uint8_t)pl), DISP_W - 1u, ycell);
#ifdef PPU_PROF
                ppu_prof_shift++;
#endif
            }
            else
            {
                uint8_t m = (uint8_t)(-pl);
                memmove(out + m, out, (uint16_t)(DISP_W - m));
                draw_cells(out, NULL, xb, 0u, (uint8_t)(m - 1u), ycell);
#ifdef PPU_PROF
                ppu_prof_shift++;
#endif
            }
            r = (uint8_t)(r + step);
            while (step-- != 0u) { ycell = (ycell >= 119u) ? 0u : (uint8_t)(ycell + 1u); }
        }
    }
#ifdef PPU_PROF
    uint32_t t2 = timer_cyc_now();
    ppu_prof_bg += t2 - t1;
#endif

    if (spr_on)
    {
        render_sprites(fb);
    }
#ifdef PPU_PROF
    ppu_prof_spr += timer_cyc_now() - t2;
    ppu_prof_n++;
#endif

    s_l_xt      = s_top_xcell;
    s_l_xs      = s_split_xcell;
    s_l_sr      = s_split_row;
    s_l_y       = s_top_ycell;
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
    h->split_row = s_split_row;
    h->y         = s_top_ycell;
}
