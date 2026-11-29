#ifndef NES_BUS_H_
#define NES_BUS_H_

#include <stdint.h>
#include <stdbool.h>

/* NES controller bitmasks (A, B, Select, Start, Up, Down, Left, Right) */
#define NES_BTN_A       0x01u
#define NES_BTN_B       0x02u
#define NES_BTN_SELECT  0x04u
#define NES_BTN_START   0x08u
#define NES_BTN_UP      0x10u
#define NES_BTN_DOWN    0x20u
#define NES_BTN_LEFT    0x40u
#define NES_BTN_RIGHT   0x80u

void    nes_bus_init(const uint8_t *prg_rom, uint16_t prg_size,
                     const uint8_t *chr_rom, bool vertical_mirror);
void    nes_bus_set_pad1(uint8_t buttons);
uint16_t nes_bus_take_stall(void);              /* returns and clears pending DMA stall cycles */
uint8_t nes_bus_read(uint16_t addr);
void    nes_bus_write(uint16_t addr, uint8_t val);

/* Fast-path data for the CPU core: 2 KB RAM ($0000-$1FFF mirrored), PRG ROM ($8000-$FFFF) */
/* Save state: io(live, len) copies len bytes of live state to/from the slot (see savestate.h) */
typedef void (*state_io_t)(void *live, uint16_t len);
void nes_bus_state(state_io_t io, bool load);

extern uint8_t        nes_ram[2048];
extern const uint8_t *nes_prg;
extern uint16_t       nes_prg_mask;

static inline uint8_t nes_bus_read_fast(uint16_t addr)
{
    if (addr & 0x8000u) { return nes_prg[addr & nes_prg_mask]; }
    if (addr < 0x2000u) { return nes_ram[addr & 0x07FFu]; }
    return nes_bus_read(addr);
}

#endif /* NES_BUS_H_ */
