#ifndef NES_DISPLAY_H_
#define NES_DISPLAY_H_

#include <stdint.h>
#include <stdbool.h>

#define DISP_W  64u
#define DISP_H  60u

void display_init(void);
/* DISP_W * DISP_H NES palette indices (0..63); bits 6-7 are ignored (the PPU uses bit 7 internally) */
void display_present(const uint8_t *fb_nes_idx);
bool     display_ready(void);                     /* previous frame fully sent: present won't block */
uint32_t display_tx_bytes(void);                 /* bytes sent by display_present so far (wraps) */

#endif /* NES_DISPLAY_H_ */
