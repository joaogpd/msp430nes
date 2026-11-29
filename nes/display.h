#ifndef NES_DISPLAY_H_
#define NES_DISPLAY_H_

#include <stdint.h>
#include <stdbool.h>

#define DISP_W  64u
#define DISP_H  60u

/* Status bar (rows above the sprite 0 split) as Braille cells: each terminal cell of those rows is 2x4 dots
 * of 2x2 NES pixels, one foreground and one background colour. 0 = off (half blocks only). */
#ifndef HUD_BRAILLE
#define HUD_BRAILLE   1
#endif
#define HUD_MAX_ROWS  6u    /* terminal rows (2 picture rows each) */

/* Scroll state of the frame being presented, in 4-px display cells (from ppu_frame_hint) */
typedef struct
{
    uint8_t x_top;       /* 0..127 horizontal scroll for rows < split_row */
    uint8_t x_split;     /* horizontal scroll for rows >= split_row */
    uint8_t split_row;   /* DISP_H = no split */
    uint8_t y;           /* vertical scroll; a change disables row shifting */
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
