/* CPU core switches. Plain #defines only: cpu6502_asm.asm reads this file with .cdecls. */
#ifndef NES_CPU_CONFIG_H_
#define NES_CPU_CONFIG_H_

/* 1 = hand-written MSP430X assembly core (nes/cpu6502_asm.asm), 0 = C threaded core */
#ifndef CPU_ASM
#define CPU_ASM 1
#endif

/* 1 = debug build: at boot, compare the assembly core with the C handlers opcode by
 * opcode, then run scripted input and print per-frame hashes (main.c; needs CPU_ASM 1) */
#ifndef CPU_SELFTEST
#define CPU_SELFTEST 0
#endif

#endif /* NES_CPU_CONFIG_H_ */
