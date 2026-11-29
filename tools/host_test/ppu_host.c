#include "nes/ppu.c"
uint8_t g_nat_mem[NAT_MEM_SIZE];
const uint8_t *host_nt(void) { return s_nt; }
uint8_t *host_oam(void) { return s_oam; }
void host_force_full(void) { s_all_dirty = true; }
/* Picture as the terminal sees it: undo the per-row horizontal ring offset (fb layout is history dependent) */
void host_logical(const uint8_t *fb, uint8_t *out)
{
    for (unsigned y = 0; y < 120; y++)
        for (unsigned c = 0; c < 64; c++)
        {
            unsigned d = 2u * ((c + s_roff[y >> 2]) & 63u);
            out[y * 128 + 2 * c] = fb[y * 128 + d]; out[y * 128 + 2 * c + 1] = fb[y * 128 + d + 1];
        }
}
