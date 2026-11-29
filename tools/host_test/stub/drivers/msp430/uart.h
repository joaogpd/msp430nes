#ifndef STUB_UART_H
#define STUB_UART_H
#include <stdint.h>
#include <stdbool.h>
typedef enum { UART_A0 = 0 } uart_id_t;
void uart_write_all(uart_id_t id, const void *data, uint16_t len);
bool uart_tx_idle(uart_id_t id);
#endif
