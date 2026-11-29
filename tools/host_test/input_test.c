/* Host test for nes/input.h hold/release timing. gcc -DINPUT_HOST -I../.. input_test.c */
#define INPUT_HOST
#include <stdio.h>
#include "nes/input.h"
#define MS(x) ((uint32_t)(x) * INPUT_CYC_PER_MS)
static int fails;
#define CHK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); fails++; } } while (0)
int main(void)
{
    uint32_t t = MS(1000);
    kbd_rx('d', t);                                         /* first press */
    CHK(kbd_poll(t) == NES_BTN_RIGHT, "held at press");
    CHK(kbd_poll(t + MS(390)) == NES_BTN_RIGHT, "held through grace");
    kbd_rx('d', t + MS(250));                               /* first repeat */
    CHK(kbd_poll(t + MS(300)) == NES_BTN_RIGHT, "held after repeat");
    kbd_rx('d', t + MS(283));
    CHK(kbd_poll(t + MS(340)) == NES_BTN_RIGHT, "held, repeats");
    CHK(kbd_poll(t + MS(360)) == 0, "released 70ms after last repeat");
    kbd_rx('d', t + MS(1000));                              /* tap */
    CHK(kbd_poll(t + MS(1350)) == NES_BTN_RIGHT, "tap held in grace");
    CHK(kbd_poll(t + MS(1410)) == 0, "tap released after grace");
    /* conflict */
    kbd_rx('d', t + MS(2000)); kbd_poll(t + MS(2000));
    kbd_rx('a', t + MS(2010));
    CHK(kbd_poll(t + MS(2020)) == NES_BTN_LEFT, "left cancels right");
    /* run lock + latch */
    kbd_rx('l', t + MS(3000));
    CHK(kbd_poll(t + MS(3010)) == NES_BTN_B, "run lock on");
    kbd_rx('l', t + MS(3250)); kbd_rx('l', t + MS(3283));   /* repeats don't toggle */
    CHK(kbd_poll(t + MS(3300)) == NES_BTN_B, "lock repeats ignored");
    kbd_rx('l', t + MS(5000));
    CHK(kbd_poll(t + MS(5010)) == 0, "run lock off");
    kbd_rx('e', t + MS(6000));
    CHK(kbd_poll(t + MS(9000)) == NES_BTN_RIGHT, "right latched");
    kbd_rx('a', t + MS(9100));
    CHK((kbd_poll(t + MS(9110)) & NES_BTN_RIGHT) == 0, "left releases right latch");
    kbd_rx('q', t + MS(10000)); kbd_rx('x', t + MS(11000));
    CHK(kbd_poll(t + MS(12000)) == 0, "stop key releases latch");
    /* arrows ESC [ C */
    kbd_rx(0x1B, t + MS(13000)); kbd_rx('[', t + MS(13000)); kbd_rx('C', t + MS(13000));
    CHK(kbd_poll(t + MS(13001)) == NES_BTN_RIGHT, "arrow right");
    /* pad packet: 0x1E, 0x40|lo, 0x50|hi; authoritative while fresh, heuristics resume after */
    {
        uint32_t u = t + MS(20000);
        kbd_rx(0x1E, u); kbd_rx(0x40 | 0x1, u); kbd_rx(0x50 | 0x8, u);       /* A + Right */
        CHK(kbd_poll(u + MS(10)) == (NES_BTN_A | NES_BTN_RIGHT), "packet A+Right");
        kbd_rx('a', u + MS(20));                                              /* key bytes ignored while packets rule */
        CHK(kbd_poll(u + MS(100)) == (NES_BTN_A | NES_BTN_RIGHT), "packet authoritative");
        kbd_rx(0x1E, u + MS(100)); kbd_rx(0x40, u + MS(100)); kbd_rx(0x50, u + MS(100));
        CHK(kbd_poll(u + MS(110)) == 0, "packet release");
        CHK(kbd_poll(u + MS(600)) == 0, "heuristics resume, nothing held");
        kbd_rx('d', u + MS(700));
        CHK(kbd_poll(u + MS(701)) == NES_BTN_RIGHT, "key works after packets stop");
    }
    printf(fails ? "input_test FAILED\n" : "input_test OK\n");
    return fails != 0;
}
