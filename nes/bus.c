#include "nes/bus.h"
#include "nes/ppu.h"
#include <string.h>

/* 2 KB NES internal RAM in zero-wait-state MSP430 SRAM */
#pragma DATA_ALIGN(nes_ram, 256)
uint8_t               nes_ram[2048];
const uint8_t        *nes_prg;
uint16_t              nes_prg_mask;

static uint8_t        s_pad1_state;
static uint8_t        s_pad1_shift;
static bool           s_pad_strobe;
static uint16_t       s_stall;        /* CPU cycles owed to OAM DMA */

void nes_bus_init(const uint8_t *prg_rom, uint16_t prg_size,
                  const uint8_t *chr_rom, bool vertical_mirror)
{
    memset(nes_ram, 0, sizeof(nes_ram));
    nes_prg        = prg_rom;
    nes_prg_mask   = (prg_size <= 16384u) ? 0x3FFFu : 0x7FFFu;
    s_pad1_state = 0u;
    s_pad1_shift = 0u;
    s_pad_strobe = false;
    s_stall      = 0u;
    ppu_reset(chr_rom, vertical_mirror);
}

uint16_t nes_bus_take_stall(void)
{
    uint16_t n = s_stall;
    s_stall = 0u;
    return n;
}

void nes_bus_set_pad1(uint8_t buttons)
{
    s_pad1_state = buttons;
}

/* Slow path: the CPU core handles RAM and PRG inline (see bus.h) */
uint8_t nes_bus_read(uint16_t addr)
{
    if (addr < 0x2000u)
    {
        return nes_ram[addr & 0x07FFu];
    }
    if (addr < 0x4000u)
    {
        return ppu_cpu_read((uint16_t)(addr & 7u));
    }
    if (addr == 0x4016u)
    {
        uint8_t v = (uint8_t)(s_pad1_shift & 1u);
        if (!s_pad_strobe) { s_pad1_shift = (uint8_t)((s_pad1_shift >> 1) | 0x80u); }
        else               { s_pad1_shift = s_pad1_state; }
        return v;
    }
    if (addr >= 0x8000u && nes_prg)
    {
        return nes_prg[(uint16_t)(addr & nes_prg_mask)];
    }
    return 0u;
}

void nes_bus_write(uint16_t addr, uint8_t val)
{
    if (addr < 0x2000u)
    {
        nes_ram[addr & 0x07FFu] = val;
        return;
    }
    if (addr < 0x4000u)
    {
        ppu_cpu_write((uint16_t)(addr & 7u), val);
        return;
    }
    if (addr == 0x4014u) /* OAM DMA from $XX00 */
    {
        if (val < 0x20u)
        {
            ppu_oam_dma(&nes_ram[((uint16_t)val << 8) & 0x0700u]);
        }
        s_stall = (uint16_t)(s_stall + 513u);   /* CPU halted during DMA (514 on odd cycles) */
        return;
    }
    if (addr == 0x4016u)
    {
        s_pad_strobe = (val & 1u) != 0u;
        if (s_pad_strobe) { s_pad1_shift = s_pad1_state; }
    }
}

void nes_bus_state(state_io_t io, bool load)
{
    io(nes_ram, sizeof(nes_ram));
    io(&s_pad1_state, 1u);
    io(&s_pad1_shift, 1u);
    io(&s_pad_strobe, 1u);
    if (load) { s_stall = 0u; }
}
