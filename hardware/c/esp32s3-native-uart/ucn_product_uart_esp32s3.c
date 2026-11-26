#include "ucn_product_uart_esp32s3.h"

#include "esp_timer.h"
#include "hal/uart_ll.h"

#define UART_PUMP_BYTES 32U
#define UART_RX_FAULTS (UART_INTR_RXFIFO_OVF | UART_INTR_FRAM_ERR | UART_INTR_PARITY_ERR)

ucn_result_t ucn_product_uart_esp32s3_start(ucn_product_uart_esp32s3_t *port,
    ucn_i_adapter_t *adapter, uint16_t slot, uint8_t uart_number, uint32_t peer_locator)
{
    ucn_result_t result;
    ucn_link_handle_t handle;
    if (!port || !adapter || port->adapter || port->tx.link.generation || !peer_locator ||
        uart_number < 1U || uart_number > 2U) return UCN_ERR_ARGUMENT;
    result = ucn_i_adapter_link_handle(adapter, slot, &handle);
    if (result != UCN_OK) return result;
    result = ucn_product_uart_tx_bind(&port->tx, handle);
    if (result != UCN_OK) return result;
    port->epoch = handle;
    port->adapter = adapter;
    port->uart_number = uart_number;
    port->peer_locator = peer_locator;
    return UCN_OK;
}

static ucn_result_t poll_tx(ucn_product_uart_esp32s3_t *port, uart_dev_t *uart)
{
    ucn_driver_token_t token;
    size_t remaining, budget;
    const uint8_t *bytes = ucn_product_uart_tx_window(&port->tx, &remaining);
    uint64_t now;
    if (remaining) {
        budget = uart_ll_get_txfifo_len(uart);
        if (budget > UART_PUMP_BYTES) budget = UART_PUMP_BYTES;
        if (budget > remaining) budget = remaining;
        if (budget) {
            uart_ll_write_txfifo(uart, bytes, (uint32_t)budget);
            port->idle.saw_empty = false;
            port->wrote_fifo = true;
            return ucn_product_uart_tx_advance(&port->tx, budget);
        }
        return UCN_OK;
    }
    now = (uint64_t)esp_timer_get_time();
    if (port->wrote_fifo) {
        const bool empty = uart_ll_get_txfifo_len(uart) == UART_LL_FIFO_DEF_LEN;
        if (ucn_product_uart_idle_guard(&port->idle, now, empty, uart_ll_is_tx_idle(uart)))
            (void)ucn_product_uart_tx_idle(&port->tx);
    }
    if (ucn_product_uart_tx_terminal(&port->tx, &token)) {
        ucn_tx_meta_t meta = {0};
        ucn_result_t result;
        meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION; meta.timestamp_us = now;
        result = ucn_i_adapter_tx_complete(port->adapter, token, UCN_OK, &meta);
        if (result != UCN_OK) return result;
        result = ucn_product_uart_tx_ack(&port->tx, token);
        if (result == UCN_OK) port->wrote_fifo = false;
        return result;
    }
    return UCN_OK;
}

ucn_result_t ucn_product_uart_esp32s3_poll(ucn_product_uart_esp32s3_t *port)
{
    uart_dev_t *uart;
    uint8_t bytes[UART_PUMP_BYTES];
    uint32_t n, i;
    ucn_result_t result;
    if (!port || !port->adapter || !port->epoch.generation || !port->peer_locator ||
        port->uart_number < 1U || port->uart_number > 2U) return UCN_ERR_ARGUMENT;
    uart = UART_LL_GET_HW(port->uart_number);
    if (port->faulted) {
        if (!port->wrote_fifo) return UCN_ERR_IN_DOUBT;
        result = poll_tx(port, uart); /* drain only the still-held old TX */
        return result == UCN_OK ? UCN_ERR_IN_DOUBT : result;
    }
    if (port->tx.link.generation != port->epoch.generation) return UCN_ERR_STATE;
    n = uart_ll_get_rxfifo_len(uart);
    if (n > sizeof(bytes)) n = sizeof(bytes);
    if (n) uart_ll_read_rxfifo(uart, bytes, n);
    if ((uart_ll_get_intraw_mask(uart) & UART_RX_FAULTS) != 0U) {
        port->rx.used = 0U; port->rx.frame_size = 0U; port->rx.active = 0U;
        port->rx.escaped = 0U; port->rx.discard = 0U; port->faulted = true;
        port->tx.closed = true;
        if (!port->wrote_fifo) return UCN_ERR_IN_DOUBT;
        result = poll_tx(port, uart);
        if (result != UCN_OK) return result;
        return UCN_ERR_IN_DOUBT;
    }
    for (i = 0U; i < n; ++i) {
        if (ucn_product_uart_rx_push(&port->rx, bytes[i]) == UCN_UART_FRAME) {
            ucn_rx_meta_t meta = {0};
            meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
            meta.timestamp_us = (uint64_t)esp_timer_get_time(); meta.sender_discriminator = port->peer_locator;
            result = ucn_i_adapter_rx_publish(port->adapter, port->epoch, port->rx.body, port->rx.frame_size, &meta);
            if (result != UCN_OK && result != UCN_ERR_NO_SPACE && result != UCN_ERR_STATE) return result;
        }
    }
    return poll_tx(port, uart);
}
