/*
 * uart.c - eUSCI_A UART driver (A0..A3), interrupt driven
 */
#include "uart.h"
#include "cs.h"
#include "pmm.h"
#include "hal_common.h"

/* Register offsets, identical on every eUSCI_A instance */
#define OFS_CTLW0   (0x00u)
#define OFS_BRW     (0x06u)
#define OFS_MCTLW   (0x08u)
#define OFS_STATW   (0x0Au)
#define OFS_RXBUF   (0x0Cu)
#define OFS_TXBUF   (0x0Eu)
#define OFS_IE      (0x1Au)
#define OFS_IFG     (0x1Cu)
#define OFS_IV      (0x1Eu)

#define UREG(id, ofs) (*(volatile uint16_t *)(uintptr_t)(k_base[id] + (ofs)))

static const uint16_t k_base[UART_COUNT] = { EUSCI_A0_BASE, EUSCI_A1_BASE, EUSCI_A2_BASE, EUSCI_A3_BASE };

typedef struct
{
    uint8_t           *buf;
    uint16_t           size;
    volatile uint16_t  head;        /* written by uart_write */
    volatile uint16_t  tail;        /* advanced by the TX ISR */
    uart_rx_callback_t rx_cb;
    uart_clk_t         clk;
    volatile bool      waiting;     /* main sleeps until the TX ISR moves */
    bool               running;
    bool               dma;         /* TX through DMA channel 0 (A0 only) */
    volatile uint16_t  dma_len;     /* bytes in the running DMA chunk, 0 = DMA idle */
} uart_state_t;

static uart_state_t s_u[UART_COUNT];

/*
 * SLAU367P Table 30-4: UCBRSx for the fractional part of N, in units of
 * 1/10000. Each value holds from its threshold up to the next one.
 */
static const uint16_t k_frac[] = {    0,  529,  715,  835, 1001, 1252, 1430, 1670, 2147, 2224, 2503, 3000,
                                   3335, 3575, 3753, 4003, 4286, 4378, 5002, 5715, 6003, 6254, 6432, 6667,
                                   7001, 7147, 7503, 7861, 8004, 8333, 8464, 8572, 8751, 9004, 9170, 9288 };
static const uint8_t  k_brs[]  = { 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x11, 0x21, 0x22, 0x44, 0x25,
                                   0x49, 0x4A, 0x52, 0x92, 0x53, 0x55, 0xAA, 0x6B, 0xAD, 0xB5, 0xB6, 0xD6,
                                   0xB7, 0xBB, 0xDD, 0xED, 0xEE, 0xBF, 0xDF, 0xEF, 0xF7, 0xFB, 0xFD, 0xFE };

static uint8_t brs_for(uint16_t frac_e4)
{
    uint8_t i, v = 0u;
    for (i = 0; i < sizeof k_frac / sizeof k_frac[0]; i++)
    {
        if (frac_e4 >= k_frac[i]) { v = k_brs[i]; }
    }
    return v;
}

bool uart_init(uart_id_t id, const uart_config_t *cfg)
{
    if ((unsigned)id >= UART_COUNT || !cfg || cfg->baud == 0u || !cfg->tx_buf || cfg->tx_size < 2u)
    {
        return false;
    }

    UREG(id, OFS_CTLW0) = UCSWRST;
    s_u[id].running = false;

    uint32_t brclk = (cfg->clk == UART_CLK_ACLK) ? cs_get_aclk_hz() : cs_get_smclk_hz();
    uint32_t n = brclk / cfg->baud;
    if (n < 3u) { return false; }       /* too few clocks per bit to sample */
    uint16_t frac = (uint16_t)(((brclk % cfg->baud) * 10000ul) / cfg->baud);

    uint16_t brw, mctlw;
    if (n >= 16u)
    {
        brw   = (uint16_t)(n / 16u);
        mctlw = (uint16_t)((uint16_t)brs_for(frac) << 8) | (uint16_t)((n % 16u) << 4) | UCOS16;
    }
    else
    {
        brw   = (uint16_t)n;
        mctlw = (uint16_t)((uint16_t)brs_for(frac) << 8);
    }

    s_u[id].buf   = cfg->tx_buf;
    s_u[id].size  = cfg->tx_size;
    s_u[id].head  = 0u;
    s_u[id].tail  = 0u;
    s_u[id].rx_cb = cfg->rx_cb;
    s_u[id].clk   = cfg->clk;
    s_u[id].waiting = false;
    s_u[id].dma     = cfg->dma_tx && id == UART_A0;
    s_u[id].dma_len = 0u;
    DMA0CTL &= (uint16_t)~DMAEN;

    UREG(id, OFS_CTLW0) = UCSWRST | ((cfg->clk == UART_CLK_ACLK) ? UCSSEL__ACLK : UCSSEL__SMCLK);
    UREG(id, OFS_BRW)   = brw;
    UREG(id, OFS_MCTLW) = mctlw;
    UREG(id, OFS_CTLW0) &= (uint16_t)~UCSWRST;  /* clears IE: set it after */
    UREG(id, OFS_IFG)   &= (uint16_t)~UCRXIFG;
    UREG(id, OFS_IE)    = cfg->rx_cb ? UCRXIE : 0u;
    if (s_u[id].dma)
    {
        /* Single transfers, source +1, destination fixed (TXBUF), bytes; one
         * transfer per UCA0TXIFG. DMAIE: the ISR hands over the next chunk. */
        DMACTL0 = (DMACTL0 & (uint16_t)~DMA0TSEL_31) | DMA0TSEL__UCA0TXIFG;   /* UCA0TXIFG */
        DMA0CTL = DMADT_0 | DMADSTINCR_0 | DMASRCINCR_3 | DMADSTBYTE | DMASRCBYTE | DMAIE;
        __data20_write_long((uintptr_t)&DMA0DA, (uint32_t)(uintptr_t)(k_base[id] + OFS_TXBUF));
    }
    s_u[id].running = true;
    return true;
}

void uart_deinit(uart_id_t id)
{
    if ((unsigned)id >= UART_COUNT) { return; }
    UREG(id, OFS_CTLW0) |= UCSWRST;     /* also clears UCxIE */
    DMA0CTL &= (uint16_t)~DMAEN;
    s_u[id].dma_len = 0u;
    s_u[id].running = false;
    s_u[id].head = s_u[id].tail = 0u;
}

static uint16_t used(const uart_state_t *u)
{
    uint16_t h = u->head, t = u->tail;
    return (h >= t) ? (uint16_t)(h - t) : (uint16_t)(u->size - t + h);
}

/*
 * DMA: start one transfer for the contiguous part of the ring between tail
 * and head (the wrap-around becomes a second chunk, started by the DMA ISR).
 * The bytes stay "used" (tail does not move) until the chunk is done, so
 * uart_write cannot overwrite what the DMA is still reading. Call with
 * interrupts off and DMA idle.
 */
static void dma_start(uart_state_t *u, uart_id_t id)
{
    uint16_t h = u->head, t = u->tail;
    if (h == t) { u->dma_len = 0u; return; }
    uint16_t n = (h > t) ? (uint16_t)(h - t) : (uint16_t)(u->size - t);
    u->dma_len = n;
    __data20_write_long((uintptr_t)&DMA0SA, (uint32_t)(uintptr_t)&u->buf[t]);
    DMA0SZ = n;
    /*
     * The DMA trigger is the rising edge of UCA0TXIFG, so a flag that is
     * already set starts nothing: wait for TXBUF to be empty (at most one
     * byte time, only when chunks follow each other), then fire the first
     * transfer by software. Every later byte follows the flag by itself.
     */
    uint16_t guard = 2000u;
    while (!(UREG(id, OFS_IFG) & UCTXIFG) && --guard) { }
    DMACTL0 &= (uint16_t)~DMA0TSEL_31;      /* trigger 0 = DMAREQ for the first byte */
    DMA0CTL |= DMAEN;
    DMA0CTL |= DMAREQ;
    for (guard = 2000u; (DMA0SZ == n) && --guard; ) { }
    DMACTL0 |= DMA0TSEL__UCA0TXIFG;                 /* then UCA0TXIFG */
}

uint16_t uart_write(uart_id_t id, const void *data, uint16_t len)
{
    if ((unsigned)id >= UART_COUNT || !s_u[id].running) { return 0u; }
    uart_state_t *u = &s_u[id];
    const uint8_t *p = (const uint8_t *)data;
    uint16_t n = 0u;

    /*
     * Copy with interrupts ON: a whole picture is hundreds of bytes, and at
     * 1 Mbaud a byte arrives every 160 cycles, so a long critical section
     * overruns the receiver. Only the producer moves head, so copying into
     * the free space first and publishing head afterwards is safe; the ISR
     * only ever advances tail (more room, never less).
     */
    uint16_t room = (uint16_t)(u->size - 1u - used(u));
    if (len > room) { len = room; }
    uint16_t h = u->head;
    while (n < len)
    {
        u->buf[h] = p[n++];
        if (++h >= u->size) { h = 0u; }
    }
    uint16_t s = hal_enter_critical();
    u->head = h;
    if (n && u->dma)
    {
        if (!u->dma_len) { dma_start(u, id); }
    }
    else if (n && !(UREG(id, OFS_IE) & UCTXIE))
    {
        /*
         * TX was idle. Reading UCxIV in the ISR that went idle cleared
         * UCTXIFG although TXBUF was free, so set it again by hand: TXBUF
         * is empty whenever UCTXIE is off (the ISR only turns it off after
         * its last write has moved on to the shift register).
         */
        UREG(id, OFS_IFG) |= UCTXIFG;
        UREG(id, OFS_IE)  |= UCTXIE;
    }
    hal_exit_critical(s);
    return n;
}

void uart_write_all(uart_id_t id, const void *data, uint16_t len)
{
    if ((unsigned)id >= UART_COUNT || !s_u[id].running) { return; }
    const uint8_t *p = (const uint8_t *)data;
    for (;;)
    {
        uint16_t n = uart_write(id, p, len);
        p += n;
        len = (uint16_t)(len - n);
        if (!len) { return; }

        /* Buffer full: sleep until the TX ISR frees a slot */
        __disable_interrupt();
        s_u[id].waiting = true;
        if (used(&s_u[id]) >= (uint16_t)(s_u[id].size - 1u))
        {
            pmm_enter_lpm((s_u[id].clk == UART_CLK_ACLK) ? PMM_LPM3 : PMM_LPM0); /* sets GIE atomically */
        }
        else
        {
            __enable_interrupt();
        }
        s_u[id].waiting = false;
    }
}

bool uart_tx_idle(uart_id_t id)
{
    if ((unsigned)id >= UART_COUNT || !s_u[id].running) { return true; }
    return s_u[id].head == s_u[id].tail && !(UREG(id, OFS_STATW) & UCBUSY);
}

bool uart_flush(uart_id_t id)
{
    if ((unsigned)id >= UART_COUNT || !s_u[id].running) { return false; }

    /* 1. Let the ISR move every queued byte into TXBUF */
    for (;;)
    {
        __disable_interrupt();
        if (s_u[id].head == s_u[id].tail) { __enable_interrupt(); break; }
        s_u[id].waiting = true;
        pmm_enter_lpm((s_u[id].clk == UART_CLK_ACLK) ? PMM_LPM3 : PMM_LPM0);
        s_u[id].waiting = false;
    }

    /*
     * 2. The last byte is still shifting out (UCBUSY, at most ~1.1 ms at
     * 9600 baud). Poll: UCTXCPTIFG cannot mark the last byte (USCI42).
     */
    uint32_t guard;
    for (guard = 200000ul; (UREG(id, OFS_STATW) & UCBUSY) && guard; guard--) { }
    return guard != 0u;
}

/* ------------------------------------------------------------------ ISR */

static bool service(uart_id_t id)
{
    uart_state_t *u = &s_u[id];
    bool wake = false;
    uint16_t iv;
    while ((iv = UREG(id, OFS_IV)) != UCIV__NONE)
    {
        if (iv == UCIV__UCRXIFG)
        {
            bool err = (UREG(id, OFS_STATW) & UCRXERR) != 0u;   /* read before RXBUF */
            uint8_t b = (uint8_t)UREG(id, OFS_RXBUF);           /* clears UCRXIFG and errors */
            if (u->rx_cb && u->rx_cb(id, b, err)) { wake = true; }
        }
        else if (iv == UCIV__UCTXIFG)
        {
            if (u->head != u->tail)
            {
                UREG(id, OFS_TXBUF) = u->buf[u->tail];
                uint16_t next = (uint16_t)(u->tail + 1u);
                if (next >= u->size) { next = 0u; }
                u->tail = next;
            }
            else
            {
                UREG(id, OFS_IE) &= (uint16_t)~UCTXIE;
            }
            if (u->waiting) { wake = true; }
        }
    }
    return wake;
}

#pragma vector = DMA_VECTOR
__interrupt void uart_dma_isr(void)
{
    uart_state_t *u = &s_u[UART_A0];
    if (DMAIV == DMAIV_2)
    {
        uint16_t t = (uint16_t)(u->tail + u->dma_len);
        if (t >= u->size) { t = (uint16_t)(t - u->size); }
        u->tail = t;
        u->dma_len = 0u;
        dma_start(u, UART_A0);
        if (u->waiting) { __bic_SR_register_on_exit(LPM4_bits); }
    }
}

#pragma vector = EUSCI_A0_VECTOR
__interrupt void uart_a0_isr(void) { if (service(UART_A0)) { __bic_SR_register_on_exit(LPM4_bits); } }

/* A1..A3 are unused by this project; their ISRs cost ~450 bytes of the full low FRAM.
   Define UART_ENABLE_A1_A3 to use those instances. */
#ifdef UART_ENABLE_A1_A3
#pragma vector = EUSCI_A1_VECTOR
__interrupt void uart_a1_isr(void) { if (service(UART_A1)) { __bic_SR_register_on_exit(LPM4_bits); } }

#pragma vector = EUSCI_A2_VECTOR
__interrupt void uart_a2_isr(void) { if (service(UART_A2)) { __bic_SR_register_on_exit(LPM4_bits); } }

#pragma vector = EUSCI_A3_VECTOR
__interrupt void uart_a3_isr(void) { if (service(UART_A3)) { __bic_SR_register_on_exit(LPM4_bits); } }
#endif
