#include "nes/ppu.h"
#include "nes/display.h"
#include <string.h>

/* PPU memory in FRAM */
#pragma PERSISTENT(s_nt)
static uint8_t s_nt[2048] = { 0 };
#pragma PERSISTENT(s_oam)
static uint8_t s_oam[256] = { 0 };

#pragma PERSISTENT(s_quad)
static uint8_t        s_quad[512] = { 0 };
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
    if (addr < 0x3F00u) { s_nt[mirror_nt(addr)] = v; return; }
    uint8_t p = (uint8_t)(addr & 0x1Fu);
    if ((p & 0x13u) == 0x10u) { p &= 0x0Fu; }
    s_pal[p] = (uint8_t)(v & 0x3Fu);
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
 * Only used at boot to fill s_quad.
 */
static uint8_t sample_tile_quad(uint16_t chr_off, uint8_t qx, uint8_t qy)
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
        uint8_t  v = 0u, q;
        for (q = 0u; q < 4u; q++)
        {
            v |= (uint8_t)(sample_tile_quad(off, (uint8_t)(q & 1u), (uint8_t)(q >> 1)) << (q << 1));
        }
        s_quad[t] = v;
    }
}

/*
 * fb cells hold NES palette indices; bit 7 marks an opaque background pixel
 * (used for sprite priority, masked off by the display).
 */
#define FB_BG_OPAQUE 0x80u

static void render_bg(uint8_t *fb)
{
    uint16_t bg_tile = (s_ctrl & 0x10u) ? 256u : 0u;
    uint8_t  bg_col = (uint8_t)(s_pal[0] & 0x3Fu);
    uint16_t nt_base[4];
    uint8_t  n, r, c;

    for (n = 0u; n < 4u; n++) { nt_base[n] = mirror_nt((uint16_t)(0x2000u + ((uint16_t)n << 10))); }

    uint8_t ycell = s_top_ycell;
    for (r = 0u; r < DISP_H; r++)
    {
        uint8_t  xbase  = (r < s_split_row) ? s_top_xcell : s_split_xcell;
        uint8_t  nt_y   = (ycell >= 60u) ? 2u : 0u;
        uint8_t  yc     = (nt_y != 0u) ? (uint8_t)(ycell - 60u) : ycell;
        uint8_t  ty     = (uint8_t)(yc >> 1);
        uint8_t  qy     = (uint8_t)(yc & 1u);
        uint16_t t_off  = (uint16_t)((uint16_t)ty << 5);
        uint16_t a_off  = (uint16_t)(0x03C0u + ((uint16_t)(ty >> 2) << 3));
        uint8_t  ash_y  = (uint8_t)((ty & 2u) << 1);
        uint8_t  qsh    = (uint8_t)(qy << 2);
        uint8_t *out    = &fb[(uint16_t)r * DISP_W];
        uint8_t  xcell  = xbase;
        uint8_t  cl[4];
        uint8_t  qb = 0u;
        cl[0] = bg_col;

        for (c = 0u; c < DISP_W; c++)
        {
            xcell &= 0x7Fu;
            if (((xcell & 1u) == 0u) || (c == 0u))
            {
                uint16_t base = nt_base[nt_y | (uint8_t)(xcell >> 6)];
                uint8_t  tx   = (uint8_t)((xcell & 0x3Fu) >> 1);
                uint8_t  tile = s_nt[base + t_off + tx];
                uint8_t  attr = s_nt[base + a_off + (tx >> 2)];
                uint8_t  pal  = (uint8_t)(((attr >> (ash_y | (tx & 2u))) & 0x03u) << 2);
                cl[1] = (uint8_t)((s_pal[pal + 1u] & 0x3Fu) | FB_BG_OPAQUE);
                cl[2] = (uint8_t)((s_pal[pal + 2u] & 0x3Fu) | FB_BG_OPAQUE);
                cl[3] = (uint8_t)((s_pal[pal + 3u] & 0x3Fu) | FB_BG_OPAQUE);
                qb = (uint8_t)(s_quad[bg_tile + tile] >> qsh);
            }
            out[c] = cl[((xcell & 1u) ? (qb >> 2) : qb) & 3u];
            xcell++;
        }

        ycell = (ycell >= 119u) ? 0u : (uint8_t)(ycell + 1u);
    }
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
    if ((s_mask & 0x08u) && s_chr)
    {
        render_bg(fb);
    }
    else
    {
        memset(fb, (uint8_t)(s_pal[0] & 0x3Fu), (uint16_t)(DISP_W * DISP_H));
    }

    if ((s_mask & 0x10u) && s_chr)
    {
        render_sprites(fb);
    }
}

void ppu_frame_hint(frame_hint_t *h)
{
    h->x_top     = s_top_xcell;
    h->x_split   = s_split_xcell;
    h->split_row = s_split_row;
    h->y         = s_top_ycell;
}
