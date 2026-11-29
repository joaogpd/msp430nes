/* Original Phase-1 core (switch), reconstructed for host differential testing */
#include <stdint.h>
#include "nes/bus.h"
#include "nes/cpu6502.h"
typedef struct { uint16_t pc; uint8_t a, x, y, sp, p; } ocpu_t;
ocpu_t oc;
static inline uint8_t rd(uint16_t addr) { return nes_bus_read(addr); }
static inline void    wr(uint16_t addr, uint8_t v) { nes_bus_write(addr, v); }
static inline uint8_t fetch8(ocpu_t *c) { return rd(c->pc++); }
static inline uint16_t fetch16(ocpu_t *c) { uint16_t lo = rd(c->pc++); uint16_t hi = rd(c->pc++); return (uint16_t)(lo | (hi << 8)); }
static inline uint16_t rd16(uint16_t addr) { return (uint16_t)(rd(addr) | ((uint16_t)rd((uint16_t)(addr + 1u)) << 8)); }
static inline void push8(ocpu_t *c, uint8_t v) { wr((uint16_t)(0x0100u | c->sp), v); c->sp--; }
static inline uint8_t pull8(ocpu_t *c) { c->sp++; return rd((uint16_t)(0x0100u | c->sp)); }
static inline void set_zn(ocpu_t *c, uint8_t v) { c->p = (uint8_t)((c->p & ~(CPU_FLAG_Z | CPU_FLAG_N)) | ((v == 0u) ? CPU_FLAG_Z : 0u) | (v & CPU_FLAG_N)); }
static inline void set_flag(ocpu_t *c, uint8_t mask, uint8_t cond) { if (cond) { c->p |= mask; } else { c->p &= (uint8_t)~mask; } }
static uint16_t am_zp(ocpu_t *c)   { return fetch8(c); }
static uint16_t am_zpx(ocpu_t *c)  { return (uint8_t)(fetch8(c) + c->x); }
static uint16_t am_zpy(ocpu_t *c)  { return (uint8_t)(fetch8(c) + c->y); }
static uint16_t am_abs(ocpu_t *c)  { return fetch16(c); }
static uint16_t am_abx(ocpu_t *c, uint8_t *e) { uint16_t b = fetch16(c); uint16_t a = (uint16_t)(b + c->x); if ((b & 0xFF00u) != (a & 0xFF00u)) *e = 1u; return a; }
static uint16_t am_aby(ocpu_t *c, uint8_t *e) { uint16_t b = fetch16(c); uint16_t a = (uint16_t)(b + c->y); if ((b & 0xFF00u) != (a & 0xFF00u)) *e = 1u; return a; }
static uint16_t am_izx(ocpu_t *c) { uint8_t zp = (uint8_t)(fetch8(c) + c->x); uint16_t lo = rd(zp); uint16_t hi = rd((uint8_t)(zp + 1u)); return (uint16_t)(lo | (hi << 8)); }
static uint16_t am_izy(ocpu_t *c, uint8_t *e) { uint8_t zp = fetch8(c); uint16_t lo = rd(zp); uint16_t hi = rd((uint8_t)(zp + 1u)); uint16_t b = (uint16_t)(lo | (hi << 8)); uint16_t a = (uint16_t)(b + c->y); if ((b & 0xFF00u) != (a & 0xFF00u)) *e = 1u; return a; }
static void op_adc(ocpu_t *c, uint8_t v) { uint16_t sum = (uint16_t)c->a + v + ((c->p & CPU_FLAG_C) ? 1u : 0u); uint8_t r = (uint8_t)sum; set_flag(c, CPU_FLAG_C, sum > 0xFFu); set_flag(c, CPU_FLAG_V, ((~(c->a ^ v)) & (c->a ^ r) & 0x80u) != 0u); c->a = r; set_zn(c, r); }
static void op_cmp(ocpu_t *c, uint8_t reg, uint8_t v) { set_flag(c, CPU_FLAG_C, reg >= v); set_zn(c, (uint8_t)(reg - v)); }
static uint8_t op_branch(ocpu_t *c, int cond) { int8_t rel = (int8_t)fetch8(c); if (!cond) return 2u; uint16_t o = c->pc; c->pc = (uint16_t)(c->pc + rel); return ((o & 0xFF00u) != (c->pc & 0xFF00u)) ? 4u : 3u; }
void old_reset(void) { ocpu_t *c = &oc; c->a = 0; c->x = 0; c->y = 0; c->sp = 0xFD; c->p = CPU_FLAG_I | CPU_FLAG_U; c->pc = rd16(0xFFFC); }
void old_nmi(void) { ocpu_t *c = &oc; push8(c, (uint8_t)(c->pc >> 8)); push8(c, (uint8_t)c->pc); push8(c, (uint8_t)((c->p & ~CPU_FLAG_B) | CPU_FLAG_U)); c->p |= CPU_FLAG_I; c->pc = rd16(0xFFFA); }

#define LD(r, ex, cy) c->r = (ex); set_zn(c, c->r); cyc = (cy); break
#define AL(opx, ex, cy) c->a opx (ex); set_zn(c, c->a); cyc = (cy); break
#define RMW(am, cy, body) addr = am; v = rd(addr); body; wr(addr, v); set_zn(c, v); cyc = cy; break
uint16_t old_step(void)
{
    ocpu_t *c = &oc;
    uint8_t op = fetch8(c), cyc = 2u, extra = 0u, v, o; uint16_t addr;
    switch (op)
    {
    case 0xA9: LD(a, fetch8(c), 2); case 0xA5: LD(a, rd(am_zp(c)), 3); case 0xB5: LD(a, rd(am_zpx(c)), 4);
    case 0xAD: LD(a, rd(am_abs(c)), 4); case 0xBD: LD(a, rd(am_abx(c, &extra)), 4 + extra); case 0xB9: LD(a, rd(am_aby(c, &extra)), 4 + extra);
    case 0xA1: LD(a, rd(am_izx(c)), 6); case 0xB1: LD(a, rd(am_izy(c, &extra)), 5 + extra);
    case 0xA2: LD(x, fetch8(c), 2); case 0xA6: LD(x, rd(am_zp(c)), 3); case 0xB6: LD(x, rd(am_zpy(c)), 4);
    case 0xAE: LD(x, rd(am_abs(c)), 4); case 0xBE: LD(x, rd(am_aby(c, &extra)), 4 + extra);
    case 0xA0: LD(y, fetch8(c), 2); case 0xA4: LD(y, rd(am_zp(c)), 3); case 0xB4: LD(y, rd(am_zpx(c)), 4);
    case 0xAC: LD(y, rd(am_abs(c)), 4); case 0xBC: LD(y, rd(am_abx(c, &extra)), 4 + extra);
    case 0x85: wr(am_zp(c), c->a); cyc = 3; break; case 0x95: wr(am_zpx(c), c->a); cyc = 4; break;
    case 0x8D: wr(am_abs(c), c->a); cyc = 4; break; case 0x9D: wr(am_abx(c, &extra), c->a); cyc = 5; break;
    case 0x99: wr(am_aby(c, &extra), c->a); cyc = 5; break; case 0x81: wr(am_izx(c), c->a); cyc = 6; break;
    case 0x91: wr(am_izy(c, &extra), c->a); cyc = 6; break;
    case 0x86: wr(am_zp(c), c->x); cyc = 3; break; case 0x96: wr(am_zpy(c), c->x); cyc = 4; break; case 0x8E: wr(am_abs(c), c->x); cyc = 4; break;
    case 0x84: wr(am_zp(c), c->y); cyc = 3; break; case 0x94: wr(am_zpx(c), c->y); cyc = 4; break; case 0x8C: wr(am_abs(c), c->y); cyc = 4; break;
    case 0xAA: LD(x, c->a, 2); case 0xA8: LD(y, c->a, 2); case 0x8A: LD(a, c->x, 2); case 0x98: LD(a, c->y, 2); case 0xBA: LD(x, c->sp, 2);
    case 0x9A: c->sp = c->x; break;
    case 0x48: push8(c, c->a); cyc = 3; break;
    case 0x08: push8(c, (uint8_t)(c->p | CPU_FLAG_B | CPU_FLAG_U)); cyc = 3; break;
    case 0x68: LD(a, pull8(c), 4);
    case 0x28: c->p = (uint8_t)((pull8(c) & ~CPU_FLAG_B) | CPU_FLAG_U); cyc = 4; break;
    case 0x29: AL(&=, fetch8(c), 2); case 0x25: AL(&=, rd(am_zp(c)), 3); case 0x35: AL(&=, rd(am_zpx(c)), 4); case 0x2D: AL(&=, rd(am_abs(c)), 4);
    case 0x3D: AL(&=, rd(am_abx(c, &extra)), 4 + extra); case 0x39: AL(&=, rd(am_aby(c, &extra)), 4 + extra); case 0x21: AL(&=, rd(am_izx(c)), 6); case 0x31: AL(&=, rd(am_izy(c, &extra)), 5 + extra);
    case 0x09: AL(|=, fetch8(c), 2); case 0x05: AL(|=, rd(am_zp(c)), 3); case 0x15: AL(|=, rd(am_zpx(c)), 4); case 0x0D: AL(|=, rd(am_abs(c)), 4);
    case 0x1D: AL(|=, rd(am_abx(c, &extra)), 4 + extra); case 0x19: AL(|=, rd(am_aby(c, &extra)), 4 + extra); case 0x01: AL(|=, rd(am_izx(c)), 6); case 0x11: AL(|=, rd(am_izy(c, &extra)), 5 + extra);
    case 0x49: AL(^=, fetch8(c), 2); case 0x45: AL(^=, rd(am_zp(c)), 3); case 0x55: AL(^=, rd(am_zpx(c)), 4); case 0x4D: AL(^=, rd(am_abs(c)), 4);
    case 0x5D: AL(^=, rd(am_abx(c, &extra)), 4 + extra); case 0x59: AL(^=, rd(am_aby(c, &extra)), 4 + extra); case 0x41: AL(^=, rd(am_izx(c)), 6); case 0x51: AL(^=, rd(am_izy(c, &extra)), 5 + extra);
    case 0x24: v = rd(am_zp(c));  set_flag(c, CPU_FLAG_Z, (c->a & v) == 0); set_flag(c, CPU_FLAG_V, v & 0x40); set_flag(c, CPU_FLAG_N, v & 0x80); cyc = 3; break;
    case 0x2C: v = rd(am_abs(c)); set_flag(c, CPU_FLAG_Z, (c->a & v) == 0); set_flag(c, CPU_FLAG_V, v & 0x40); set_flag(c, CPU_FLAG_N, v & 0x80); cyc = 4; break;
    case 0x69: op_adc(c, fetch8(c)); cyc = 2; break; case 0x65: op_adc(c, rd(am_zp(c))); cyc = 3; break; case 0x75: op_adc(c, rd(am_zpx(c))); cyc = 4; break;
    case 0x6D: op_adc(c, rd(am_abs(c))); cyc = 4; break; case 0x7D: op_adc(c, rd(am_abx(c, &extra))); cyc = 4 + extra; break;
    case 0x79: op_adc(c, rd(am_aby(c, &extra))); cyc = 4 + extra; break; case 0x61: op_adc(c, rd(am_izx(c))); cyc = 6; break; case 0x71: op_adc(c, rd(am_izy(c, &extra))); cyc = 5 + extra; break;
    case 0xE9: case 0xEB: op_adc(c, (uint8_t)~fetch8(c)); cyc = 2; break; case 0xE5: op_adc(c, (uint8_t)~rd(am_zp(c))); cyc = 3; break; case 0xF5: op_adc(c, (uint8_t)~rd(am_zpx(c))); cyc = 4; break;
    case 0xED: op_adc(c, (uint8_t)~rd(am_abs(c))); cyc = 4; break; case 0xFD: op_adc(c, (uint8_t)~rd(am_abx(c, &extra))); cyc = 4 + extra; break;
    case 0xF9: op_adc(c, (uint8_t)~rd(am_aby(c, &extra))); cyc = 4 + extra; break; case 0xE1: op_adc(c, (uint8_t)~rd(am_izx(c))); cyc = 6; break; case 0xF1: op_adc(c, (uint8_t)~rd(am_izy(c, &extra))); cyc = 5 + extra; break;
    case 0xC9: op_cmp(c, c->a, fetch8(c)); cyc = 2; break; case 0xC5: op_cmp(c, c->a, rd(am_zp(c))); cyc = 3; break; case 0xD5: op_cmp(c, c->a, rd(am_zpx(c))); cyc = 4; break;
    case 0xCD: op_cmp(c, c->a, rd(am_abs(c))); cyc = 4; break; case 0xDD: op_cmp(c, c->a, rd(am_abx(c, &extra))); cyc = 4 + extra; break;
    case 0xD9: op_cmp(c, c->a, rd(am_aby(c, &extra))); cyc = 4 + extra; break; case 0xC1: op_cmp(c, c->a, rd(am_izx(c))); cyc = 6; break; case 0xD1: op_cmp(c, c->a, rd(am_izy(c, &extra))); cyc = 5 + extra; break;
    case 0xE0: op_cmp(c, c->x, fetch8(c)); cyc = 2; break; case 0xE4: op_cmp(c, c->x, rd(am_zp(c))); cyc = 3; break; case 0xEC: op_cmp(c, c->x, rd(am_abs(c))); cyc = 4; break;
    case 0xC0: op_cmp(c, c->y, fetch8(c)); cyc = 2; break; case 0xC4: op_cmp(c, c->y, rd(am_zp(c))); cyc = 3; break; case 0xCC: op_cmp(c, c->y, rd(am_abs(c))); cyc = 4; break;
    case 0xE6: RMW(am_zp(c), 5, v++); case 0xF6: RMW(am_zpx(c), 6, v++); case 0xEE: RMW(am_abs(c), 6, v++); case 0xFE: RMW(am_abx(c, &extra), 7, v++);
    case 0xC6: RMW(am_zp(c), 5, v--); case 0xD6: RMW(am_zpx(c), 6, v--); case 0xCE: RMW(am_abs(c), 6, v--); case 0xDE: RMW(am_abx(c, &extra), 7, v--);
    case 0xE8: LD(x, (uint8_t)(c->x + 1), 2); case 0xC8: LD(y, (uint8_t)(c->y + 1), 2); case 0xCA: LD(x, (uint8_t)(c->x - 1), 2); case 0x88: LD(y, (uint8_t)(c->y - 1), 2);
#define ASL set_flag(c, CPU_FLAG_C, v & 0x80); v = (uint8_t)(v << 1)
#define LSR set_flag(c, CPU_FLAG_C, v & 0x01); v = (uint8_t)(v >> 1)
#define ROL o = (c->p & CPU_FLAG_C) ? 1 : 0; set_flag(c, CPU_FLAG_C, v & 0x80); v = (uint8_t)((v << 1) | o)
#define ROR o = (c->p & CPU_FLAG_C) ? 0x80 : 0; set_flag(c, CPU_FLAG_C, v & 0x01); v = (uint8_t)((v >> 1) | o)
    case 0x0A: v = c->a; ASL; LD(a, v, 2); case 0x06: RMW(am_zp(c), 5, ASL); case 0x16: RMW(am_zpx(c), 6, ASL); case 0x0E: RMW(am_abs(c), 6, ASL); case 0x1E: RMW(am_abx(c, &extra), 7, ASL);
    case 0x4A: v = c->a; LSR; LD(a, v, 2); case 0x46: RMW(am_zp(c), 5, LSR); case 0x56: RMW(am_zpx(c), 6, LSR); case 0x4E: RMW(am_abs(c), 6, LSR); case 0x5E: RMW(am_abx(c, &extra), 7, LSR);
    case 0x2A: v = c->a; ROL; LD(a, v, 2); case 0x26: RMW(am_zp(c), 5, ROL); case 0x36: RMW(am_zpx(c), 6, ROL); case 0x2E: RMW(am_abs(c), 6, ROL); case 0x3E: RMW(am_abx(c, &extra), 7, ROL);
    case 0x6A: v = c->a; ROR; LD(a, v, 2); case 0x66: RMW(am_zp(c), 5, ROR); case 0x76: RMW(am_zpx(c), 6, ROR); case 0x6E: RMW(am_abs(c), 6, ROR); case 0x7E: RMW(am_abx(c, &extra), 7, ROR);
    case 0x10: cyc = op_branch(c, !(c->p & CPU_FLAG_N)); break; case 0x30: cyc = op_branch(c, (c->p & CPU_FLAG_N)); break;
    case 0x50: cyc = op_branch(c, !(c->p & CPU_FLAG_V)); break; case 0x70: cyc = op_branch(c, (c->p & CPU_FLAG_V)); break;
    case 0x90: cyc = op_branch(c, !(c->p & CPU_FLAG_C)); break; case 0xB0: cyc = op_branch(c, (c->p & CPU_FLAG_C)); break;
    case 0xD0: cyc = op_branch(c, !(c->p & CPU_FLAG_Z)); break; case 0xF0: cyc = op_branch(c, (c->p & CPU_FLAG_Z)); break;
    case 0x4C: c->pc = fetch16(c); cyc = 3; break;
    case 0x6C: addr = fetch16(c); c->pc = (uint16_t)(rd(addr) | ((uint16_t)rd((uint16_t)((addr & 0xFF00u) | ((addr + 1u) & 0xFFu))) << 8)); cyc = 5; break;
    case 0x20: addr = fetch16(c); c->pc--; push8(c, (uint8_t)(c->pc >> 8)); push8(c, (uint8_t)c->pc); c->pc = addr; cyc = 6; break;
    case 0x60: { uint16_t lo = pull8(c); uint16_t hi = pull8(c); c->pc = (uint16_t)(((hi << 8) | lo) + 1u); cyc = 6; break; }
    case 0x40: { c->p = (uint8_t)((pull8(c) & ~CPU_FLAG_B) | CPU_FLAG_U); uint16_t lo = pull8(c); uint16_t hi = pull8(c); c->pc = (uint16_t)((hi << 8) | lo); cyc = 6; break; }
    case 0x00: c->pc++; push8(c, (uint8_t)(c->pc >> 8)); push8(c, (uint8_t)c->pc); push8(c, (uint8_t)(c->p | CPU_FLAG_B | CPU_FLAG_U)); c->p |= CPU_FLAG_I; c->pc = rd16(0xFFFE); cyc = 7; break;
    case 0x18: c->p &= (uint8_t)~CPU_FLAG_C; break; case 0x38: c->p |= CPU_FLAG_C; break;
    case 0x58: c->p &= (uint8_t)~CPU_FLAG_I; break; case 0x78: c->p |= CPU_FLAG_I; break;
    case 0xB8: c->p &= (uint8_t)~CPU_FLAG_V; break; case 0xD8: c->p &= (uint8_t)~CPU_FLAG_D; break; case 0xF8: c->p |= CPU_FLAG_D; break;
    default: break;   /* NOP / unofficial: 1 byte, 2 cycles in the original core */
    }
    return (uint16_t)(cyc + nes_bus_take_stall());
}
