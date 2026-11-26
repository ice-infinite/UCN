#ifndef UCN_PRODUCT_UART_H
#define UCN_PRODUCT_UART_H

#include <stddef.h>
#include <stdint.h>
#include "ucn/ucn_driver.h"

/* Product UART carrier only. The decoded body is an unchanged UCN frame. */
#define UCN_PRODUCT_UART_FRAME_MAX 160U
#define UCN_PRODUCT_UART_CARRIER_MAX (2U + 2U * (UCN_PRODUCT_UART_FRAME_MAX + 2U))

typedef enum ucn_uart_receive {
    UCN_UART_MORE, UCN_UART_FRAME, UCN_UART_DISCARDED
} ucn_uart_receive_t;

/* Start from zero and reset to zero on physical Link replacement. */
typedef struct ucn_product_uart_rx {
    uint8_t body[UCN_PRODUCT_UART_FRAME_MAX + 2U];
    size_t used;
    size_t frame_size;
    uint8_t active;
    uint8_t escaped;
    uint8_t discard;
} ucn_product_uart_rx_t;

/* Returns zero without changing output for invalid size, overlap or insufficient capacity. */
size_t ucn_product_uart_encode(const uint8_t *frame, size_t size, uint8_t *output, size_t capacity);

/* FRAME is valid only until the next push/reset. A delimiter also arms the next frame. */
ucn_uart_receive_t ucn_product_uart_rx_push(ucn_product_uart_rx_t *rx, uint8_t byte);

typedef struct ucn_product_uart_idle_guard {
    uint64_t first_empty_us;
    bool saw_empty;
} ucn_product_uart_idle_guard_t;

/* Start the settle interval when the FIFO is observed empty, not when the
 * final byte is written into it. Timing alone never proves shifter idle. */
bool ucn_product_uart_idle_guard(ucn_product_uart_idle_guard_t *guard, uint64_t now_us,
    bool fifo_empty, bool shifter_idle);

/* Serialized by the product's single UART pump; drivers never call the Owner. */
typedef struct ucn_product_uart_tx {
    ucn_link_handle_t link;
    ucn_driver_token_t token;
    uint8_t carrier[UCN_PRODUCT_UART_CARRIER_MAX];
    size_t length;
    size_t offset;
    bool terminal;
    bool closed;
} ucn_product_uart_tx_t;

/* Bind zero storage or a newer handle of the same idle Adapter slot. */
ucn_result_t ucn_product_uart_tx_bind(ucn_product_uart_tx_t *tx, ucn_link_handle_t link);
/* These two functions implement the existing TX Driver SPI. */
ucn_driver_submit_result_t ucn_product_uart_tx_submit(void *context, ucn_link_handle_t link,
    const uint8_t *frame, size_t size, ucn_driver_token_t token);
ucn_result_t ucn_product_uart_tx_cancel(void *context, ucn_driver_token_t token);
/* A nonblocking HAL writes at most this window and advances only accepted bytes. */
const uint8_t *ucn_product_uart_tx_window(const ucn_product_uart_tx_t *tx, size_t *size);
ucn_result_t ucn_product_uart_tx_advance(ucn_product_uart_tx_t *tx, size_t accepted);
/* Call only with evidence FIFO AND shifter are idle, not merely FIFO space. */
bool ucn_product_uart_tx_idle(ucn_product_uart_tx_t *tx);
bool ucn_product_uart_tx_terminal(const ucn_product_uart_tx_t *tx, ucn_driver_token_t *token);
/* Call only after the exact completion was accepted by Adapter ingress. */
ucn_result_t ucn_product_uart_tx_ack(ucn_product_uart_tx_t *tx, ucn_driver_token_t token);
#endif
