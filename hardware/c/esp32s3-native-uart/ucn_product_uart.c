#include "ucn_product_uart.h"

#define DELIM UINT8_C(0xc0)
#define ESC UINT8_C(0xdb)
#define ESC_DELIM UINT8_C(0xdc)
#define ESC_ESC UINT8_C(0xdd)

static uint16_t crc(const uint8_t *bytes, size_t count)
{
    uint16_t value = 0xffffU;
    size_t i;
    unsigned bit;
    for (i = 0; i < count; ++i) {
        value ^= (uint16_t)((uint16_t)bytes[i] << 8U);
        for (bit = 0; bit < 8U; ++bit) {
            const uint16_t poly = (value & 0x8000U) != 0U ? 0x1021U : 0U;
            value = (uint16_t)(((uint32_t)value << 1U) ^ poly);
        }
    }
    return value;
}

static size_t escaped_size(uint8_t byte)
{
    return byte == DELIM || byte == ESC ? 2U : 1U;
}

static size_t append(uint8_t *output, uint8_t byte)
{
    if (escaped_size(byte) == 1U) { output[0] = byte; return 1U; }
    output[0] = ESC;
    output[1] = byte == DELIM ? ESC_DELIM : ESC_ESC;
    return 2U;
}

size_t ucn_product_uart_encode(const uint8_t *frame, size_t size, uint8_t *output, size_t capacity)
{
    uint16_t sum;
    uint8_t hi, lo;
    size_t i, offset = 0U, needed;
    uintptr_t input_addr, output_addr;
    if (!frame || !output || size == 0U || size > UCN_PRODUCT_UART_FRAME_MAX) return 0U;
    sum = crc(frame, size);
    hi = (uint8_t)(sum >> 8U); lo = (uint8_t)sum;
    needed = 2U + escaped_size(hi) + escaped_size(lo);
    for (i = 0; i < size; ++i) needed += escaped_size(frame[i]);
    input_addr = (uintptr_t)frame; output_addr = (uintptr_t)output;
    if (needed > capacity || (input_addr <= output_addr ? output_addr - input_addr < size :
        input_addr - output_addr < needed)) return 0U;
    output[offset++] = DELIM;
    for (i = 0; i < size; ++i) offset += append(&output[offset], frame[i]);
    offset += append(&output[offset], hi);
    offset += append(&output[offset], lo);
    output[offset++] = DELIM;
    return offset;
}

ucn_uart_receive_t ucn_product_uart_rx_push(ucn_product_uart_rx_t *rx, uint8_t byte)
{
    if (!rx) return UCN_UART_DISCARDED;
    rx->frame_size = 0U;
    if (byte == DELIM) {
        ucn_uart_receive_t result = UCN_UART_MORE;
        if (rx->discard || rx->escaped || rx->used != 0U) {
            result = UCN_UART_DISCARDED;
            if (!rx->discard && !rx->escaped && rx->used > 2U) {
                const size_t n = rx->used - 2U;
                if (crc(rx->body, n) == (uint16_t)(((uint16_t)rx->body[n] << 8U) | rx->body[n + 1U])) {
                    rx->frame_size = n;
                    result = UCN_UART_FRAME;
                }
            }
        }
        rx->active = 1U; rx->discard = 0U; rx->escaped = 0U; rx->used = 0U;
        return result;
    }
    if (!rx->active || rx->discard) return UCN_UART_MORE;
    if (rx->escaped) {
        rx->escaped = 0U;
        if (byte == ESC_DELIM) byte = DELIM;
        else if (byte == ESC_ESC) byte = ESC;
        else { rx->discard = 1U; return UCN_UART_MORE; }
    } else if (byte == ESC) { rx->escaped = 1U; return UCN_UART_MORE; }
    if (rx->used == sizeof(rx->body)) rx->discard = 1U;
    else rx->body[rx->used++] = byte;
    return UCN_UART_MORE;
}

static bool same_owner(ucn_handle_t a, ucn_handle_t b)
{
    return a.runtime_instance == b.runtime_instance && a.owner_instance == b.owner_instance;
}

bool ucn_product_uart_idle_guard(ucn_product_uart_idle_guard_t *guard, uint64_t now_us,
    bool fifo_empty, bool shifter_idle)
{
    if (!guard) return false;
    if (!fifo_empty) { guard->saw_empty = false; return false; }
    if (!guard->saw_empty || now_us < guard->first_empty_us) {
        guard->first_empty_us = now_us;
        guard->saw_empty = true;
        return false;
    }
    return now_us - guard->first_empty_us >= 10U && shifter_idle;
}

static bool same_handle(ucn_handle_t a, ucn_handle_t b)
{
    return same_owner(a, b) && a.slot == b.slot && a.generation == b.generation &&
        a.object_kind == b.object_kind && a.reserved_zero == b.reserved_zero;
}

ucn_result_t ucn_product_uart_tx_bind(ucn_product_uart_tx_t *tx, ucn_link_handle_t link)
{
    if (!tx || link.runtime_instance == 0U || link.owner_instance == 0U || link.generation == 0U ||
        link.object_kind != UCN_OBJECT_KIND_LINK || link.reserved_zero) return UCN_ERR_ARGUMENT;
    if (tx->length || tx->closed || (tx->link.generation && (!same_owner(tx->link, link) ||
        tx->link.slot != link.slot || link.generation <= tx->link.generation))) return UCN_ERR_STATE;
    tx->link = link;
    return UCN_OK;
}

ucn_driver_submit_result_t ucn_product_uart_tx_submit(void *context, ucn_link_handle_t link,
    const uint8_t *frame, size_t size, ucn_driver_token_t token)
{
    ucn_product_uart_tx_t *tx = context;
    size_t length;
    if (!tx || tx->link.generation == 0U || !same_handle(tx->link, link) ||
        !same_owner(link, token) || token.generation == 0U ||
        token.object_kind != UCN_OBJECT_KIND_ADAPTER_TX || token.reserved_zero) return UCN_ERR_ARGUMENT;
    if (tx->length || tx->closed) return UCN_DRIVER_NOT_SUBMITTED;
    length = ucn_product_uart_encode(frame, size, tx->carrier, sizeof(tx->carrier));
    if (!length) return UCN_ERR_ARGUMENT;
    tx->length = length;
    tx->offset = 0U;
    tx->terminal = false;
    tx->token = token;
    return UCN_DRIVER_SUBMITTED;
}

ucn_result_t ucn_product_uart_tx_cancel(void *context, ucn_driver_token_t token)
{
    ucn_product_uart_tx_t *tx = context;
    if (!tx || !tx->length || !same_handle(tx->token, token)) return UCN_ERR_NOT_FOUND;
    if (tx->offset) return UCN_ERR_STATE;
    tx->length = 0U;
    return UCN_OK;
}

const uint8_t *ucn_product_uart_tx_window(const ucn_product_uart_tx_t *tx, size_t *size)
{
    if (!size) return NULL;
    *size = tx && tx->length ? tx->length - tx->offset : 0U;
    return *size ? &tx->carrier[tx->offset] : NULL;
}

ucn_result_t ucn_product_uart_tx_advance(ucn_product_uart_tx_t *tx, size_t accepted)
{
    if (!tx || !tx->length || tx->terminal || accepted > tx->length - tx->offset) return UCN_ERR_ARGUMENT;
    tx->offset += accepted;
    return UCN_OK;
}

bool ucn_product_uart_tx_idle(ucn_product_uart_tx_t *tx)
{
    if (!tx || !tx->length || tx->offset != tx->length) return false;
    tx->terminal = true;
    return true;
}

bool ucn_product_uart_tx_terminal(const ucn_product_uart_tx_t *tx, ucn_driver_token_t *token)
{
    if (!tx || !token || !tx->length || !tx->terminal) return false;
    *token = tx->token;
    return true;
}

ucn_result_t ucn_product_uart_tx_ack(ucn_product_uart_tx_t *tx, ucn_driver_token_t token)
{
    if (!tx || !tx->length || !tx->terminal || !same_handle(tx->token, token)) return UCN_ERR_STATE;
    tx->length = 0U;
    tx->offset = 0U;
    tx->terminal = false;
    return UCN_OK;
}
