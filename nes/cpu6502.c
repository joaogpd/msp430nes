/*
 * 6502 (2A03) core, tuned for cl430 on the MSP430FR5994.
 *
 * - Dispatch through a 256-entry handler table (no switch compare tree).
 * - The 6502 PC is kept as a direct pointer into PRG ROM or RAM: opcode and
 *   operand fetches are a single post-increment load. The 16-bit PC is
 *   recovered as (low 16 bits of pointer) - s_pcbase when needed.
 * - Base cycles come from k_cyc[]; handlers charge extra cycles (page
 *   crossing, taken branches, OAM DMA) by lowering the cycles left.
 * - Lazy flags: s_nz (Z = low byte 0, N = bit 7 or bit 15), s_c (0/1), s_v.
 * - RAM and PRG accesses are inline; only $2000-$7FFF goes through the bus.
 * - Idle skip: JMP-to-self and short backward loops that only read RAM, ROM
 *   or $2002 end the current run; the time until the budget is "spent".
 *
 * The 2A03 has no decimal mode, so D is stored but ignored.
 */
#include "nes/cpu6502.h"
#include "nes/bus.h"
#include <msp430.h>
#ifndef CPU6502_HOST_TEST
#include <intrinsics.h>
#pragma diag_suppress 2591   /* __get/__set_R4_register are "deprecated" but the only way to use --global_register */
#endif

typedef const uint8_t *pc_t;
typedef pc_t (*op_fn)(pc_t pc);

/*
 * Threaded dispatch: every handler ends by fetching the next opcode and
 * tail-calling its handler (cl430 turns the call into a BR), so there is no
 * run loop, CALLA or RETA per instruction. The cycles left in the run live
 * in R4 and the instruction count in R5 (reserved with --global_register,
 * see .cproject); handlers charge extra cycles by lowering R4. The chain
 * returns to cpu6502_run once R4 <= 0.
 */
#ifndef CPU6502_HOST_TEST
#define LEFT()          ((int16_t)__get_R4_register())
#define LEFT_SET(v)     __set_R4_register((uint16_t)(v))
#define COUNT_INSTR()   __asm(" INC R5")
#define COUNT_GET()     ((uint16_t)__get_R5_register())
#define COUNT_CLR()     __set_R5_register(0u)
#else
static int16_t  s_left;
static uint16_t s_count;
#define LEFT()          (s_left)
#define LEFT_SET(v)     (s_left = (int16_t)(v))
#define COUNT_INSTR()   (s_count++)
#define COUNT_GET()     (s_count)
#define COUNT_CLR()     (s_count = 0u)
#endif
#ifndef CPU6502_HOST_TEST
#define CHARGE1()       __asm(" DEC.W   R4")
#else
#define CHARGE1()       (s_left--)
#endif

static const op_fn k_ops[256];
static uint8_t k_cyc[256];

/* Fetch the opcode at pc, charge its base cycles, run its handler */
static inline pc_t dispatch(pc_t pc)
{
    uint8_t op = *pc++;
    LEFT_SET(LEFT() - k_cyc[op]);
    COUNT_INSTR();
    return k_ops[op](pc);
}

#pragma FUNC_CANNOT_INLINE(next)
#pragma CODE_SECTION(next, ".TI.ramfunc")
static pc_t next(pc_t pc)
{
#ifndef CPU6502_HOST_TEST
    /* Hand-written so that R4/R5 are used in place (cl430 copies them through R15/R14).
     * In: R12 = pc. Out (end of run): R12 = pc, via the RETA the compiler appends. */
    __asm(" CMP.W   #1,R4\n"
          " JL      cpu6502_next_end\n"
          " MOV.B   @R12+,R15\n"
          " MOV.B   k_cyc(R15),R14\n"
          " SUB.W   R14,R4\n"
          " INC.W   R5\n"
          " RLAM.W  #2,R15\n"
          " MOVX.A  k_ops(R15),R15\n"
          " BRA     R15\n"
          "cpu6502_next_end:");
    return pc;
#else
    if (LEFT() <= 0) { return pc; }
    return dispatch(pc);
#endif
}

/* next() inlined into the hottest handlers: saves the BR to next() (3 cycles), costs about 18 bytes each */
#ifndef CPU6502_HOST_TEST
static inline pc_t nexti(pc_t pc)
{
    __asm(" CMP.W   #1,R4\n"
          " JGE     $1\n"
          " RETA\n"
          "$1:\n"
          " MOV.B   @R12+,R15\n"
          " MOV.B   k_cyc(R15),R14\n"
          " SUB.W   R14,R4\n"
          " INC.W   R5\n"
          " RLAM.W  #2,R15\n"
          " MOVX.A  k_ops(R15),R15\n"
          " BRA     R15\n");
    return pc;
}
#else
#define nexti(pc) next(pc)
#endif

/* Handlers return next(pc), a tail call into the next handler */
#define OP(name) static pc_t name(pc_t pc)

/* CPU state (globals: absolute addressing, shared by all handlers) */
static uint8_t  s_a, s_x, s_y, s_sp;
static uint8_t  s_c;            /* carry, 0 or 1 */
static uint8_t  s_v;            /* overflow, non-zero = set */
static uint8_t  s_id;           /* I and D bits of P */
static uint16_t s_nz;           /* Z: (s_nz & 0xFF) == 0, N: s_nz & 0x8080 */
static uint16_t s_pcbase;       /* 6502 PC = (uint16_t)pointer - s_pcbase */
static pc_t     s_pcp;          /* PC between runs */
static int16_t  s_idle_left;    /* cycles left saved by an idle skip */
static uint8_t  s_idle;
static uint16_t s_poll_t;       /* last analysed backward-branch target (6502 address) */
static uint16_t s_poll_e;       /* ... and the address after the branch that jumped there */
static uint8_t  s_poll_ok;      /* ... and whether that loop is a pure poll */

uint32_t cpu6502_instrs;
uint32_t cpu6502_idle_cycles;

#ifndef CPU6502_HOST_TEST
#define CPU6502_TRACE()         /* host test hook (per instruction) */
#define CPU6502_IDLE_ENABLED 1
#endif

#define POLL_MAX_BACK 12        /* longest loop body (bytes) checked for idle polling */

#define RD(a)       nes_bus_read_fast(a)
/* __swap_bytes: SWPB instead of the 8-step shift cl430 emits for "<< 8" */
#define HI8(b)      __swap_bytes((uint16_t)(b))
#define ABS16(p)    ((uint16_t)((p)[0] | HI8((p)[1])))
#ifndef CPU6502_HOST_TEST
/* nes_ram and the PRG array are 256-byte aligned, so pointer low bytes equal 6502 low bytes */
#define PAGE_X(a, b)  ((((uint16_t)(uintptr_t)(a)) ^ ((uint16_t)(uintptr_t)(b))) & 0xFF00u)
#else
#define PAGE_X(a, b)  ((PC16(a) ^ PC16(b)) & 0xFF00u)
#endif
#define PC16(p)     ((uint16_t)((uint16_t)(uintptr_t)(p) - s_pcbase))

static void io_write(uint16_t a, uint8_t v)
{
    nes_bus_write(a, v);
    LEFT_SET(LEFT() - (int16_t)nes_bus_take_stall());   /* OAM DMA */
}

static inline void WR(uint16_t a, uint8_t v)
{
    if (a < 0x2000u)            { nes_ram[a & 0x07FFu] = v; }
    else if (!(a & 0x8000u))    { io_write(a, v); }
    /* writes to $8000+ ignored (NROM) */
}

/*
 * Handler variants of RD/WR (a must be a plain variable). A call out to the
 * bus would make cl430 keep pc in a callee-saved register, which means
 * pushing it and calling next() instead of tail-calling it: the stack would
 * grow with every such instruction until the run ends. So pc goes through a
 * global around the slow call and is dead across it.
 */
static pc_t volatile s_save;
static uint8_t       s_rdv;
#define RDP(a)  (((a) & 0x8000u) ? nes_prg[(a) & nes_prg_mask] :                                     ((a) < 0x2000u) ? nes_ram[(a) & 0x07FFu] :                                           (s_save = pc, s_rdv = nes_bus_read(a), pc = s_save, s_rdv))
#define WRP(a, v)                                                                        do {                                                                                      if ((a) < 0x2000u)              { nes_ram[(a) & 0x07FFu] = (v); }                     else if (!((a) & 0x8000u))      { s_save = pc; io_write((a), (v)); pc = s_save; }     } while (0)

/* Indexed address for reads: one extra cycle on page crossing */
static inline uint16_t idx_rd(uint16_t base, uint8_t i)
{
    if ((uint16_t)((uint8_t)base + i) > 0xFFu) { CHARGE1(); }
    return (uint16_t)(base + i);
}

static inline uint16_t zp16(uint8_t z)
{
    return (uint16_t)(nes_ram[z] | HI8(nes_ram[(uint8_t)(z + 1u)]));
}

static inline void push8(uint8_t v) { nes_ram[0x100u | s_sp] = v; s_sp--; }
static inline uint8_t pull8(void)   { s_sp++; return nes_ram[0x100u | s_sp]; }

static inline void do_adc(uint8_t v)
{
    uint16_t sum = (uint16_t)((uint16_t)s_a + v + s_c);
    uint8_t  r   = (uint8_t)sum;
    s_v  = (uint8_t)((uint8_t)~(s_a ^ v) & (uint8_t)(s_a ^ r) & 0x80u);
    s_c  = (uint8_t)(sum >> 8);
    s_a  = r;
    s_nz = r;
}

static inline void do_cmp(uint8_t r, uint8_t v)
{
    s_c  = (r >= v) ? 1u : 0u;
    s_nz = (uint8_t)(r - v);
}

static uint8_t get_p(void)
{
    uint8_t p = (uint8_t)(s_id | CPU_FLAG_U | s_c);
    if (s_nz & 0x8080u)          { p |= CPU_FLAG_N; }
    if ((s_nz & 0x00FFu) == 0u)  { p |= CPU_FLAG_Z; }
    if (s_v)                     { p |= CPU_FLAG_V; }
    return p;
}

static void set_p(uint8_t p)
{
    s_c  = (uint8_t)(p & CPU_FLAG_C);
    s_v  = (uint8_t)(p & CPU_FLAG_V);
    s_id = (uint8_t)(p & (CPU_FLAG_I | CPU_FLAG_D));
    s_nz = (uint16_t)(((p & CPU_FLAG_Z) ? 0u : 1u) | ((p & CPU_FLAG_N) ? 0x8000u : 0u));
}

/* Point the fetch pointer at 6502 address a (PRG ROM, or RAM for code in RAM) */
#pragma CODE_SECTION(set_pc, ".TI.ramfunc")
static pc_t set_pc(uint16_t a)
{
    pc_t p;
    if (a & 0x8000u) { p = nes_prg + (a & nes_prg_mask); }
    else             { p = nes_ram + (a & 0x07FFu); }
    s_pcbase = (uint16_t)((uint16_t)(uintptr_t)p - a);
    return p;
}

#pragma FUNC_CANNOT_INLINE(idle_skip)
#pragma CODE_SECTION(idle_skip, ".TI.ramfunc")
static void idle_skip(void)
{
    if (!CPU6502_IDLE_ENABLED) { return; }
    s_idle      = 1u;
    s_idle_left = LEFT();
    LEFT_SET(0);
}

/*
 * True if the bytes from p up to end (the backward branch) are only loads,
 * AND/ORA/CMP/CPX/CPY/BIT with immediate, zero-page or absolute operands, and
 * absolute operands are ROM, RAM or $2002. Such a loop re-reads the same
 * values every iteration, so it only exits on an NMI or a PPU status change,
 * which happen at run boundaries.
 */
#pragma FUNC_CANNOT_INLINE(loop_is_poll)
static uint8_t loop_is_poll(pc_t p, pc_t end)
{
    while (p < end)
    {
        switch (*p)
        {
        case 0xA9u: case 0xA2u: case 0xA0u: case 0x29u: case 0x09u:          /* imm */
        case 0xC9u: case 0xE0u: case 0xC0u:
        case 0xA5u: case 0xA6u: case 0xA4u: case 0x25u: case 0x05u:          /* zp */
        case 0xC5u: case 0xE4u: case 0xC4u: case 0x24u:
            p += 2;
            break;
        case 0xADu: case 0xAEu: case 0xACu: case 0x2Du: case 0x0Du:          /* abs */
        case 0xCDu: case 0xECu: case 0xCCu: case 0x2Cu:
        {
            uint16_t a = ABS16(p + 1);
            if (!(a & 0x8000u) && (a >= 0x2000u) && ((a & 0xE007u) != 0x2002u)) { return 0u; }
            p += 3;
            break;
        }
        default:
            return 0u;
        }
    }
    return (p == end) ? 1u : 0u;
}

static inline pc_t branch(pc_t pc, uint8_t cond)
{
    uint8_t b = *pc++;                          /* signed offset, as a byte */
    if (cond)
    {
        /* pc + (int8_t)b without a 20-bit sign extension: (b ^ 0x80) is 0..255 */
        pc_t n = pc + (uint8_t)(b ^ 0x80u) - 128;
        CHARGE1();
        if (PAGE_X(pc, n)) { CHARGE1(); }
        if (b >= (uint8_t)(0x100u - (POLL_MAX_BACK + 2)))        /* short backward branch */
        {
            uint16_t t = PC16(n);
            uint16_t e = PC16(pc);
            if ((t != s_poll_t) || (e != s_poll_e))
            {
                s_poll_t  = t;
                s_poll_e  = e;
                s_poll_ok = loop_is_poll(n, pc - 2);
            }
            if (s_poll_ok) { idle_skip(); }
        }
        return n;
    }
    return pc;
}

/* ---- Generated handlers: loads, stores, ALU, read-modify-write ---- */
#pragma CODE_SECTION(op_adc_imm, ".TI.ramfunc")
OP(op_adc_imm) { uint8_t v = *pc++; do_adc(v); return next(pc); }
#pragma CODE_SECTION(op_adc_zp, ".TI.ramfunc")
OP(op_adc_zp) { uint8_t v = nes_ram[*pc++]; do_adc(v); return next(pc); }
OP(op_adc_zpx) { uint8_t v = nes_ram[(uint8_t)(*pc++ + s_x)]; do_adc(v); return next(pc); }
OP(op_adc_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); do_adc(v); return next(pc); }
OP(op_adc_abx) { uint16_t a = idx_rd(ABS16(pc), s_x); pc += 2; uint8_t v = RDP(a); do_adc(v); return next(pc); }
OP(op_adc_aby) { uint16_t a = idx_rd(ABS16(pc), s_y); pc += 2; uint8_t v = RDP(a); do_adc(v); return next(pc); }
OP(op_adc_izx) { uint16_t a = zp16((uint8_t)(*pc++ + s_x)); uint8_t v = RDP(a); do_adc(v); return next(pc); }
OP(op_adc_izy) { uint16_t a = idx_rd(zp16(*pc++), s_y); uint8_t v = RDP(a); do_adc(v); return next(pc); }
#pragma CODE_SECTION(op_sbc_imm, ".TI.ramfunc")
OP(op_sbc_imm) { uint8_t v = *pc++; do_adc((uint8_t)~v); return next(pc); }
#pragma CODE_SECTION(op_sbc_zp, ".TI.ramfunc")
OP(op_sbc_zp) { uint8_t v = nes_ram[*pc++]; do_adc((uint8_t)~v); return next(pc); }
OP(op_sbc_zpx) { uint8_t v = nes_ram[(uint8_t)(*pc++ + s_x)]; do_adc((uint8_t)~v); return next(pc); }
OP(op_sbc_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); do_adc((uint8_t)~v); return next(pc); }
OP(op_sbc_abx) { uint16_t a = idx_rd(ABS16(pc), s_x); pc += 2; uint8_t v = RDP(a); do_adc((uint8_t)~v); return next(pc); }
OP(op_sbc_aby) { uint16_t a = idx_rd(ABS16(pc), s_y); pc += 2; uint8_t v = RDP(a); do_adc((uint8_t)~v); return next(pc); }
OP(op_sbc_izx) { uint16_t a = zp16((uint8_t)(*pc++ + s_x)); uint8_t v = RDP(a); do_adc((uint8_t)~v); return next(pc); }
OP(op_sbc_izy) { uint16_t a = idx_rd(zp16(*pc++), s_y); uint8_t v = RDP(a); do_adc((uint8_t)~v); return next(pc); }
#pragma CODE_SECTION(op_and_imm, ".TI.ramfunc")
OP(op_and_imm) { uint8_t v = *pc++; s_a &= v; s_nz = s_a; return nexti(pc); }
#pragma CODE_SECTION(op_and_zp, ".TI.ramfunc")
OP(op_and_zp) { uint8_t v = nes_ram[*pc++]; s_a &= v; s_nz = s_a; return next(pc); }
OP(op_and_zpx) { uint8_t v = nes_ram[(uint8_t)(*pc++ + s_x)]; s_a &= v; s_nz = s_a; return next(pc); }
#pragma CODE_SECTION(op_and_abs, ".TI.ramfunc")
OP(op_and_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); s_a &= v; s_nz = s_a; return next(pc); }
OP(op_and_abx) { uint16_t a = idx_rd(ABS16(pc), s_x); pc += 2; uint8_t v = RDP(a); s_a &= v; s_nz = s_a; return next(pc); }
OP(op_and_aby) { uint16_t a = idx_rd(ABS16(pc), s_y); pc += 2; uint8_t v = RDP(a); s_a &= v; s_nz = s_a; return next(pc); }
OP(op_and_izx) { uint16_t a = zp16((uint8_t)(*pc++ + s_x)); uint8_t v = RDP(a); s_a &= v; s_nz = s_a; return next(pc); }
OP(op_and_izy) { uint16_t a = idx_rd(zp16(*pc++), s_y); uint8_t v = RDP(a); s_a &= v; s_nz = s_a; return next(pc); }
#pragma CODE_SECTION(op_ora_imm, ".TI.ramfunc")
OP(op_ora_imm) { uint8_t v = *pc++; s_a |= v; s_nz = s_a; return next(pc); }
#pragma CODE_SECTION(op_ora_zp, ".TI.ramfunc")
OP(op_ora_zp) { uint8_t v = nes_ram[*pc++]; s_a |= v; s_nz = s_a; return next(pc); }
OP(op_ora_zpx) { uint8_t v = nes_ram[(uint8_t)(*pc++ + s_x)]; s_a |= v; s_nz = s_a; return next(pc); }
OP(op_ora_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); s_a |= v; s_nz = s_a; return next(pc); }
OP(op_ora_abx) { uint16_t a = idx_rd(ABS16(pc), s_x); pc += 2; uint8_t v = RDP(a); s_a |= v; s_nz = s_a; return next(pc); }
OP(op_ora_aby) { uint16_t a = idx_rd(ABS16(pc), s_y); pc += 2; uint8_t v = RDP(a); s_a |= v; s_nz = s_a; return next(pc); }
OP(op_ora_izx) { uint16_t a = zp16((uint8_t)(*pc++ + s_x)); uint8_t v = RDP(a); s_a |= v; s_nz = s_a; return next(pc); }
OP(op_ora_izy) { uint16_t a = idx_rd(zp16(*pc++), s_y); uint8_t v = RDP(a); s_a |= v; s_nz = s_a; return next(pc); }
#pragma CODE_SECTION(op_eor_imm, ".TI.ramfunc")
OP(op_eor_imm) { uint8_t v = *pc++; s_a ^= v; s_nz = s_a; return next(pc); }
#pragma CODE_SECTION(op_eor_zp, ".TI.ramfunc")
OP(op_eor_zp) { uint8_t v = nes_ram[*pc++]; s_a ^= v; s_nz = s_a; return next(pc); }
OP(op_eor_zpx) { uint8_t v = nes_ram[(uint8_t)(*pc++ + s_x)]; s_a ^= v; s_nz = s_a; return next(pc); }
OP(op_eor_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); s_a ^= v; s_nz = s_a; return next(pc); }
OP(op_eor_abx) { uint16_t a = idx_rd(ABS16(pc), s_x); pc += 2; uint8_t v = RDP(a); s_a ^= v; s_nz = s_a; return next(pc); }
OP(op_eor_aby) { uint16_t a = idx_rd(ABS16(pc), s_y); pc += 2; uint8_t v = RDP(a); s_a ^= v; s_nz = s_a; return next(pc); }
OP(op_eor_izx) { uint16_t a = zp16((uint8_t)(*pc++ + s_x)); uint8_t v = RDP(a); s_a ^= v; s_nz = s_a; return next(pc); }
OP(op_eor_izy) { uint16_t a = idx_rd(zp16(*pc++), s_y); uint8_t v = RDP(a); s_a ^= v; s_nz = s_a; return next(pc); }
#pragma CODE_SECTION(op_cmp_imm, ".TI.ramfunc")
OP(op_cmp_imm) { uint8_t v = *pc++; do_cmp(s_a, v); return nexti(pc); }
#pragma CODE_SECTION(op_cmp_zp, ".TI.ramfunc")
OP(op_cmp_zp) { uint8_t v = nes_ram[*pc++]; do_cmp(s_a, v); return next(pc); }
OP(op_cmp_zpx) { uint8_t v = nes_ram[(uint8_t)(*pc++ + s_x)]; do_cmp(s_a, v); return next(pc); }
OP(op_cmp_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); do_cmp(s_a, v); return next(pc); }
OP(op_cmp_abx) { uint16_t a = idx_rd(ABS16(pc), s_x); pc += 2; uint8_t v = RDP(a); do_cmp(s_a, v); return next(pc); }
OP(op_cmp_aby) { uint16_t a = idx_rd(ABS16(pc), s_y); pc += 2; uint8_t v = RDP(a); do_cmp(s_a, v); return next(pc); }
OP(op_cmp_izx) { uint16_t a = zp16((uint8_t)(*pc++ + s_x)); uint8_t v = RDP(a); do_cmp(s_a, v); return next(pc); }
OP(op_cmp_izy) { uint16_t a = idx_rd(zp16(*pc++), s_y); uint8_t v = RDP(a); do_cmp(s_a, v); return next(pc); }
#pragma CODE_SECTION(op_cpx_imm, ".TI.ramfunc")
OP(op_cpx_imm) { uint8_t v = *pc++; do_cmp(s_x, v); return next(pc); }
#pragma CODE_SECTION(op_cpx_zp, ".TI.ramfunc")
OP(op_cpx_zp) { uint8_t v = nes_ram[*pc++]; do_cmp(s_x, v); return next(pc); }
OP(op_cpx_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); do_cmp(s_x, v); return next(pc); }
#pragma CODE_SECTION(op_cpy_imm, ".TI.ramfunc")
OP(op_cpy_imm) { uint8_t v = *pc++; do_cmp(s_y, v); return next(pc); }
#pragma CODE_SECTION(op_cpy_zp, ".TI.ramfunc")
OP(op_cpy_zp) { uint8_t v = nes_ram[*pc++]; do_cmp(s_y, v); return next(pc); }
OP(op_cpy_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); do_cmp(s_y, v); return next(pc); }
#pragma CODE_SECTION(op_lda_imm, ".TI.ramfunc")
OP(op_lda_imm) { uint8_t v = *pc++; s_a = v; s_nz = v; return nexti(pc); }
#pragma CODE_SECTION(op_lda_zp, ".TI.ramfunc")
OP(op_lda_zp) { uint8_t v = nes_ram[*pc++]; s_a = v; s_nz = v; return nexti(pc); }
#pragma CODE_SECTION(op_lda_zpx, ".TI.ramfunc")
OP(op_lda_zpx) { uint8_t v = nes_ram[(uint8_t)(*pc++ + s_x)]; s_a = v; s_nz = v; return nexti(pc); }
#pragma CODE_SECTION(op_lda_abs, ".TI.ramfunc")
OP(op_lda_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); s_a = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_lda_abx, ".TI.ramfunc")
OP(op_lda_abx) { uint16_t a = idx_rd(ABS16(pc), s_x); pc += 2; uint8_t v = RDP(a); s_a = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_lda_aby, ".TI.ramfunc")
OP(op_lda_aby) { uint16_t a = idx_rd(ABS16(pc), s_y); pc += 2; uint8_t v = RDP(a); s_a = v; s_nz = v; return next(pc); }
OP(op_lda_izx) { uint16_t a = zp16((uint8_t)(*pc++ + s_x)); uint8_t v = RDP(a); s_a = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_lda_izy, ".TI.ramfunc")
OP(op_lda_izy) { uint16_t a = idx_rd(zp16(*pc++), s_y); uint8_t v = RDP(a); s_a = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_ldx_imm, ".TI.ramfunc")
OP(op_ldx_imm) { uint8_t v = *pc++; s_x = v; s_nz = v; return nexti(pc); }
#pragma CODE_SECTION(op_ldx_zp, ".TI.ramfunc")
OP(op_ldx_zp) { uint8_t v = nes_ram[*pc++]; s_x = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_ldx_zpy, ".TI.ramfunc")
OP(op_ldx_zpy) { uint8_t v = nes_ram[(uint8_t)(*pc++ + s_y)]; s_x = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_ldx_abs, ".TI.ramfunc")
OP(op_ldx_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); s_x = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_ldx_aby, ".TI.ramfunc")
OP(op_ldx_aby) { uint16_t a = idx_rd(ABS16(pc), s_y); pc += 2; uint8_t v = RDP(a); s_x = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_ldy_imm, ".TI.ramfunc")
OP(op_ldy_imm) { uint8_t v = *pc++; s_y = v; s_nz = v; return nexti(pc); }
#pragma CODE_SECTION(op_ldy_zp, ".TI.ramfunc")
OP(op_ldy_zp) { uint8_t v = nes_ram[*pc++]; s_y = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_ldy_zpx, ".TI.ramfunc")
OP(op_ldy_zpx) { uint8_t v = nes_ram[(uint8_t)(*pc++ + s_x)]; s_y = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_ldy_abs, ".TI.ramfunc")
OP(op_ldy_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); s_y = v; s_nz = v; return next(pc); }
#pragma CODE_SECTION(op_ldy_abx, ".TI.ramfunc")
OP(op_ldy_abx) { uint16_t a = idx_rd(ABS16(pc), s_x); pc += 2; uint8_t v = RDP(a); s_y = v; s_nz = v; return next(pc); }
OP(op_bit_zp) { uint8_t v = nes_ram[*pc++]; s_nz = (uint16_t)((uint8_t)(s_a & v) | HI8(v & 0x80u)); s_v = (uint8_t)(v & 0x40u); return next(pc); }
OP(op_bit_abs) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RDP(a); s_nz = (uint16_t)((uint8_t)(s_a & v) | HI8(v & 0x80u)); s_v = (uint8_t)(v & 0x40u); return next(pc); }
#pragma CODE_SECTION(op_sta_zp, ".TI.ramfunc")
OP(op_sta_zp) { nes_ram[*pc++] = s_a; return nexti(pc); }
#pragma CODE_SECTION(op_sta_zpx, ".TI.ramfunc")
OP(op_sta_zpx) { nes_ram[(uint8_t)(*pc++ + s_x)] = s_a; return nexti(pc); }
#pragma CODE_SECTION(op_sta_abs, ".TI.ramfunc")
OP(op_sta_abs) { uint16_t a = ABS16(pc); pc += 2; WRP(a, s_a); return next(pc); }
#pragma CODE_SECTION(op_sta_abx, ".TI.ramfunc")
OP(op_sta_abx) { uint16_t a = (uint16_t)(ABS16(pc) + s_x); pc += 2; WRP(a, s_a); return next(pc); }
#pragma CODE_SECTION(op_sta_aby, ".TI.ramfunc")
OP(op_sta_aby) { uint16_t a = (uint16_t)(ABS16(pc) + s_y); pc += 2; WRP(a, s_a); return next(pc); }
OP(op_sta_izx) { uint16_t a = zp16((uint8_t)(*pc++ + s_x)); WRP(a, s_a); return next(pc); }
#pragma CODE_SECTION(op_sta_izy, ".TI.ramfunc")
OP(op_sta_izy) { uint16_t a = (uint16_t)(zp16(*pc++) + s_y); WRP(a, s_a); return next(pc); }
#pragma CODE_SECTION(op_stx_zp, ".TI.ramfunc")
OP(op_stx_zp) { nes_ram[*pc++] = s_x; return next(pc); }
#pragma CODE_SECTION(op_stx_zpy, ".TI.ramfunc")
OP(op_stx_zpy) { nes_ram[(uint8_t)(*pc++ + s_y)] = s_x; return next(pc); }
#pragma CODE_SECTION(op_stx_abs, ".TI.ramfunc")
OP(op_stx_abs) { uint16_t a = ABS16(pc); pc += 2; WRP(a, s_x); return next(pc); }
#pragma CODE_SECTION(op_sty_zp, ".TI.ramfunc")
OP(op_sty_zp) { nes_ram[*pc++] = s_y; return next(pc); }
#pragma CODE_SECTION(op_sty_zpx, ".TI.ramfunc")
OP(op_sty_zpx) { nes_ram[(uint8_t)(*pc++ + s_x)] = s_y; return next(pc); }
#pragma CODE_SECTION(op_sty_abs, ".TI.ramfunc")
OP(op_sty_abs) { uint16_t a = ABS16(pc); pc += 2; WRP(a, s_y); return next(pc); }
#pragma CODE_SECTION(op_asl_acc, ".TI.ramfunc")
OP(op_asl_acc) { uint8_t v = s_a; s_c = (v & 0x80u) ? 1u : 0u; v = (uint8_t)(v << 1); s_a = v; s_nz = v; return next(pc); }
OP(op_asl_zp) { uint8_t *m = &nes_ram[*pc++]; uint8_t v = *m; s_c = (v & 0x80u) ? 1u : 0u; v = (uint8_t)(v << 1); *m = v; s_nz = v; return next(pc); }
OP(op_asl_zpx) { uint8_t *m = &nes_ram[(uint8_t)(*pc++ + s_x)]; uint8_t v = *m; s_c = (v & 0x80u) ? 1u : 0u; v = (uint8_t)(v << 1); *m = v; s_nz = v; return next(pc); }
#pragma FUNC_CANNOT_INLINE(op_asl_abs_b)
static pc_t op_asl_abs_b(pc_t pc) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RD(a); s_c = (v & 0x80u) ? 1u : 0u; v = (uint8_t)(v << 1); WR(a, v); s_nz = v; return pc; }
OP(op_asl_abs) { return next(op_asl_abs_b(pc)); }
#pragma FUNC_CANNOT_INLINE(op_asl_abx_b)
static pc_t op_asl_abx_b(pc_t pc) { uint16_t a = (uint16_t)(ABS16(pc) + s_x); pc += 2; uint8_t v = RD(a); s_c = (v & 0x80u) ? 1u : 0u; v = (uint8_t)(v << 1); WR(a, v); s_nz = v; return pc; }
OP(op_asl_abx) { return next(op_asl_abx_b(pc)); }
#pragma CODE_SECTION(op_lsr_acc, ".TI.ramfunc")
OP(op_lsr_acc) { uint8_t v = s_a; s_c = (uint8_t)(v & 1u); v = (uint8_t)(v >> 1); s_a = v; s_nz = v; return nexti(pc); }
#pragma CODE_SECTION(op_lsr_zp, ".TI.ramfunc")
OP(op_lsr_zp) { uint8_t *m = &nes_ram[*pc++]; uint8_t v = *m; s_c = (uint8_t)(v & 1u); v = (uint8_t)(v >> 1); *m = v; s_nz = v; return next(pc); }
OP(op_lsr_zpx) { uint8_t *m = &nes_ram[(uint8_t)(*pc++ + s_x)]; uint8_t v = *m; s_c = (uint8_t)(v & 1u); v = (uint8_t)(v >> 1); *m = v; s_nz = v; return next(pc); }
#pragma FUNC_CANNOT_INLINE(op_lsr_abs_b)
static pc_t op_lsr_abs_b(pc_t pc) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RD(a); s_c = (uint8_t)(v & 1u); v = (uint8_t)(v >> 1); WR(a, v); s_nz = v; return pc; }
OP(op_lsr_abs) { return next(op_lsr_abs_b(pc)); }
#pragma FUNC_CANNOT_INLINE(op_lsr_abx_b)
static pc_t op_lsr_abx_b(pc_t pc) { uint16_t a = (uint16_t)(ABS16(pc) + s_x); pc += 2; uint8_t v = RD(a); s_c = (uint8_t)(v & 1u); v = (uint8_t)(v >> 1); WR(a, v); s_nz = v; return pc; }
OP(op_lsr_abx) { return next(op_lsr_abx_b(pc)); }
OP(op_rol_acc) { uint8_t v = s_a; { uint8_t o = (v & 0x80u) ? 1u : 0u; v = (uint8_t)((v << 1) | s_c); s_c = o; } s_a = v; s_nz = v; return next(pc); }
OP(op_rol_zp) { uint8_t *m = &nes_ram[*pc++]; uint8_t v = *m; { uint8_t o = (v & 0x80u) ? 1u : 0u; v = (uint8_t)((v << 1) | s_c); s_c = o; } *m = v; s_nz = v; return next(pc); }
OP(op_rol_zpx) { uint8_t *m = &nes_ram[(uint8_t)(*pc++ + s_x)]; uint8_t v = *m; { uint8_t o = (v & 0x80u) ? 1u : 0u; v = (uint8_t)((v << 1) | s_c); s_c = o; } *m = v; s_nz = v; return next(pc); }
#pragma FUNC_CANNOT_INLINE(op_rol_abs_b)
static pc_t op_rol_abs_b(pc_t pc) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RD(a); { uint8_t o = (v & 0x80u) ? 1u : 0u; v = (uint8_t)((v << 1) | s_c); s_c = o; } WR(a, v); s_nz = v; return pc; }
OP(op_rol_abs) { return next(op_rol_abs_b(pc)); }
#pragma FUNC_CANNOT_INLINE(op_rol_abx_b)
static pc_t op_rol_abx_b(pc_t pc) { uint16_t a = (uint16_t)(ABS16(pc) + s_x); pc += 2; uint8_t v = RD(a); { uint8_t o = (v & 0x80u) ? 1u : 0u; v = (uint8_t)((v << 1) | s_c); s_c = o; } WR(a, v); s_nz = v; return pc; }
OP(op_rol_abx) { return next(op_rol_abx_b(pc)); }
OP(op_ror_acc) { uint8_t v = s_a; { uint8_t o = (uint8_t)(v & 1u); v = (uint8_t)((v >> 1) | (s_c ? 0x80u : 0u)); s_c = o; } s_a = v; s_nz = v; return next(pc); }
OP(op_ror_zp) { uint8_t *m = &nes_ram[*pc++]; uint8_t v = *m; { uint8_t o = (uint8_t)(v & 1u); v = (uint8_t)((v >> 1) | (s_c ? 0x80u : 0u)); s_c = o; } *m = v; s_nz = v; return next(pc); }
OP(op_ror_zpx) { uint8_t *m = &nes_ram[(uint8_t)(*pc++ + s_x)]; uint8_t v = *m; { uint8_t o = (uint8_t)(v & 1u); v = (uint8_t)((v >> 1) | (s_c ? 0x80u : 0u)); s_c = o; } *m = v; s_nz = v; return next(pc); }
#pragma FUNC_CANNOT_INLINE(op_ror_abs_b)
static pc_t op_ror_abs_b(pc_t pc) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RD(a); { uint8_t o = (uint8_t)(v & 1u); v = (uint8_t)((v >> 1) | (s_c ? 0x80u : 0u)); s_c = o; } WR(a, v); s_nz = v; return pc; }
OP(op_ror_abs) { return next(op_ror_abs_b(pc)); }
#pragma FUNC_CANNOT_INLINE(op_ror_abx_b)
static pc_t op_ror_abx_b(pc_t pc) { uint16_t a = (uint16_t)(ABS16(pc) + s_x); pc += 2; uint8_t v = RD(a); { uint8_t o = (uint8_t)(v & 1u); v = (uint8_t)((v >> 1) | (s_c ? 0x80u : 0u)); s_c = o; } WR(a, v); s_nz = v; return pc; }
OP(op_ror_abx) { return next(op_ror_abx_b(pc)); }
#pragma CODE_SECTION(op_inc_zp, ".TI.ramfunc")
OP(op_inc_zp) { uint8_t *m = &nes_ram[*pc++]; uint8_t v = *m; v++; *m = v; s_nz = v; return next(pc); }
OP(op_inc_zpx) { uint8_t *m = &nes_ram[(uint8_t)(*pc++ + s_x)]; uint8_t v = *m; v++; *m = v; s_nz = v; return next(pc); }
#pragma FUNC_CANNOT_INLINE(op_inc_abs_b)
static pc_t op_inc_abs_b(pc_t pc) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RD(a); v++; WR(a, v); s_nz = v; return pc; }
OP(op_inc_abs) { return next(op_inc_abs_b(pc)); }
#pragma FUNC_CANNOT_INLINE(op_inc_abx_b)
static pc_t op_inc_abx_b(pc_t pc) { uint16_t a = (uint16_t)(ABS16(pc) + s_x); pc += 2; uint8_t v = RD(a); v++; WR(a, v); s_nz = v; return pc; }
OP(op_inc_abx) { return next(op_inc_abx_b(pc)); }
#pragma CODE_SECTION(op_dec_zp, ".TI.ramfunc")
OP(op_dec_zp) { uint8_t *m = &nes_ram[*pc++]; uint8_t v = *m; v--; *m = v; s_nz = v; return next(pc); }
OP(op_dec_zpx) { uint8_t *m = &nes_ram[(uint8_t)(*pc++ + s_x)]; uint8_t v = *m; v--; *m = v; s_nz = v; return next(pc); }
#pragma FUNC_CANNOT_INLINE(op_dec_abs_b)
static pc_t op_dec_abs_b(pc_t pc) { uint16_t a = ABS16(pc); pc += 2; uint8_t v = RD(a); v--; WR(a, v); s_nz = v; return pc; }
OP(op_dec_abs) { return next(op_dec_abs_b(pc)); }
#pragma FUNC_CANNOT_INLINE(op_dec_abx_b)
static pc_t op_dec_abx_b(pc_t pc) { uint16_t a = (uint16_t)(ABS16(pc) + s_x); pc += 2; uint8_t v = RD(a); v--; WR(a, v); s_nz = v; return pc; }
OP(op_dec_abx) { return next(op_dec_abx_b(pc)); }

/* ---- Implied / control ---- */
#pragma CODE_SECTION(op_tax, ".TI.ramfunc")
OP(op_tax) { s_x = s_a;  s_nz = s_x; return next(pc); }
#pragma CODE_SECTION(op_tay, ".TI.ramfunc")
OP(op_tay) { s_y = s_a;  s_nz = s_y; return next(pc); }
#pragma CODE_SECTION(op_txa, ".TI.ramfunc")
OP(op_txa) { s_a = s_x;  s_nz = s_a; return next(pc); }
#pragma CODE_SECTION(op_tya, ".TI.ramfunc")
OP(op_tya) { s_a = s_y;  s_nz = s_a; return next(pc); }
#pragma CODE_SECTION(op_tsx, ".TI.ramfunc")
OP(op_tsx) { s_x = s_sp; s_nz = s_x; return next(pc); }
#pragma CODE_SECTION(op_txs, ".TI.ramfunc")
OP(op_txs) { s_sp = s_x; return next(pc); }
#pragma CODE_SECTION(op_pha, ".TI.ramfunc")
OP(op_pha) { push8(s_a); return next(pc); }
OP(op_php) { push8((uint8_t)(get_p() | CPU_FLAG_B)); return next(pc); }
#pragma CODE_SECTION(op_pla, ".TI.ramfunc")
OP(op_pla) { s_a = pull8(); s_nz = s_a; return next(pc); }
OP(op_plp) { set_p(pull8()); return next(pc); }
#pragma CODE_SECTION(op_inx, ".TI.ramfunc")
OP(op_inx) { s_x++; s_nz = s_x; return nexti(pc); }
#pragma CODE_SECTION(op_iny, ".TI.ramfunc")
OP(op_iny) { s_y++; s_nz = s_y; return nexti(pc); }
#pragma CODE_SECTION(op_dex, ".TI.ramfunc")
OP(op_dex) { s_x--; s_nz = s_x; return nexti(pc); }
#pragma CODE_SECTION(op_dey, ".TI.ramfunc")
OP(op_dey) { s_y--; s_nz = s_y; return nexti(pc); }
#pragma CODE_SECTION(op_clc, ".TI.ramfunc")
OP(op_clc) { s_c = 0u; return nexti(pc); }
#pragma CODE_SECTION(op_sec, ".TI.ramfunc")
OP(op_sec) { s_c = 1u; return next(pc); }
#pragma CODE_SECTION(op_cli, ".TI.ramfunc")
OP(op_cli) { s_id &= (uint8_t)~CPU_FLAG_I; return next(pc); }
#pragma CODE_SECTION(op_sei, ".TI.ramfunc")
OP(op_sei) { s_id |= CPU_FLAG_I; return next(pc); }
#pragma CODE_SECTION(op_clv, ".TI.ramfunc")
OP(op_clv) { s_v = 0u; return next(pc); }
#pragma CODE_SECTION(op_cld, ".TI.ramfunc")
OP(op_cld) { s_id &= (uint8_t)~CPU_FLAG_D; return next(pc); }
#pragma CODE_SECTION(op_sed, ".TI.ramfunc")
OP(op_sed) { s_id |= CPU_FLAG_D; return next(pc); }
#pragma CODE_SECTION(op_nop1, ".TI.ramfunc")
OP(op_nop1) { return next(pc); }
OP(op_nop2) { return next(pc + 1); }
OP(op_nop3) { return next(pc + 2); }

#pragma CODE_SECTION(op_bpl, ".TI.ramfunc")
OP(op_bpl) { return next(branch(pc, !(s_nz & 0x8080u))); }
#pragma CODE_SECTION(op_bmi, ".TI.ramfunc")
OP(op_bmi) { return next(branch(pc, (s_nz & 0x8080u) != 0u)); }
OP(op_bvc) { return next(branch(pc, s_v == 0u)); }
OP(op_bvs) { return next(branch(pc, s_v != 0u)); }
#pragma CODE_SECTION(op_bcc, ".TI.ramfunc")
OP(op_bcc) { return next(branch(pc, s_c == 0u)); }
#pragma CODE_SECTION(op_bcs, ".TI.ramfunc")
OP(op_bcs) { return next(branch(pc, s_c != 0u)); }
#pragma CODE_SECTION(op_bne, ".TI.ramfunc")
OP(op_bne) { return next(branch(pc, (s_nz & 0x00FFu) != 0u)); }
#pragma CODE_SECTION(op_beq, ".TI.ramfunc")
OP(op_beq) { return next(branch(pc, (s_nz & 0x00FFu) == 0u)); }

#pragma CODE_SECTION(op_jmp, ".TI.ramfunc")
OP(op_jmp)
{
    uint16_t t = ABS16(pc);
    if (t == PC16(pc - 1)) { idle_skip(); }     /* JMP to itself */
    return next(set_pc(t));
}

#pragma FUNC_CANNOT_INLINE(op_jmpi_b)
static pc_t op_jmpi_b(pc_t pc) /* JMP (ind) with the 6502 page-wrap bug */
{
    uint16_t a  = ABS16(pc);
    uint16_t lo = RD(a);
    uint16_t hi = RD((uint16_t)((a & 0xFF00u) | ((a + 1u) & 0x00FFu)));
    return set_pc((uint16_t)(lo | HI8(hi)));
}
OP(op_jmpi) { return next(op_jmpi_b(pc)); }

#pragma CODE_SECTION(op_jsr, ".TI.ramfunc")
OP(op_jsr)
{
    uint16_t t   = ABS16(pc);
    uint16_t ret = PC16(pc + 1);                /* address of the JSR's last byte */
    push8((uint8_t)(ret >> 8));
    push8((uint8_t)ret);
    return next(set_pc(t));
}

#pragma CODE_SECTION(op_rts, ".TI.ramfunc")
OP(op_rts)
{
    uint16_t lo = pull8();
    uint16_t hi = pull8();
    (void)pc;
    return next(set_pc((uint16_t)((HI8(hi) | lo) + 1u)));
}

OP(op_rti)
{
    set_p(pull8());
    uint16_t lo = pull8();
    uint16_t hi = pull8();
    (void)pc;
    return next(set_pc((uint16_t)(HI8(hi) | lo)));
}

OP(op_brk)
{
    uint16_t ret = PC16(pc + 1);
    push8((uint8_t)(ret >> 8));
    push8((uint8_t)ret);
    push8((uint8_t)(get_p() | CPU_FLAG_B));
    s_id |= CPU_FLAG_I;
    return next(set_pc((uint16_t)(RD(0xFFFEu) | HI8(RD(0xFFFFu)))));
}

static const op_fn k_ops[256] = {
    op_brk, op_ora_izx, op_nop1, op_nop2, op_nop2, op_ora_zp, op_asl_zp, op_nop2, op_php, op_ora_imm, op_asl_acc, op_nop2, op_nop3, op_ora_abs, op_asl_abs, op_nop3,
    op_bpl, op_ora_izy, op_nop1, op_nop2, op_nop2, op_ora_zpx, op_asl_zpx, op_nop2, op_clc, op_ora_aby, op_nop1, op_nop3, op_nop3, op_ora_abx, op_asl_abx, op_nop3,
    op_jsr, op_and_izx, op_nop1, op_nop2, op_bit_zp, op_and_zp, op_rol_zp, op_nop2, op_plp, op_and_imm, op_rol_acc, op_nop2, op_bit_abs, op_and_abs, op_rol_abs, op_nop3,
    op_bmi, op_and_izy, op_nop1, op_nop2, op_nop2, op_and_zpx, op_rol_zpx, op_nop2, op_sec, op_and_aby, op_nop1, op_nop3, op_nop3, op_and_abx, op_rol_abx, op_nop3,
    op_rti, op_eor_izx, op_nop1, op_nop2, op_nop2, op_eor_zp, op_lsr_zp, op_nop2, op_pha, op_eor_imm, op_lsr_acc, op_nop2, op_jmp, op_eor_abs, op_lsr_abs, op_nop3,
    op_bvc, op_eor_izy, op_nop1, op_nop2, op_nop2, op_eor_zpx, op_lsr_zpx, op_nop2, op_cli, op_eor_aby, op_nop1, op_nop3, op_nop3, op_eor_abx, op_lsr_abx, op_nop3,
    op_rts, op_adc_izx, op_nop1, op_nop2, op_nop2, op_adc_zp, op_ror_zp, op_nop2, op_pla, op_adc_imm, op_ror_acc, op_nop2, op_jmpi, op_adc_abs, op_ror_abs, op_nop3,
    op_bvs, op_adc_izy, op_nop1, op_nop2, op_nop2, op_adc_zpx, op_ror_zpx, op_nop2, op_sei, op_adc_aby, op_nop1, op_nop3, op_nop3, op_adc_abx, op_ror_abx, op_nop3,
    op_nop2, op_sta_izx, op_nop2, op_nop2, op_sty_zp, op_sta_zp, op_stx_zp, op_nop2, op_dey, op_nop2, op_txa, op_nop2, op_sty_abs, op_sta_abs, op_stx_abs, op_nop3,
    op_bcc, op_sta_izy, op_nop1, op_nop2, op_sty_zpx, op_sta_zpx, op_stx_zpy, op_nop2, op_tya, op_sta_aby, op_txs, op_nop3, op_nop3, op_sta_abx, op_nop3, op_nop3,
    op_ldy_imm, op_lda_izx, op_ldx_imm, op_nop2, op_ldy_zp, op_lda_zp, op_ldx_zp, op_nop2, op_tay, op_lda_imm, op_tax, op_nop2, op_ldy_abs, op_lda_abs, op_ldx_abs, op_nop3,
    op_bcs, op_lda_izy, op_nop1, op_nop2, op_ldy_zpx, op_lda_zpx, op_ldx_zpy, op_nop2, op_clv, op_lda_aby, op_tsx, op_nop3, op_ldy_abx, op_lda_abx, op_ldx_aby, op_nop3,
    op_cpy_imm, op_cmp_izx, op_nop2, op_nop2, op_cpy_zp, op_cmp_zp, op_dec_zp, op_nop2, op_iny, op_cmp_imm, op_dex, op_nop2, op_cpy_abs, op_cmp_abs, op_dec_abs, op_nop3,
    op_bne, op_cmp_izy, op_nop1, op_nop2, op_nop2, op_cmp_zpx, op_dec_zpx, op_nop2, op_cld, op_cmp_aby, op_nop1, op_nop3, op_nop3, op_cmp_abx, op_dec_abx, op_nop3,
    op_cpx_imm, op_sbc_izx, op_nop2, op_nop2, op_cpx_zp, op_sbc_zp, op_inc_zp, op_nop2, op_inx, op_sbc_imm, op_nop1, op_sbc_imm, op_cpx_abs, op_sbc_abs, op_inc_abs, op_nop3,
    op_beq, op_sbc_izy, op_nop1, op_nop2, op_nop2, op_sbc_zpx, op_inc_zpx, op_nop2, op_sed, op_sbc_aby, op_nop1, op_nop3, op_nop3, op_sbc_abx, op_inc_abx, op_nop3,
};

/* Base cycles per opcode; in SRAM (read every instruction, FRAM has wait states) */
static uint8_t k_cyc[256] = {
    7u, 6u, 2u, 8u, 3u, 3u, 5u, 5u, 3u, 2u, 2u, 2u, 4u, 4u, 6u, 6u,
    2u, 5u, 2u, 8u, 4u, 4u, 6u, 6u, 2u, 4u, 2u, 7u, 4u, 4u, 7u, 7u,
    6u, 6u, 2u, 8u, 3u, 3u, 5u, 5u, 4u, 2u, 2u, 2u, 4u, 4u, 6u, 6u,
    2u, 5u, 2u, 8u, 4u, 4u, 6u, 6u, 2u, 4u, 2u, 7u, 4u, 4u, 7u, 7u,
    6u, 6u, 2u, 8u, 3u, 3u, 5u, 5u, 3u, 2u, 2u, 2u, 3u, 4u, 6u, 6u,
    2u, 5u, 2u, 8u, 4u, 4u, 6u, 6u, 2u, 4u, 2u, 7u, 4u, 4u, 7u, 7u,
    6u, 6u, 2u, 8u, 3u, 3u, 5u, 5u, 4u, 2u, 2u, 2u, 5u, 4u, 6u, 6u,
    2u, 5u, 2u, 8u, 4u, 4u, 6u, 6u, 2u, 4u, 2u, 7u, 4u, 4u, 7u, 7u,
    2u, 6u, 2u, 6u, 3u, 3u, 3u, 3u, 2u, 2u, 2u, 2u, 4u, 4u, 4u, 4u,
    2u, 6u, 2u, 6u, 4u, 4u, 4u, 4u, 2u, 5u, 2u, 5u, 5u, 5u, 5u, 5u,
    2u, 6u, 2u, 6u, 3u, 3u, 3u, 3u, 2u, 2u, 2u, 2u, 4u, 4u, 4u, 4u,
    2u, 5u, 2u, 5u, 4u, 4u, 4u, 4u, 2u, 4u, 2u, 4u, 4u, 4u, 4u, 4u,
    2u, 6u, 2u, 8u, 3u, 3u, 5u, 5u, 2u, 2u, 2u, 2u, 4u, 4u, 6u, 6u,
    2u, 5u, 2u, 8u, 4u, 4u, 6u, 6u, 2u, 4u, 2u, 7u, 4u, 4u, 7u, 7u,
    2u, 6u, 2u, 8u, 3u, 3u, 5u, 5u, 2u, 2u, 2u, 2u, 4u, 4u, 6u, 6u,
    2u, 5u, 2u, 8u, 4u, 4u, 6u, 6u, 2u, 4u, 2u, 7u, 4u, 4u, 7u, 7u,
};

static void enter_irq(uint16_t vector)
{
    uint16_t ret = PC16(s_pcp);
    push8((uint8_t)(ret >> 8));
    push8((uint8_t)ret);
    push8(get_p());                             /* B clear, U set */
    s_id |= CPU_FLAG_I;
    s_pcp = set_pc((uint16_t)(RD(vector) | HI8(RD((uint16_t)(vector + 1u)))));
}

void cpu6502_reset(void)
{
    s_a  = 0u;
    s_x  = 0u;
    s_y  = 0u;
    s_sp = 0xFDu;
    set_p(CPU_FLAG_I | CPU_FLAG_U);
    s_poll_t   = 0u;
    s_poll_e   = 0u;
    s_poll_ok  = 0u;
    s_idle     = 0u;
    cpu6502_instrs      = 0u;
    cpu6502_idle_cycles = 0u;
    s_pcp = set_pc((uint16_t)(RD(0xFFFCu) | HI8(RD(0xFFFDu))));
}

void cpu6502_state(state_io_t io, bool load)
{
    struct { uint8_t a, x, y, sp, p, pad; uint16_t pc; } r;
    if (!load)
    {
        r.a = s_a; r.x = s_x; r.y = s_y; r.sp = s_sp; r.p = get_p(); r.pad = 0u;
        r.pc = PC16(s_pcp);
    }
    io(&r, sizeof(r));
    if (load)
    {
        s_a = r.a; s_x = r.x; s_y = r.y; s_sp = r.sp;
        set_p(r.p);
        s_poll_t = 0u; s_poll_e = 0u; s_poll_ok = 0u; s_idle = 0u;
        s_pcp = set_pc(r.pc);
    }
}

void cpu6502_nmi(void)
{
    enter_irq(0xFFFAu);
}

void cpu6502_irq(void)
{
    if (s_id & CPU_FLAG_I) { return; }
    enter_irq(0xFFFEu);
}

#pragma CODE_SECTION(cpu6502_run, ".TI.ramfunc")
uint16_t cpu6502_run(uint16_t budget)
{
    pc_t pc = s_pcp;

    LEFT_SET(budget);
    COUNT_CLR();
    pc = dispatch(pc);              /* runs the whole chain until the budget is spent */
    s_pcp = pc;
    cpu6502_instrs += COUNT_GET();

    int16_t left = LEFT();
    if (s_idle)
    {
        s_idle = 0u;
        left   = s_idle_left;
        uint16_t used = (uint16_t)((int16_t)budget - left);
        if (used < budget)
        {
            cpu6502_idle_cycles += (uint16_t)(budget - used);
            used = budget;
        }
        return used;
    }
    return (uint16_t)((int16_t)budget - left);
}
