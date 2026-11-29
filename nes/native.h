#ifndef NES_NATIVE_H_
#define NES_NATIVE_H_
/* Native 256x240 mode: a terminal cell (128 x 60) is an octant of 2x4 NES pixels, one pixel per sub-block.
 * Everything big lives in one block of upper FRAM that the linker does not touch (lnk_msp430fr5994.cmd keeps
 * 0x29C00..0x42800 out of FRAM2); it is reached through a constant pointer. It is not initialised by the C
 * runtime and lies in the MPU's read/execute segment, so main() makes that segment writable at boot. */
#include <stdint.h>
#include <stdbool.h>

#define N_W        128u                 /* terminal columns */
#define N_ROWS     60u                  /* terminal rows (4 NES pixels each) */
#define N_PW       256u                 /* framebuffer row: one byte per NES pixel */
#define N_FB_SIZE  (256ul * 240ul)

#ifdef __MSP430__
/* Offsets are added as long constants to an address constant, never to a pointer: pointer arithmetic in this data
 * model is 16 bits wide, so (ptr + 0x16800UL) would wrap to ptr + 0x6800. */
#define NAT_AT(off) ((uint8_t *)(0x29C00UL + (unsigned long)(off)))
#else
#define NAT_MEM_SIZE 0x18C00UL
extern uint8_t g_nat_mem[NAT_MEM_SIZE];
#define NAT_AT(off) (g_nat_mem + (off))
#endif

/* Layout of the block (offsets from NAT_MEM) */
#define NAT_FB      NAT_AT(0)                                       /* 61440: NES colour per pixel, ring of 128 cells per terminal row */
#define NAT_PREV    ((uint16_t *)NAT_AT(0x0F000UL))             /* 15360: what the terminal shows: fg | bg << 8 */
#define NAT_PREVM   NAT_AT(0x12C00UL)                           /*  7680: octant pattern shown */
#define NAT_FLG     NAT_AT(0x14A00UL)                           /*  7680: per cell, bit 0 = redraw (dirty), bit 1 = held sprite pixels */
#define NAT_BGN     ((uint16_t *)NAT_AT(0x16800UL))             /*  8192: per tile 8 cells (2x4 px, 2 bits each) */
#define NAT_ROFF    NAT_AT(0x18800UL)                           /*    60: fb ring offset per row */
#define NAT_POFF    NAT_AT(0x18840UL)                           /*    60: prev ring offset per row */
#define NAT_DUSED   NAT_AT(0x18880UL)                           /*    60: row has dirty flags */
#define NAT_NW      ((uint16_t *)NAT_AT(0x18900UL))             /*   256: scratch row (colours) */
#define NAT_NM      NAT_AT(0x18A00UL)                           /*   128: scratch row (patterns) */
#define NAT_DLO     NAT_AT(0x18B00UL)                           /*    60: per row, first / last cell with flag bit 0 (lo > hi = none) */
#define NAT_DHI     NAT_AT(0x18B40UL)
#define NAT_OLO     NAT_AT(0x18B80UL)                           /*    60: per row, first / last cell with flag bit 1 */
#define NAT_OHI     NAT_AT(0x18BC0UL)

/* Own memset / memmove for the block: the C library's take 16-bit pointers in this data model and would truncate
 * 0x29C00.. to 0x9C00.. (writing over low FRAM). Plain loops use the 20-bit pointer. */
static inline void nat_set(uint8_t *p, uint8_t v, uint16_t n) { while (n-- != 0u) { *p++ = v; } }
static inline void nat_move(uint8_t *d, const uint8_t *s, uint16_t n)
{
    if (d < s) { while (n-- != 0u) { *d++ = *s++; } }
    else       { d += n; s += n; while (n-- != 0u) { *--d = *--s; } }
}

#endif
