/* Host differential test: old switch core vs new table core on SMB.
 * Build with -DOLD, -DNEW_NOIDLE or -DNEW. Prints one line per frame:
 * frame, RAM hash, nametable hash, [regs]. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#ifdef OLD
#include "oldcpu.c"
#else
#define CPU6502_HOST_TEST 1
#ifdef HIST
static unsigned long g_hist[256];
#define CPU6502_TRACE() (g_hist[*pc]++)
#else
#define CPU6502_TRACE()
#endif
#ifdef NEW_NOIDLE
#define CPU6502_IDLE_ENABLED 0
#else
#define CPU6502_IDLE_ENABLED 1
#endif
#include "nes/cpu6502.c"
#endif
#include "nes/bus.c"
#include "nes/ppu.h"
void host_force_full(void);
void host_logical(const uint8_t *fb, uint8_t *out);
const uint8_t *host_nt(void);
uint8_t *host_oam(void);
#include "nes/rom_data.h"
#ifdef NEW
/* Save state test: SAVE_AT=n LOAD_AT=m: after frame n save, after frame m load and replay from n+1 */
#define SS_HOST 1
static uint16_t crc16(const void *d, uint16_t len, uint16_t crc)
{
    const uint8_t *p = d;
    while (len--) { crc ^= (uint16_t)*p++ << 8; for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1; }
    return crc;
}
#define CRC16_SEED 0xFFFFu
#include "nes/savestate.h"
static uint16_t g_hs;
static void io_hash(void *p, uint16_t n) { g_hs = crc16(p, n, g_hs); }
static uint32_t g_cs;
static void io_fnv(void *p, uint16_t n) { const uint8_t *b = p; while (n--) { g_cs = (g_cs ^ *b++) * 16777619u; } }
static uint16_t state_hash(void) { g_hs = 0xFFFFu; cpu6502_state(io_hash, false); nes_bus_state(io_hash, false); ppu_state(io_hash, false); return g_hs; }
#endif

#define FRAME_CYCLES  29780u
#define VBLANK_CYCLES 2273u

static uint32_t fnv(const uint8_t *p, size_t n) { uint32_t h = 2166136261u; while (n--) { h = (h ^ *p++) * 16777619u; } return h; }

static uint8_t pad_for(int f)
{
    uint8_t b = 0;
    if (f >= 100 && f < 104) b |= NES_BTN_START;
    if (f >= 180) b |= NES_BTN_RIGHT;
    if (f >= 180 && (f % 50) < 20) b |= NES_BTN_A;
    if (f >= 400 && (f % 90) < 30) b |= NES_BTN_B;
    return b;
}

int main(int argc, char **argv)
{
    int frames = (argc > 1) ? atoi(argv[1]) : 1500;
    int gap = (argc > 2) ? atoi(argv[2]) : 1;
    uint64_t instrs = 0;
    nes_bus_init(k_rom_prg, ROM_PRG_SIZE, k_rom_chr, ROM_VERT_MIRROR != 0);
#ifdef OLD
    old_reset();
#else
    cpu6502_reset();
#endif
#ifdef NEW
    if (getenv("SAVE_AT")) fprintf(stderr, "load with empty slot: %d (1 = none)\n", ss_load(ss_rom_id(k_rom_prg, ROM_PRG_SIZE, k_rom_chr, sizeof k_rom_chr)));
#endif
    for (int f = 0; f < frames; f++)
    {
        nes_bus_set_pad1(pad_for(f));
        ppu_exit_vblank();
#ifdef OLD
        uint16_t cyc = 0;
        while (cyc < 3500u) { cyc += old_step(); instrs++; }
        ppu_set_sprite0_hit();
        while (cyc < FRAME_CYCLES - VBLANK_CYCLES) { cyc += old_step(); instrs++; }
        if (ppu_enter_vblank()) old_nmi();
        cyc = 0;
        while (cyc < VBLANK_CYCLES) { cyc += old_step(); instrs++; }
        uint8_t regs[6] = { oc.a, oc.x, oc.y, oc.sp, (uint8_t)(oc.p | 0x30), (uint8_t)(oc.pc >> 8) };
        uint16_t pc = oc.pc;
#else
        uint16_t cyc = cpu6502_run(3500u);
        ppu_set_sprite0_hit();
        if (cyc < FRAME_CYCLES - VBLANK_CYCLES) (void)cpu6502_run((uint16_t)(FRAME_CYCLES - VBLANK_CYCLES - cyc));
        if (ppu_enter_vblank()) cpu6502_nmi();
        (void)cpu6502_run(VBLANK_CYCLES);
        uint8_t regs[6] = { s_a, s_x, s_y, s_sp, (uint8_t)(get_p() | 0x30), 0 };
        uint16_t pc = PC16(s_pcp);
#endif
        static uint8_t fb[FB_SIZE];
#ifdef NEW
        static int did_load = 0;
        (void)0;
#endif
        if (getenv("WIPE_AT") && f == atoi(getenv("WIPE_AT"))) memset(fb, 0xEE, sizeof fb);
        if (getenv("FORCE_FULL") || (getenv("FULL_AT") && f == atoi(getenv("FULL_AT")))) host_force_full();
        if (f % gap == 0) ppu_render_frame(fb);
        if (f == 120 || f == 600 || (getenv("DUMP_AT") && f == atoi(getenv("DUMP_AT")))) {
            char fn[32]; sprintf(fn, "fb_%d.bin", f);
            FILE *o = fopen(fn, "wb"); fwrite(fb, 1, sizeof fb, o); fclose(o);
            uint8_t *s0 = host_oam();
            fprintf(stderr, "f%d spr0 y=%u t=%02x a=%02x x=%u\n", f, s0[0], s0[1], s0[2], s0[3]);
        }
        static uint8_t lfb[FB_SIZE]; host_logical(fb, lfb);
        printf("%d fb=%08x ram=%08x nt=%08x", f, (unsigned)fnv(lfb + 64 * (getenv("HASH_FROM") ? atoi(getenv("HASH_FROM")) : 0), sizeof fb - 64 * (getenv("HASH_FROM") ? atoi(getenv("HASH_FROM")) : 0)), (unsigned)fnv(nes_ram, sizeof nes_ram), (unsigned)fnv(host_nt(), 2048));
#ifdef NEW
        printf(" sh=%04x", state_hash());
        g_cs = 2166136261u; cpu6502_state(io_fnv, false); ppu_state(io_fnv, false);
        printf(" cs=%08x", (unsigned)g_cs);   /* same as the board's CPU_SELFTEST frame lines */
#endif
#ifndef NEW
        printf(" a=%02x x=%02x y=%02x sp=%02x p=%02x pc=%04x", regs[0], regs[1], regs[2], regs[3], regs[4], pc);
#else
        (void)regs; (void)pc;
#endif
        printf("\n");
#ifdef NEW
        {
            const char *sa = getenv("SAVE_AT"), *la = getenv("LOAD_AT");
            uint16_t id = (sa || la) ? ss_rom_id(k_rom_prg, ROM_PRG_SIZE, k_rom_chr, sizeof k_rom_chr) : 0;
            if (sa && f == atoi(sa)) { fprintf(stderr, "save at %d: %d (payload %u)\n", f, ss_save(id), s_ss.h.length); }
            if (la && f == atoi(la) && !did_load) {
                did_load = 1;
                if (getenv("CORRUPT")) s_ss.data[1000] ^= 1;
                fprintf(stderr, "load at %d: %d\n", f, ss_load(id));
                printf("--LOADED\n");
                f = atoi(sa);
            }
        }
#endif
    }
#ifndef OLD
    instrs = cpu6502_instrs;
    fprintf(stderr, "idle cycles %llu of %llu\n", (unsigned long long)cpu6502_idle_cycles, (unsigned long long)frames * FRAME_CYCLES);
#endif
    fprintf(stderr, "instrs %llu\n", (unsigned long long)instrs);
#ifdef HIST
    { unsigned long t=0; int i; for(i=0;i<256;i++) t+=g_hist[i]; for(i=0;i<256;i++) if(g_hist[i]) fprintf(stderr,"%02X %7.3f\n",i,100.0*g_hist[i]/t); }
#endif
    return 0;
}
