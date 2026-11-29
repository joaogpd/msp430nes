#include "nes/ppu.h"
#include "nes/display.h"
#include "nes/native.h"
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
/* Sprites: transparent (0) pixels never win a quadrant, so a quadrant is lit from SPR_THR non-zero pixels of 16 */
#ifndef SPR_THR
#define SPR_THR 5u
#endif
#ifndef BG_THR
#define BG_THR 0u    /* 0 = plain majority; else lit from BG_THR non-zero pixels of 16 */
#endif
#pragma PERSISTENT(s_quad_s)
static uint8_t        s_quad_s[512] = { 0 };
#if DISPLAY_OCTANTS
/* Dot tables. Background: per tile half (4x8 px = one terminal cell) 8 dots of 2x2 px, 2 bits each (dot (dx,dy) at
 * bit 2*(dy*2+dx)); [0] = majority (ties to non-zero), [1] = any non-zero pixel lights the dot (status bar text). */
#pragma PERSISTENT(s_bgd)
static uint16_t       s_bgd[2][1024] = { { 0 }, { 0 } };
/* Sprites: per tile 4x4 dots, 2 bits each, dot (dx,dy) at bit 2*(dy*4+dx); lit from SPR_DOT_THR non-zero pixels */
#ifndef SPR_DOT_THR
#define SPR_DOT_THR 2u
#endif
#pragma PERSISTENT(s_spd)
static uint32_t       s_spd[512] = { 0 };
#endif
#pragma PERSISTENT(s_quad_h)
static uint8_t        s_quad_h[512] = { 0 };
#if HUD_BRAILLE
/* Per tile: 4x4 dots of 2x2 pixels (dot lit from DOT_THRESH of 4 pixels; quadrant q = qy*2+qx at bits 4q,
 * dot (dx,dy) at bit dy*2+dx), and the dominant non-zero colour of each quadrant (2 bits). */
#define DOT_THRESH 2u
#pragma PERSISTENT(s_dots)
static uint16_t       s_dots[512] = { 0 };
#pragma PERSISTENT(s_ink)
static uint8_t        s_ink[512] = { 0 };
#pragma PERSISTENT(s_hud_dots)
static uint8_t        s_hud_dots[HUD_MAX_ROWS * DISP_W] = { 0 };
#pragma PERSISTENT(s_hud_col)
static uint16_t       s_hud_col[HUD_MAX_ROWS * DISP_W] = { 0 };
static uint8_t        s_hud_rows;
/* Braille dot bits of a quadrant's 2x2 dots when it is the top / bottom half of a cell */
static const uint8_t k_bt[16] = { 0, 1, 8, 9, 2, 3, 10, 11, 16, 17, 24, 25, 18, 19, 26, 27 };
static const uint8_t k_bb[16] = { 0, 4, 32, 36, 64, 68, 96, 100, 128, 132, 160, 164, 192, 196, 224, 228 };
#endif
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
#if DISPLAY_NATIVE
static uint8_t  s_top_x2;       /* same scroll in 2-px cells, 0..255 (native mode) */
static uint8_t  s_split_x2;
#endif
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

#if DISPLAY_NATIVE
/* Picture mode: true = native 256x240 (128 x 60 cells). No initialiser: low FRAM has no room for the C init
 * record; main() applies DISPLAY_NATIVE_DEFAULT. */
bool g_native;
#endif
static uint8_t s_ntr[2][30];
static uint8_t s_cmin[2] = { 255u, 255u };
static uint8_t s_cmax[2];
static bool    s_all_dirty = true;
#if DISPLAY_OCTANTS
static uint8_t s_pal_dirty;    /* bit per background palette whose colours changed (backdrop changes redraw everything) */
#endif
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
    if (s_pal[p] != v)
    {
        s_pal[p] = v;
#if DISPLAY_OCTANTS
        /* sprites are redrawn every render; entries 4, 8, 12 are never shown; only the backdrop affects every cell */
        if (p == 0u) { s_all_dirty = true; }
        else if ((p < 16u) && ((p & 3u) != 0u)) { s_pal_dirty |= (uint8_t)(1u << (p >> 2)); }
#else
        s_all_dirty = true;
#endif
    }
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
#if DISPLAY_OCTANTS
static void build_dots(void);
#endif
#if DISPLAY_NATIVE
static void build_native(void);
#endif

void ppu_reset(const uint8_t *chr_rom, bool vertical_mirror)
{
    s_chr         = chr_rom;
    if (s_chr) { build_quads();
#if DISPLAY_OCTANTS
        build_dots();
#endif
#if DISPLAY_NATIVE
        build_native();
#endif
    }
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
#if DISPLAY_NATIVE
    s_top_x2 = 0u; s_split_x2 = 0u;
#endif
    s_split_row   = DISP_H;
    s_hit_row     = DISP_H;
    s_hit         = false;
    memset(s_pal, 0x0Fu, sizeof(s_pal));
    s_all_dirty   = true;
}

void ppu_state(state_io_t io, bool load)
{
    io(s_nt, sizeof(s_nt));
    io(s_oam, sizeof(s_oam));
    io(s_pal, sizeof(s_pal));
    io(&s_ctrl, 1u); io(&s_mask, 1u); io(&s_status, 1u); io(&s_oam_addr, 1u); io(&s_vram_buf, 1u);
    io(&s_v, 2u); io(&s_t, 2u); io(&s_fine_x, 1u); io(&s_w, 1u);
    io(&s_top_xcell, 1u); io(&s_top_ycell, 1u); io(&s_split_xcell, 1u);
    io(&s_split_row, 1u); io(&s_hit_row, 1u); io(&s_hit, 1u);
    if (load)
    {
        s_all_dirty = true;
#if DISPLAY_OCTANTS
        s_pal_dirty = 0xFFu;
#endif
#if DISPLAY_NATIVE
        s_top_x2 = (uint8_t)(s_top_xcell << 1); s_split_x2 = (uint8_t)(s_split_xcell << 1);
#endif
    }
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

#if DISPLAY_NATIVE
static uint8_t x2_of(uint16_t t, uint8_t fine_x)
{
    uint16_t x = (uint16_t)(((t & 0x0400u) >> 2) | ((t & 0x001Fu) << 3) | fine_x);   /* 0..511 */
    return (uint8_t)(x >> 1);
}
#endif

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
#if DISPLAY_NATIVE
        s_split_x2    = x2_of(s_t, s_fine_x);
#endif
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
#if DISPLAY_NATIVE
    s_top_x2    = x2_of(s_t, s_fine_x);
#endif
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

#if HUD_BRAILLE
/* 2x2 dots of the 4x4 quadrant (qx, qy) of an 8x8 tile */
static uint8_t sample_dots(uint16_t chr_off, uint8_t qx, uint8_t qy)
{
    const uint8_t *p = &s_chr[chr_off + ((uint16_t)qy << 2)];
    uint8_t shift = (qx == 0u) ? 4u : 0u;
    uint8_t d = 0u, dy, dx, r;
    for (dy = 0u; dy < 2u; dy++)
    {
        for (dx = 0u; dx < 2u; dx++)
        {
            uint8_t n = 0u;
            for (r = 0u; r < 2u; r++)
            {
                uint8_t v = (uint8_t)((uint8_t)(p[(dy << 1) + r] | p[(dy << 1) + r + 8u]) >> shift);
                n = (uint8_t)(n + ((v >> (3u - (dx << 1))) & 1u) + ((v >> (2u - (dx << 1))) & 1u));
            }
            if (n >= DOT_THRESH) { d |= (uint8_t)(1u << ((dy << 1) | dx)); }
        }
    }
    return d;
}
#endif

#if DISPLAY_OCTANTS
/* Colour (0..3) of the 2x2 pixels at (px, py) of a tile: majority with ties to non-zero (thr 0), else the
 * dominant non-zero colour if at least thr pixels are non-zero. Boot only. */
static uint8_t pix_dot(uint16_t off, uint8_t px, uint8_t py, uint8_t thr)
{
    uint8_t n[4] = { 0u, 0u, 0u, 0u }, y, x, best = 1u;
    for (y = 0u; y < 2u; y++)
    {
        for (x = 0u; x < 2u; x++)
        {
            uint8_t sh = (uint8_t)(7u - (px + x));
            n[((s_chr[off + py + y] >> sh) & 1u) | (((s_chr[off + py + y + 8u] >> sh) & 1u) << 1)]++;
        }
    }
    if (n[2] > n[best]) { best = 2u; }
    if (n[3] > n[best]) { best = 3u; }
    if (thr == 0u) { return (n[best] >= n[0]) ? best : 0u; }
    return ((uint8_t)(n[1] + n[2] + n[3]) >= thr) ? best : 0u;
}

static void build_dots(void)
{
    uint16_t t;
    for (t = 0u; t < 512u; t++)
    {
        uint16_t off = (uint16_t)(t << 4);
        uint8_t  h, dx, dy;
        uint32_t sd = 0u;
        for (h = 0u; h < 2u; h++)
        {
            uint16_t a = 0u, b = 0u;
            for (dy = 0u; dy < 4u; dy++)
            {
                for (dx = 0u; dx < 2u; dx++)
                {
                    uint8_t sh = (uint8_t)(((dy << 1) | dx) << 1);
                    a |= (uint16_t)((uint16_t)pix_dot(off, (uint8_t)((h << 2) | (dx << 1)), (uint8_t)(dy << 1), 0u) << sh);
                    b |= (uint16_t)((uint16_t)pix_dot(off, (uint8_t)((h << 2) | (dx << 1)), (uint8_t)(dy << 1), 1u) << sh);
                }
            }
            s_bgd[0][(t << 1) | h] = a;
            s_bgd[1][(t << 1) | h] = b;
        }
        for (dy = 0u; dy < 4u; dy++)
        {
            for (dx = 0u; dx < 4u; dx++)
            {
                sd |= (uint32_t)pix_dot(off, (uint8_t)(dx << 1), (uint8_t)(dy << 1), SPR_DOT_THR) << ((dy << 3) | (dx << 1));
            }
        }
        s_spd[t] = sd;
    }
}
#endif

/* Quadrant colours of all 512 CHR tiles, 2 bits each: quadrant (qy*2+qx) at bits 2*(qy*2+qx) */
static void build_quads(void)
{
    uint16_t t;
    for (t = 0u; t < 512u; t++)
    {
        uint16_t off = (uint16_t)(t << 4);
        uint8_t  v = 0u, h = 0u, sv = 0u, q;
        for (q = 0u; q < 4u; q++)
        {
            v |= (uint8_t)(sample_tile_quad(off, (uint8_t)(q & 1u), (uint8_t)(q >> 1), BG_THR) << (q << 1));
            sv |= (uint8_t)(sample_tile_quad(off, (uint8_t)(q & 1u), (uint8_t)(q >> 1), SPR_THR) << (q << 1));
            h |= (uint8_t)(sample_tile_quad(off, (uint8_t)(q & 1u), (uint8_t)(q >> 1), HUD_THRESH) << (q << 1));
        }
        s_quad[t] = v;
        s_quad_s[t] = sv;
        s_quad_h[t] = h;
#if HUD_BRAILLE
        {
            uint16_t dv = 0u;
            uint8_t  iv = 0u;
            for (q = 0u; q < 4u; q++)
            {
                dv |= (uint16_t)((uint16_t)sample_dots(off, (uint8_t)(q & 1u), (uint8_t)(q >> 1)) << (q << 2));
                iv |= (uint8_t)(sample_tile_quad(off, (uint8_t)(q & 1u), (uint8_t)(q >> 1), 1u) << (q << 1));
            }
            s_dots[t] = dv;
            s_ink[t]  = iv;
        }
#endif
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
static uint16_t s_bgt;
#if HUD_BRAILLE
static uint8_t  s_hud_need;        /* bit per HUD terminal row whose Braille cells must be recomputed */
#endif             /* background pattern table base (tile index) */
static int8_t   s_plan[DISP_H];    /* 0 = keep row, PLAN_FULL = redraw, else horizontal shift in cells */
static uint8_t  s_spr_rows[DISP_H];/* rows covered by sprites at the last render */

/* Scroll and mode at the last render, to detect what changed */
static uint8_t        s_l_xt, s_l_xs, s_l_sr, s_l_y, s_l_ctrl, s_l_mask;
static const uint8_t *s_l_fb;

#ifdef PPU_PROF
uint32_t ppu_prof_plan, ppu_prof_bg, ppu_prof_spr;
uint16_t ppu_prof_full, ppu_prof_shift, ppu_prof_n;
#endif

#if !DISPLAY_OCTANTS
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

#if HUD_BRAILLE
/* Braille cells of terminal row hr (picture rows 2hr, 2hr+1), at the top scroll position */
static void render_hud_row(uint8_t hr, uint8_t bg_col)
{
    uint8_t c, k;
    for (c = 0u; c < DISP_W; c++)
    {
        uint8_t xc = (uint8_t)((s_top_xcell + c) & 0x7Fu);
        uint8_t nib[2], fgc = bg_col;
        bool    have_fg = false;
        for (k = 0u; k < 2u; k++)
        {
            uint8_t  yc   = (uint8_t)(s_top_ycell + (hr << 1) + k);
            uint8_t  nt_y;
            uint8_t  ty, tx, qi, ink;
            uint16_t base;
            uint8_t  tile, attr;
            if (yc >= 120u) { yc = (uint8_t)(yc - 120u); }
            nt_y = (yc >= 60u) ? 2u : 0u;
            if (nt_y != 0u) { yc = (uint8_t)(yc - 60u); }
            ty   = (uint8_t)(yc >> 1);
            tx   = (uint8_t)((xc & 0x3Fu) >> 1);
            base = s_ntb[nt_y | (uint8_t)(xc >> 6)];
            tile = s_nt[base + ((uint16_t)ty << 5) + tx];
            attr = s_nt[base + 0x03C0u + ((uint16_t)(ty >> 2) << 3) + (tx >> 2)];
            qi   = (uint8_t)(((yc & 1u) << 1) | (xc & 1u));
            nib[k] = (uint8_t)((s_dots[s_bgt + tile] >> (qi << 2)) & 15u);
            ink  = (uint8_t)((s_ink[s_bgt + tile] >> (qi << 1)) & 3u);
            if ((ink != 0u) && !have_fg)
            {
                fgc = (uint8_t)(s_bgc[(attr >> (((ty & 2u) << 1) | (tx & 2u))) & 3u][ink] & 0x3Fu);
                have_fg = true;
            }
        }
        s_hud_dots[(uint16_t)hr * DISP_W + c] = (uint8_t)(k_bt[nib[0]] | k_bb[nib[1]]);
        s_hud_col[(uint16_t)hr * DISP_W + c]  = (uint16_t)(fgc | ((uint16_t)bg_col << 8));
    }
}
#endif

#endif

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

#if DISPLAY_NATIVE
#include "nes/ppu_nat.inc"
#endif
#if DISPLAY_OCTANTS
#include "nes/ppu_oct.inc"
#else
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
            uint8_t  qb = (uint8_t)(s_quad_s[bank + (uint8_t)(tnum + (sq >> 1))] >> ((sq & 1u) << 2));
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

#if HUD_BRAILLE
    s_hud_rows = (bg_on && (s_split_row < DISP_H)) ? (uint8_t)(s_split_row >> 1) : 0u;
    if (s_hud_rows > HUD_MAX_ROWS) { s_hud_rows = HUD_MAX_ROWS; }
    for (r = 0u; r < s_hud_rows; r++)
    {
        s_hud_need |= (uint8_t)((all || (s_plan[r << 1] != 0) || (s_plan[(r << 1) + 1u] != 0)) ? (1u << r) : 0u);
    }
#endif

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
#if HUD_BRAILLE
    for (r = 0u; r < s_hud_rows; r++)
    {
        if ((s_hud_need & (1u << r)) != 0u) { render_hud_row(r, bg_col); }
    }
    s_hud_need = 0u;
#endif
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
    h->plan      = 0;
    h->dirc      = 0;
    h->dused     = 0;
    h->roff      = 0;
#if HUD_BRAILLE
    h->hud_rows  = s_hud_rows;
    h->hud_dots  = s_hud_dots;
    h->hud_col   = s_hud_col;
#else
    h->hud_rows  = 0u;
    h->hud_dots  = 0;
    h->hud_col   = 0;
#endif
}
#endif
