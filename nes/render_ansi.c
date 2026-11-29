#include "nes/display.h"
#include "drivers/msp430/uart.h"
#include <string.h>

/* Map 64 NES palette indices -> ANSI 16-color index (0..7 normal, 8..15 bright) */
static const uint8_t k_nes_to_ansi[64] = {
    7, 4, 4, 5, 5, 1, 1, 3, 3, 2, 2, 2, 6, 0, 0, 0,
    7, 6, 4, 5, 5, 1, 1, 3, 3, 2, 2, 2, 6, 0, 0, 0,
   15,14,12,13,13, 9, 9,11,11,10,10,10,14, 8, 0, 0,
   15,14,12,13,13, 9, 9,11,11,10,10,10,14, 7, 0, 0
};

/* Previous frame in FRAM for cell-level diffing */
#pragma PERSISTENT(s_prev_top)
static uint8_t s_prev_top[DISP_W * (DISP_H / 2u)] = { 0 };
#pragma PERSISTENT(s_prev_bot)
static uint8_t s_prev_bot[DISP_W * (DISP_H / 2u)] = { 0 };
#pragma PERSISTENT(s_tx_scratch)
static char s_tx_scratch[256] = { 0 };
static uint32_t s_tx_bytes;

static void send(uint16_t n)
{
    uart_write_all(UART_A0, s_tx_scratch, n);
    s_tx_bytes += n;
}

bool display_ready(void)
{
    return uart_tx_idle(UART_A0);
}

uint32_t display_tx_bytes(void)
{
    return s_tx_bytes;
}

static uint16_t puts_buf(uint16_t pos, const char *s)
{
    while (*s && pos < sizeof(s_tx_scratch)) { s_tx_scratch[pos++] = *s++; }
    return pos;
}

static uint16_t put_u8(uint16_t pos, uint8_t v)
{
    if (v >= 100u)
    {
        if (pos < sizeof(s_tx_scratch)) { s_tx_scratch[pos++] = (char)('0' + (v / 100u)); }
        v %= 100u;
        if (pos < sizeof(s_tx_scratch)) { s_tx_scratch[pos++] = (char)('0' + (v / 10u)); }
    }
    else if (v >= 10u)
    {
        if (pos < sizeof(s_tx_scratch)) { s_tx_scratch[pos++] = (char)('0' + (v / 10u)); }
    }
    if (pos < sizeof(s_tx_scratch)) { s_tx_scratch[pos++] = (char)('0' + (v % 10u)); }
    return pos;
}

static void flush_if_needed(uint16_t *pos)
{
    if (*pos >= (uint16_t)(sizeof(s_tx_scratch) - 32u))
    {
        send(*pos);
        *pos = 0u;
    }
}

void display_init(void)
{
    memset(s_prev_top, 0xFF, sizeof(s_prev_top));
    memset(s_prev_bot, 0xFF, sizeof(s_prev_bot));
    const char *init = "\x1b[2J\x1b[H\x1b[?25l";
    uart_write_all(UART_A0, init, (uint16_t)strlen(init));
}

void display_present(const uint8_t *fb)
{
    uint16_t pos = 0u;
    uint8_t  r, c;
    uint8_t  last_fg = 0xFFu;
    uint8_t  last_bg = 0xFFu;

    for (r = 0u; r < (DISP_H / 2u); r++)
    {
        bool moved = false;
        uint16_t top_row = (uint16_t)((uint16_t)(r * 2u) * DISP_W);
        uint16_t bot_row = (uint16_t)(top_row + DISP_W);
        uint16_t cell_row = (uint16_t)((uint16_t)r * DISP_W);

        for (c = 0u; c < DISP_W; c++)
        {
            uint8_t fg = k_nes_to_ansi[fb[top_row + c] & 0x3Fu];
            uint8_t bg = k_nes_to_ansi[fb[bot_row + c] & 0x3Fu];

            if (s_prev_top[cell_row + c] == fg && s_prev_bot[cell_row + c] == bg)
            {
                moved = false;
                continue;
            }
            s_prev_top[cell_row + c] = fg;
            s_prev_bot[cell_row + c] = bg;

            if (!moved)
            {
                pos = puts_buf(pos, "\x1b[");
                pos = put_u8(pos, (uint8_t)(r + 1u));
                s_tx_scratch[pos++] = ';';
                pos = put_u8(pos, (uint8_t)(c + 1u));
                s_tx_scratch[pos++] = 'H';
                moved = true;
            }
            if (fg != last_fg || bg != last_bg)
            {
                uint8_t fg_code = (fg < 8u) ? (uint8_t)(30u + fg) : (uint8_t)(82u + fg);
                uint8_t bg_code = (bg < 8u) ? (uint8_t)(40u + bg) : (uint8_t)(92u + bg);
                pos = puts_buf(pos, "\x1b[");
                pos = put_u8(pos, fg_code);
                s_tx_scratch[pos++] = ';';
                pos = put_u8(pos, bg_code);
                s_tx_scratch[pos++] = 'm';
                last_fg = fg;
                last_bg = bg;
            }
            /* UTF-8 Upper Half Block (U+2580) */
            pos = puts_buf(pos, "\xE2\x96\x80");
            flush_if_needed(&pos);
        }
    }
    if (pos > 0u)
    {
        pos = puts_buf(pos, "\x1b[0m");
        send(pos);
    }
}
