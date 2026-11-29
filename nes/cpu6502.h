#ifndef NES_CPU6502_H_
#define NES_CPU6502_H_

#include <stdint.h>

#define CPU_FLAG_C  0x01u
#define CPU_FLAG_Z  0x02u
#define CPU_FLAG_I  0x04u
#define CPU_FLAG_D  0x08u
#define CPU_FLAG_B  0x10u
#define CPU_FLAG_U  0x20u
#define CPU_FLAG_V  0x40u
#define CPU_FLAG_N  0x80u

#include "cpu_config.h"       /* CPU_ASM, CPU_SELFTEST */
#ifdef CPU6502_HOST_TEST        /* the host test always builds the C core */
#undef CPU_ASM
#define CPU_ASM 0
#undef CPU_SELFTEST
#define CPU_SELFTEST 0
#endif

/* Single CPU instance; state lives in cpu6502.c */
void     cpu6502_reset(void);
void     cpu6502_nmi(void);
void     cpu6502_irq(void);

/*
 * Runs instructions until at least `budget` 6502 cycles have elapsed (OAM DMA
 * stall included) and returns the cycles used. If the CPU is found idling
 * (JMP to itself, or a short loop polling RAM/$2002), the rest of the budget
 * is skipped and the return value is `budget`.
 */
uint16_t cpu6502_run(uint16_t budget);

/* Save/restore registers and PC through io (see savestate.h); load also drops the idle/poll caches */
#include "bus.h"
void     cpu6502_state(state_io_t io, bool load);

#if CPU_ASM && CPU_SELFTEST
uint16_t cpu6502_selftest(uint16_t per_op, void (*line)(const char *s, uint16_t n));
#endif

extern uint32_t cpu6502_instrs;        /* instructions executed (for stats) */
extern uint32_t cpu6502_idle_cycles;   /* 6502 cycles skipped by idle detection */

#endif /* NES_CPU6502_H_ */
