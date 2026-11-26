#include "ucn_product_uart.h"
#include "internal/ucn_adapter.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <string.h>

static void codec(void)
{
    static const uint8_t frame[] = {0x61, 0xc0, 0xdb, 0x01};
    static const uint8_t golden[] = {0xc0, 0x61, 0xdb, 0xdc, 0xdb, 0xdd, 0x01, 0x54, 0xad, 0xc0};
    static const uint8_t malformed[] = {0xc0, 0xdb, 0x01, 0x61, 0x9d, 0x77, 0xc0};
    ucn_product_uart_rx_t rx = {0};
    uint8_t encoded[UCN_PRODUCT_UART_CARRIER_MAX];
    size_t i;

    memset(encoded, 0xaa, sizeof(encoded));
    assert(ucn_product_uart_encode(frame, sizeof(frame), encoded, sizeof(golden) - 1) == 0);
    for (i = 0; i < sizeof(encoded); ++i) assert(encoded[i] == 0xaa);
    assert(ucn_product_uart_encode(frame, sizeof(frame), encoded, sizeof(encoded)) == sizeof(golden));
    assert(memcmp(encoded, golden, sizeof(golden)) == 0);
    for (i = 0; i < sizeof(golden) - 1; ++i) assert(ucn_product_uart_rx_push(&rx, golden[i]) == UCN_UART_MORE);
    assert(ucn_product_uart_rx_push(&rx, golden[i]) == UCN_UART_FRAME);
    assert(rx.frame_size == sizeof(frame) && memcmp(rx.body, frame, sizeof(frame)) == 0);

    encoded[sizeof(golden) - 2] ^= 1U;
    for (i = 0; i < sizeof(golden) - 1; ++i) assert(ucn_product_uart_rx_push(&rx, encoded[i]) == UCN_UART_MORE);
    assert(ucn_product_uart_rx_push(&rx, encoded[i]) == UCN_UART_DISCARDED && rx.frame_size == 0);
    for (i = 0; i < sizeof(malformed) - 1; ++i) assert(ucn_product_uart_rx_push(&rx, malformed[i]) == UCN_UART_MORE);
    assert(ucn_product_uart_rx_push(&rx, malformed[i]) == UCN_UART_DISCARDED);

    assert(ucn_product_uart_rx_push(&rx, 0xc0) == UCN_UART_MORE);
    for (i = 0; i < UCN_PRODUCT_UART_FRAME_MAX + 3; ++i)
        assert(ucn_product_uart_rx_push(&rx, 0x61) == UCN_UART_MORE);
    assert(ucn_product_uart_rx_push(&rx, 0xc0) == UCN_UART_DISCARDED);
    /* Sharing the last delimiter is safe; recover the next exact frame. */
    for (i = 1; i < sizeof(golden) - 1; ++i) assert(ucn_product_uart_rx_push(&rx, golden[i]) == UCN_UART_MORE);
    assert(ucn_product_uart_rx_push(&rx, golden[i]) == UCN_UART_FRAME);
}

static void queue_and_retire(void)
{
    const uint8_t frame[] = {0x61};
    const uint8_t wire[] = {0xc0, 0x61, 0x9d, 0x77, 0xc0};
    const ucn_link_handle_t link = {1U, 2U, 1U, 1U, UCN_OBJECT_KIND_LINK, 0U};
    const ucn_driver_token_t first = {1U, 2U, 1U, 1U, UCN_OBJECT_KIND_ADAPTER_TX, 0U};
    const ucn_driver_token_t second = {1U, 2U, 2U, 1U, UCN_OBJECT_KIND_ADAPTER_TX, 0U};
    ucn_product_uart_tx_t tx = {0};
    ucn_driver_token_t terminal = {0};
    size_t size;
    const uint8_t *remaining;

    assert(ucn_product_uart_tx_bind(&tx, link) == UCN_OK);
    assert(ucn_product_uart_tx_submit(&tx, link, frame, sizeof(frame), first) == UCN_DRIVER_SUBMITTED);
    assert(ucn_product_uart_tx_submit(&tx, link, frame, sizeof(frame), second) == UCN_DRIVER_NOT_SUBMITTED);
    remaining = ucn_product_uart_tx_window(&tx, &size);
    assert(size == sizeof(wire) && memcmp(remaining, wire, size) == 0);
    assert(ucn_product_uart_tx_advance(&tx, size + 1U) != UCN_OK);
    assert(!ucn_product_uart_tx_idle(&tx));
    assert(ucn_product_uart_tx_advance(&tx, 2U) == UCN_OK);
    assert(ucn_product_uart_tx_cancel(&tx, first) != UCN_OK);
    assert(ucn_product_uart_tx_bind(&tx, link) != UCN_OK);
    remaining = ucn_product_uart_tx_window(&tx, &size);
    assert(size == sizeof(wire) - 2U && memcmp(remaining, wire + 2U, size) == 0);
    assert(ucn_product_uart_tx_advance(&tx, size) == UCN_OK);
    assert(!ucn_product_uart_tx_terminal(&tx, &terminal));
    assert(ucn_product_uart_tx_idle(&tx));
    assert(ucn_product_uart_tx_terminal(&tx, &terminal) && terminal.slot == first.slot);
    assert(ucn_product_uart_tx_ack(&tx, second) != UCN_OK);
    assert(ucn_product_uart_tx_submit(&tx, link, frame, sizeof(frame), second) == UCN_DRIVER_NOT_SUBMITTED);
    assert(ucn_product_uart_tx_ack(&tx, terminal) == UCN_OK);
    assert(!ucn_product_uart_tx_terminal(&tx, &terminal));
    assert(ucn_product_uart_tx_submit(&tx, link, frame, sizeof(frame), second) == UCN_DRIVER_SUBMITTED);
    assert(ucn_product_uart_tx_cancel(&tx, second) == UCN_OK);
    assert(!ucn_product_uart_tx_terminal(&tx, &terminal));
}

static void uart_idle_transition(void)
{
    ucn_product_uart_idle_guard_t guard = {0};
    assert(!ucn_product_uart_idle_guard(&guard, 100U, false, false));
    assert(!ucn_product_uart_idle_guard(&guard, 800U, true, true));
    assert(!ucn_product_uart_idle_guard(&guard, 809U, true, true));
    assert(!ucn_product_uart_idle_guard(&guard, 810U, true, false));
    assert(ucn_product_uart_idle_guard(&guard, 811U, true, true));
    assert(!ucn_product_uart_idle_guard(&guard, 812U, false, true));
    assert(!ucn_product_uart_idle_guard(&guard, 813U, true, true));
    assert(!ucn_product_uart_idle_guard(&guard, 1U, true, true));
}

static ucn_result_t enter(void *context)
{
    (void)context;
    return UCN_OK;
}

static void leave(void *context) { (void)context; }

static void adapter_keeps_in_doubt_token(void)
{
    static ucn_i_adapter_t adapter;
    ucn_product_uart_tx_t tx = {0};
    ucn_ports_t ports = {0};
    ucn_link_port_t port = {0};
    ucn_link_handle_t current;
    ucn_driver_token_t first, terminal;
    ucn_i_adapter_tx_view_t view;
    const uint8_t bytes[] = {0x61U};
    size_t pending;

    port.struct_size = sizeof(port); port.api_version = UCN_API_VERSION;
    port.link_instance = 10U; port.frame_mtu = UCN_PRODUCT_UART_FRAME_MAX; port.context = &tx;
    port.tx.struct_size = sizeof(port.tx); port.tx.api_version = UCN_API_VERSION;
    port.tx.submit = ucn_product_uart_tx_submit; port.tx.cancel = ucn_product_uart_tx_cancel;
    ports.struct_size = sizeof(ports); ports.api_version = UCN_API_VERSION;
    ports.links = &port; ports.link_count = 1U;
    ports.state_lock.struct_size = sizeof(ports.state_lock); ports.state_lock.api_version = UCN_API_VERSION;
    ports.state_lock.enter = enter; ports.state_lock.leave = leave;
    ports.driver_callback_gate = ports.state_lock;
    ports.driver_callback_gate.context = &ports;
    assert(ucn_i_adapter_init(&adapter, 123U, 4U, &ports) == UCN_OK);
    assert(ucn_i_adapter_link_handle(&adapter, 0U, &current) == UCN_OK);
    assert(ucn_product_uart_tx_bind(&tx, current) == UCN_OK);
    assert(ucn_i_adapter_tx_reserve(&adapter, 0U, 10U, 5U, &first) == UCN_OK);
    assert(ucn_i_adapter_tx_submit(&adapter, first, bytes, sizeof(bytes), &view) == UCN_OK);
    assert(view.state == UCN_I_ADAPTER_TX_SUBMITTED);

    assert(ucn_product_uart_tx_advance(&tx, 2U) == UCN_OK);
    assert(ucn_i_adapter_tx_cancel(&adapter, &first) == UCN_ERR_IN_DOUBT);
    tx.closed = true;
    assert(ucn_i_adapter_tx_retire(&adapter, &first) != UCN_OK);
    assert(ucn_product_uart_tx_window(&tx, &pending) != NULL && pending == 3U);
    assert(ucn_product_uart_tx_advance(&tx, pending) == UCN_OK);
    assert(!ucn_product_uart_tx_terminal(&tx, &terminal));
    assert(ucn_product_uart_tx_idle(&tx));
    assert(ucn_product_uart_tx_terminal(&tx, &terminal));
    assert(ucn_i_adapter_tx_complete(&adapter, terminal, UCN_OK, NULL) == UCN_OK);
    assert(ucn_product_uart_tx_ack(&tx, terminal) == UCN_OK);
    assert(ucn_i_adapter_tx_retire(&adapter, &first) == UCN_OK);
    assert(ucn_product_uart_tx_submit(&tx, current, bytes, sizeof(bytes), first) == UCN_DRIVER_NOT_SUBMITTED);
    assert(ucn_i_adapter_tx_reserve(&adapter, 0U, 10U, 5U, &first) == UCN_ERR_STATE);
}

int main(void)
{
    codec();
    queue_and_retire();
    uart_idle_transition();
    adapter_keeps_in_doubt_token();
    return 0;
}
