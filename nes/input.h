/*
 * Controller input: a tiny source seam (input_ops_t) plus the UART keyboard
 * source. Header-only (included once, by main.c and the host test) so the
 * CCS makefiles need no regeneration.
 *
 * A terminal sends key-down bytes only (then auto-repeat of the LAST key
 * held), never key-up. So a button is "held" in real time:
 *   - first byte:  held for KBD_GRACE_CYC (covers the OS initial repeat delay)
 *   - repeat byte: held until KBD_REPEAT_CYC passes with no further byte
 * The RX ISR only stamps a per-key timestamp/counter; all timing decisions
 * happen in kbd_poll(), once per emulated frame.
 *
 * Keys: WASD/arrows = D-pad, J = A, K = B, Enter = Start, Space = Select,
 *       L = run lock (toggle B held), Q / E = latch Left / Right held,
 *       X = release the direction latch. Opposite directions release each other.
 * Pad packets (inline terminal, real key state): 0x1E, 0x40|low nibble, 0x50|high nibble of the
 * NES_BTN_* mask, sent on every change and about every 100 ms. While one arrived less than
 * PAD_PKT_MS ago it is authoritative: the hold heuristics and latches are bypassed. When packets
 * stop (PuTTY) the heuristics above apply unchanged.
 * Save state: F5 = save (ESC [ 1 5 ~), F9 = load (ESC [ 2 0 ~); main.c adds
 * Ctrl+T / Ctrl+Y as fallbacks. kbd_rx only raises s_kbd_cmd, main acts on it.
 */
#ifndef NES_INPUT_H
#define NES_INPUT_H

#include <stdint.h>
#include <stdbool.h>
#include "bus.h"

#ifndef INPUT_HOST
#include "../drivers/msp430/hal_common.h"
#define INPUT_LOCK()    hal_enter_critical()
#define INPUT_UNLOCK(s) hal_exit_critical(s)
#else
#define INPUT_LOCK()    0u
#define INPUT_UNLOCK(s) ((void)(s))
#endif

/* Timing, in SMCLK/MCLK cycles (16 MHz). Tune these. */
#define INPUT_CYC_PER_MS    16000ul
#define KBD_GRACE_MS        400ul   /* hold after the first byte of a key */
#define KBD_GRACE_A_MS      650ul   /* same, for A (jump): a gap mid-rise cuts the jump short */
#define KBD_REPEAT_MS        70ul   /* hold after each repeat byte */
#define KBD_TOGGLE_MIN_MS   400ul   /* a toggle key re-fires only after this long without bytes */
#define KBD_GRACE_CYC       (KBD_GRACE_MS * INPUT_CYC_PER_MS)
#define KBD_GRACE_A_CYC     (KBD_GRACE_A_MS * INPUT_CYC_PER_MS)
#define KBD_REPEAT_CYC      (KBD_REPEAT_MS * INPUT_CYC_PER_MS)
#define PAD_PKT_MS          250ul   /* a pad packet stays authoritative this long */
#define PAD_PKT_CYC         (PAD_PKT_MS * INPUT_CYC_PER_MS)
#define KBD_TOGGLE_MIN_CYC  (KBD_TOGGLE_MIN_MS * INPUT_CYC_PER_MS)

typedef struct { uint8_t (*poll)(void); } input_ops_t;   /* returns NES_BTN_* mask */

/* Slots 0..7 are the NES_BTN_* bit positions; 8..11 are control keys. */
enum { KS_RUNLOCK = 8, KS_LATCH_L = 9, KS_LATCH_R = 10, KS_STOP = 11, KS_COUNT = 12 };

static volatile uint32_t s_kbd_t[KS_COUNT];     /* time of latest byte (ISR) */
static volatile uint8_t  s_kbd_n[KS_COUNT];     /* byte counter (ISR) */
static uint8_t  s_kbd_seen[KS_COUNT];           /* poll side */
static uint32_t s_kbd_last[KS_COUNT];
static uint32_t s_kbd_until[8];
static uint8_t  s_kbd_held;                     /* timed buttons */
static uint8_t  s_kbd_latch;                    /* run lock / direction latch */
static uint8_t  s_kbd_esc;                      /* 0 none, 1 saw ESC, 2 saw ESC [, 3 inside ESC [ n.. */
static uint8_t  s_kbd_num;                      /* number of an ESC [ n ~ sequence */
static uint8_t s_pad_st;                       /* pad packet decoder: 0 idle, 1 saw 0x1E, 2 saw low nibble */
static uint8_t s_pad_lo;
static volatile uint8_t  s_pad_bits;            /* last packet (ISR) */
static volatile uint32_t s_pad_t;               /* its time; 0 = none yet */
enum { KCMD_SAVE = 1, KCMD_LOAD = 2 };
static volatile uint8_t s_kbd_cmd;              /* pending KCMD_*, taken by main once per frame */

static int8_t kbd_slot(uint8_t b)
{
    switch (b)
    {
    case 'w': case 'W': return 4;
    case 's': case 'S': return 5;
    case 'a': case 'A': return 6;
    case 'd': case 'D': return 7;
    case 'j': case 'J': return 0;
    case 'k': case 'K': return 1;
    case ' ':           return 2;
    case '\r': case '\n': return 3;
    case 'l': case 'L': return KS_RUNLOCK;
    case 'q': case 'Q': return KS_LATCH_L;
    case 'e': case 'E': return KS_LATCH_R;
    case 'x': case 'X': return KS_STOP;
    default:            return -1;
    }
}

/* RX ISR side: keep tiny. */
static void kbd_rx(uint8_t b, uint32_t now)
{
    int8_t slot;
    if (b == 0x1Eu) { s_pad_st = 1u; return; }
    if (s_pad_st == 1u && (b & 0xF0u) == 0x40u) { s_pad_lo = (uint8_t)(b & 0x0Fu); s_pad_st = 2u; return; }
    if (s_pad_st == 2u && (b & 0xF0u) == 0x50u)
    {
        s_pad_bits = (uint8_t)(s_pad_lo | ((b & 0x0Fu) << 4));
        s_pad_t    = now | 1u;                  /* never 0 */
        s_pad_st   = 0u;
        return;
    }
    s_pad_st = 0u;
    if (s_kbd_esc == 0u && b == 0x1Bu) { s_kbd_esc = 1u; return; }
    if (s_kbd_esc == 1u)
    {
        if (b == '[' || b == 'O') { s_kbd_esc = 2u; return; }
        s_kbd_esc = 0u;                         /* not a sequence: handle b normally */
    }
    else if (s_kbd_esc == 3u)
    {
        if (b >= '0' && b <= '9') { s_kbd_num = (uint8_t)(s_kbd_num * 10u + (b - '0')); if (s_kbd_num > 99u) { s_kbd_esc = 0u; } return; }
        s_kbd_esc = 0u;
        if (b == '~')
        {
            if (s_kbd_num == 15u) { s_kbd_cmd = KCMD_SAVE; }        /* F5 */
            else if (s_kbd_num == 20u) { s_kbd_cmd = KCMD_LOAD; }   /* F9 */
        }
        return;
    }
    else if (s_kbd_esc == 2u)
    {
        if (b >= '0' && b <= '9') { s_kbd_num = (uint8_t)(b - '0'); s_kbd_esc = 3u; return; }
        s_kbd_esc = 0u;
        switch (b)                              /* arrows: A up, B down, C right, D left */
        {
        case 'A': slot = 4; break;
        case 'B': slot = 5; break;
        case 'C': slot = 7; break;
        case 'D': slot = 6; break;
        default:  return;
        }
        s_kbd_t[slot] = now;
        s_kbd_n[slot]++;
        return;
    }
    slot = kbd_slot(b);
    if (slot >= 0) { s_kbd_t[slot] = now; s_kbd_n[slot]++; }
}

/* Left/Right and Up/Down cancel each other. */
static uint8_t kbd_opposite(uint8_t bit)
{
    switch (bit)
    {
    case NES_BTN_LEFT:  return NES_BTN_RIGHT;
    case NES_BTN_RIGHT: return NES_BTN_LEFT;
    case NES_BTN_UP:    return NES_BTN_DOWN;
    case NES_BTN_DOWN:  return NES_BTN_UP;
    default:            return 0u;
    }
}

/* Poll side: once per frame. */
static uint8_t kbd_poll(uint32_t now)
{
    uint8_t  i;
    uint8_t  ev[KS_COUNT];
    uint32_t t[KS_COUNT];
    uint32_t pt;
    uint8_t  pb;
    uint16_t sr = INPUT_LOCK();
    pt = s_pad_t;
    pb = s_pad_bits;
    for (i = 0u; i < KS_COUNT; i++)
    {
        uint8_t n = s_kbd_n[i];
        ev[i] = (uint8_t)(n != s_kbd_seen[i]);
        s_kbd_seen[i] = n;
        t[i] = s_kbd_t[i];
    }
    INPUT_UNLOCK(sr);

    if (pt != 0u && (int32_t)(now - pt) < (int32_t)PAD_PKT_CYC)
    {
        s_kbd_held = 0u; s_kbd_latch = 0u;       /* heuristic state restarts clean if packets stop */
        return pb;
    }

    for (i = 0u; i < 8u; i++)
    {
        uint8_t bit = (uint8_t)(1u << i);
        if (ev[i])
        {
            uint8_t opp = kbd_opposite(bit);
            if ((s_kbd_held & bit) && ((int32_t)(t[i] - s_kbd_until[i]) <= 0))
            {
                s_kbd_until[i] = t[i] + KBD_REPEAT_CYC;     /* repeat: short hold */
            }
            else
            {
                s_kbd_held |= bit;                          /* fresh press: grace */
                s_kbd_until[i] = t[i] + ((bit == NES_BTN_A) ? KBD_GRACE_A_CYC : KBD_GRACE_CYC);
            }
            s_kbd_held  &= (uint8_t)~opp;
            s_kbd_latch &= (uint8_t)~opp;
        }
        else if ((s_kbd_held & bit) && ((int32_t)(now - s_kbd_until[i]) >= 0))
        {
            s_kbd_held &= (uint8_t)~bit;
        }
    }

    for (i = KS_RUNLOCK; i < KS_COUNT; i++)
    {
        if (ev[i])
        {
            bool fresh = (uint32_t)(t[i] - s_kbd_last[i]) >= KBD_TOGGLE_MIN_CYC;
            s_kbd_last[i] = t[i];
            if (!fresh) { continue; }
            if (i == KS_RUNLOCK) { s_kbd_latch ^= NES_BTN_B; }
            else if (i == KS_LATCH_L)
            {
                s_kbd_latch = (uint8_t)((s_kbd_latch & ~NES_BTN_RIGHT) | NES_BTN_LEFT);
                s_kbd_held &= (uint8_t)~NES_BTN_RIGHT;
            }
            else if (i == KS_LATCH_R)
            {
                s_kbd_latch = (uint8_t)((s_kbd_latch & ~NES_BTN_LEFT) | NES_BTN_RIGHT);
                s_kbd_held &= (uint8_t)~NES_BTN_LEFT;
            }
            else { s_kbd_latch &= (uint8_t)~(NES_BTN_LEFT | NES_BTN_RIGHT); }
        }
    }
    return (uint8_t)(s_kbd_held | s_kbd_latch);
}

#endif
