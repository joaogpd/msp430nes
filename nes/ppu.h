#ifndef NES_PPU_H_
#define NES_PPU_H_

#include <stdint.h>
#include <stdbool.h>
#include "nes/display.h"

void    ppu_reset(const uint8_t *chr_rom, bool vertical_mirror);
uint8_t ppu_cpu_read(uint16_t reg);             /* reg = 0..7 ($2000-$2007) */
void    ppu_cpu_write(uint16_t reg, uint8_t v);
void    ppu_oam_dma(const uint8_t *page256);

bool    ppu_enter_vblank(void);                 /* Sets VBlank; returns true if NMI enabled */
void    ppu_exit_vblank(void);
void    ppu_render_frame(uint8_t *fb_64x60);
void    ppu_frame_hint(frame_hint_t *h);        /* scroll used by the last ppu_render_frame */
void    ppu_set_sprite0_hit(void);

#endif /* NES_PPU_H_ */
