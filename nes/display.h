#ifndef NES_DISPLAY_H_
#define NES_DISPLAY_H_

#include <stdint.h>
#include <stdbool.h>

/* DISPLAY_OCTANTS 1: each terminal cell (64x30) is a Unicode octant (U+1CD00..) of 2x4 dots of 2x2 NES pixels,
 * two colours per cell: 128x120 dots. Needs a font with the octants (Cascadia Mono PL). 0: half blocks, 64x60. */
#ifndef DISPLAY_OCTANTS
#define DISPLAY_OCTANTS 1
#endif

#define DISP_W  64u
#define DISP_H  60u    /* picture rows of 4x4 NES pixels (half-block mode); also the "no split" row of the PPU */
#define DISP_ROWS 30u  /* terminal rows */
#if DISPLAY_OCTANTS
#define FB_SIZE (128u * 120u)   /* framebuffer: one NES palette index per dot, 128 per dot row */
#else
#define FB_SIZE (DISP_W * DISP_H)
#endif

/* DISPLAY_NATIVE 1: also compile the native 256x240 mode (nes/native.h): 128x60 cells, one NES pixel per octant
 * sub-block, scroll in 2-px steps. g_native picks the mode at run time (Ctrl+N toggles); DISPLAY_NATIVE_DEFAULT
 * is the mode after boot. Needs DISPLAY_OCTANTS. */
#ifndef DISPLAY_NATIVE
#define DISPLAY_NATIVE DISPLAY_OCTANTS
#endif
#ifndef DISPLAY_NATIVE_DEFAULT
#define DISPLAY_NATIVE_DEFAULT 0
#endif
#if DISPLAY_NATIVE
extern bool g_native;
#else
#define g_native false
#endif

/* Status bar (rows above the sprite 0 split) as Braille cells: each terminal cell of those rows is 2x4 dots
 * of 2x2 NES pixels, one foreground and one background colour. 0 = off (half blocks only). */
#ifndef HUD_BRAILLE
#define HUD_BRAILLE   (!DISPLAY_OCTANTS)
#endif
#define HUD_MAX_ROWS  6u    /* terminal rows (2 picture rows each) */

/* Scroll state of the frame being presented, in 4-px display cells (from ppu_frame_hint) */
typedef struct
{
    uint8_t x_top;       /* 0..127 horizontal scroll for rows < split_row (native: 0..255, 2-px cells) */
    uint8_t x_split;     /* horizontal scroll for rows >= split_row */
    uint8_t split_row;   /* DISP_H = no split (octants: terminal rows, DISP_ROWS = no split; native: terminal rows, 60 = none) */
    uint8_t y;           /* vertical scroll; a change disables row shifting */
    const uint8_t *dirc; /* octants: DISP_ROWS * DISP_W flags: cells to recompute on top of the plan (sprite spans) */
    const uint8_t *roff; /* octants: per row, ring offset of the framebuffer cells: terminal column c is at (c + roff) & 63 */
    const uint8_t *dused;/* octants: per row, any dirc flag set */
    const int8_t *plan;  /* octants: per terminal row, 0 = not touched since the last present (shift or redraw otherwise) */
    uint8_t hud_rows;    /* terminal rows (from the top) drawn as Braille cells, 0 = none */
    const uint8_t  *hud_dots;   /* hud_rows * DISP_W Braille dot bytes (0 = plain cell from the picture) */
    const uint16_t *hud_col;    /* hud_rows * DISP_W: NES colour of lit dots | NES colour behind << 8 */
} frame_hint_t;

void display_init(void);
/* DISP_W * DISP_H NES palette indices (0..63); bits 6-7 are ignored (the PPU uses bit 7 internally) */
void display_present(const uint8_t *fb_nes_idx, const frame_hint_t *hint); /* hint may be NULL */
bool     display_ready(void);                     /* previous frame fully sent: present won't block */
uint32_t display_tx_bytes(void);                 /* bytes sent by display_present so far (wraps) */

#endif /* NES_DISPLAY_H_ */
