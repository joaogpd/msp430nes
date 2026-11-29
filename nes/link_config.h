/*
 * link_config.h - terminal link settings (firmware side)
 *
 * UART_BAUD must match the terminal (tools/launch_terminal.ps1 and
 * tools/capture.py pick it from the port):
 *   1000000  external FTDI module (FT232R, COM port of the FTDI) on
 *            P2.0 (TXD) / P2.1 (RXD) at J101 with the J101 RXD/TXD
 *            jumpers REMOVED. 16 MHz / 16, exact with UCOS16.
 *   115200   the LaunchPad's own COM port ("MSP Application UART1") with
 *            the J101 RXD/TXD jumpers fitted.
 * UART_TX_DMA 1: DMA channel 0 feeds TXBUF from the TX ring; 0: a TX
 * interrupt per byte (needed only to compare the CPU cost).
 */
#ifndef NES_LINK_CONFIG_H_
#define NES_LINK_CONFIG_H_

#ifndef UART_BAUD
#define UART_BAUD    1000000ul
#endif
#ifndef UART_TX_DMA
#define UART_TX_DMA  1
#endif

#endif
