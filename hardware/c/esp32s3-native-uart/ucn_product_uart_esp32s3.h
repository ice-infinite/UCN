#ifndef UCN_PRODUCT_UART_ESP32S3_H
#define UCN_PRODUCT_UART_ESP32S3_H

#include "internal/ucn_adapter.h"
#include "ucn_product_uart.h"

/* Caller owns an already configured UART1 or UART2 exclusively (no buffered
 * IDF driver, DMA, or ISR touching its FIFO). Poll and Owner use one task.
 * On IN_DOUBT the Coordinator fences the Link; do not zero an active TX. */
typedef struct ucn_product_uart_esp32s3 {
    ucn_product_uart_tx_t tx;
    ucn_product_uart_rx_t rx;
    ucn_i_adapter_t *adapter;
    ucn_product_uart_idle_guard_t idle;
    ucn_link_handle_t epoch;
    uint32_t peer_locator;
    uint8_t uart_number;
    bool wrote_fifo;
    bool faulted;
} ucn_product_uart_esp32s3_t;

/* Initialize fresh caller storage for a dedicated, already configured and
 * clean physical UART epoch. Caller proves old RX/TX is gone before using
 * fresh storage; this function does not reconfigure or clear a live port. */
ucn_result_t ucn_product_uart_esp32s3_start(ucn_product_uart_esp32s3_t *port,
    ucn_i_adapter_t *adapter, uint16_t slot, uint8_t uart_number, uint32_t peer_locator);

/* Never uses UART0 and never re-tags physical data onto a different epoch. */
ucn_result_t ucn_product_uart_esp32s3_poll(ucn_product_uart_esp32s3_t *port);
#endif
