/*
 * Save state: one slot in FRAM, survives power-off. Header-only (main.c and
 * the host test include it), so the CCS makefiles need no regeneration.
 *
 * Payload = cpu6502_state + nes_bus_state + ppu_state (registers, 2 KB RAM,
 * 2 KB nametables, OAM, palette ...), copied straight between the live
 * variables and FRAM through an "io" callback: no RAM buffer. Renderer caches
 * are not saved; a load invalidates them (full re-render + terminal repaint).
 *
 * Slot layout: header {magic, version, rom id, length, payload CRC, valid}
 * then payload. Save clears `valid` first and sets it last, so a power cut
 * leaves "no state", never a corrupt one. Load checks everything before it
 * touches the machine.
 */
#ifndef NES_SAVESTATE_H
#define NES_SAVESTATE_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#ifndef SS_HOST
#include <msp430.h>
#endif
#include "bus.h"
#include "cpu6502.h"
#include "ppu.h"
#ifndef SS_HOST
#include "../drivers/msp430/crc.h"
#endif

#define SS_MAGIC    0x4E53u     /* "SN" */
#define SS_VERSION  1u
#define SS_VALID    0xA55Au
#define SS_MAX      4608u       /* payload bytes available */

typedef struct
{
    uint16_t magic, version, rom_id, length, crc, valid;
} ss_hdr_t;

typedef struct { ss_hdr_t h; uint8_t data[SS_MAX]; } ss_slot_t;

/* The slot sits at a fixed address in upper FRAM, carved out of FRAM2 in the
 * linker command file and never part of the load image: a firmware reload
 * leaves it alone. (Pointers are 20 bits; the restricted data model only
 * limits direct symbol references.) */
#ifndef SS_HOST
#define SS_SLOT     ((ss_slot_t *)0x42800ul)   /* 0x42800..0x43C00, see lnk_msp430fr5994.cmd */
#else
static ss_slot_t s_ss_host;
#define SS_SLOT     (&s_ss_host)
#endif
#define s_ss        (*SS_SLOT)

/* The MPU (linker-generated) makes the code segment, where the slot sits, read/execute only:
 * open it for writing around a save. */
#ifndef SS_HOST
#define SS_MPU_OPEN(v)   do { MPUCTL0 = MPUPW | MPUENA; (v) = MPUSAM; MPUSAM = (uint16_t)((v) | 0x0200u); } while (0)
#define SS_MPU_CLOSE(v)  do { MPUSAM = (v); MPUCTL0 = MPUPW | MPUENA; MPUCTL0_H = 0u; } while (0)
#else
#define SS_MPU_OPEN(v)   ((void)((v) = 0u))
#define SS_MPU_CLOSE(v)  ((void)(v))
#endif

enum { SS_OK = 0, SS_NONE, SS_BADROM, SS_FULL };

static uint8_t *s_ss_p;         /* cursor into the payload */
static uint16_t s_ss_n;         /* bytes moved so far */

static void ss_io_save(void *live, uint16_t len)
{
    if ((uint16_t)(s_ss_n + len) <= SS_MAX) { memcpy(s_ss_p, live, len); s_ss_p += len; }
    s_ss_n += len;
}

static void ss_io_load(void *live, uint16_t len)
{
    memcpy(live, s_ss_p, len);
    s_ss_p += len;
    s_ss_n += len;
}

static void ss_xfer(state_io_t io, bool load)
{
    s_ss_p = s_ss.data;
    s_ss_n = 0u;
    cpu6502_state(io, load);
    nes_bus_state(io, load);
    ppu_state(io, load);
}

/* Identity of the ROM the state belongs to (PRG then CHR) */
static uint16_t ss_rom_id(const uint8_t *prg, uint16_t prg_n, const uint8_t *chr, uint16_t chr_n)
{
    return crc16(chr, chr_n, crc16(prg, prg_n, CRC16_SEED));
}

static uint8_t ss_save_(uint16_t rom_id)
{
    s_ss.h.valid = 0u;                          /* old state is gone from here on */
    ss_xfer(ss_io_save, false);
    if (s_ss_n > SS_MAX) { return SS_FULL; }
    s_ss.h.magic   = SS_MAGIC;
    s_ss.h.version = SS_VERSION;
    s_ss.h.rom_id  = rom_id;
    s_ss.h.length  = s_ss_n;
    s_ss.h.crc     = crc16(s_ss.data, s_ss_n, CRC16_SEED);
    s_ss.h.valid   = SS_VALID;                  /* last */
    return SS_OK;
}

static uint8_t ss_save(uint16_t rom_id)
{
    uint16_t sam;
    SS_MPU_OPEN(sam);
    uint8_t r = ss_save_(rom_id);
    SS_MPU_CLOSE(sam);
    return r;
}

static uint8_t ss_load(uint16_t rom_id)
{
    if (s_ss.h.valid != SS_VALID || s_ss.h.magic != SS_MAGIC || s_ss.h.version != SS_VERSION ||
        s_ss.h.length > SS_MAX || s_ss.h.crc != crc16(s_ss.data, s_ss.h.length, CRC16_SEED))
    {
        return SS_NONE;
    }
    if (s_ss.h.rom_id != rom_id) { return SS_BADROM; }
    ss_xfer(ss_io_load, true);
    return SS_OK;
}

#endif
