/* Real JOIN and Foundation first; a merely constructed DTO cannot start the
 * Capability leaf. Break caught: missing Coordinator or bypass of ACTIVE. */
#define main native_join_regression_main
#include "test_native_join.c"
#undef main
#include "internal/ucn_native_capability.h"
#include "native_reauth_fixture.h"
#include "ucn_product_uart.h"
#include <inttypes.h>
#include <stdlib.h>

#if UCN_PERSIST_DOMAIN_COUNT >= 3U
static ucn_i_native_capability_t cap;
static ucn_i_capability_owner_t cap_owner;
static native_join_fixture_lock_t cap_lock;
static ucn_i_native_capability_t peer_cap;
static ucn_i_capability_owner_t peer_owner;
static native_join_fixture_lock_t peer_lock;
static uint64_t next_c0 = 1U;
static uint64_t peer_counter = 1U, capability_ready_now;
static int capability_drop_ack;
static int capability_first_not_submitted;
#ifdef UCN_MIXED_NATIVE_FIXTURE
static bool mixed_route_control, mixed_multiple_services, mixed_deny_second, mixed_recover_second, mixed_fresh;
static bool mixed_reopen;
static bool mixed_msg_m6, mixed_msg_one_way, mixed_msg_small;
#endif
static ucn_i_security_acl_rule_t device_rules[64], authority_rules[64];
static ucn_result_t fill_capability_policy(ucn_i_security_acl_rule_t *rules,
    const ucn_i_security_candidate_t *candidate, const ucn_i_security_acl_rule_t **out, uint16_t *count)
{
    uint16_t n = 0U, op, layer, direction, service, service_count = 1U;
#ifdef UCN_NATIVE_DYNAMIC_CONTROL_FIXTURE
    service_count = 2U;
#elif defined(UCN_MIXED_NATIVE_FIXTURE)
    if (mixed_multiple_services && !(mixed_deny_second && candidate->session_generation > 1U &&
        (!mixed_fresh || candidate->session_generation == 2U)))
        service_count = 2U;
#endif
    for (op = 0x101U; op <= 0x108U; ++op) for (layer = 0U; layer < 2U; ++layer)
        for (direction = 1U; direction <= 2U; ++direction) {
            ucn_i_security_acl_rule_t *r = &rules[n++];
            memset(r, 0, sizeof(*r)); memcpy(r->peer_principal, candidate->peer.principal, 16U);
            r->peer_binding_generation = candidate->peer.binding_generation; r->protocol_opcode = op;
            memcpy(r->context_fingerprint, layer ? candidate->hop_fingerprint : candidate->origin_fingerprint, 16U);
            r->direction = (uint8_t)direction;
        }
    for (service = 1U; service <= service_count; ++service)
      for (layer = 0U; layer < 2U; ++layer) for (direction = 1U; direction <= 2U; ++direction) {
#ifdef UCN_MIXED_NATIVE_FIXTURE
        if (mixed_msg_one_way && service == 1U && direction == UCN_I_SECURITY_ACCESS_INBOUND) continue;
#endif
        ucn_i_security_acl_rule_t *r = &rules[n++];
        memset(r, 0, sizeof(*r)); memcpy(r->peer_principal, candidate->peer.principal, 16U);
        r->peer_binding_generation = candidate->peer.binding_generation; r->service_id = service;
        memcpy(r->context_fingerprint, layer ? candidate->hop_fingerprint : candidate->origin_fingerprint, 16U);
        r->direction = (uint8_t)direction;
    }
#if defined(UCN_NATIVE_DYNAMIC_CONTROL_FIXTURE) || defined(UCN_MIXED_NATIVE_FIXTURE)
#ifdef UCN_MIXED_NATIVE_FIXTURE
    if (mixed_route_control)
#endif
    { const uint16_t route_ops[4]={0x201U,0x202U,0x203U,0x206U}; unsigned index;
      for(index=0U;index<4U;++index) for(layer=0U;layer<2U;++layer) for(direction=1U;direction<=2U;++direction) {
          ucn_i_security_acl_rule_t *r=&rules[n++]; memset(r,0,sizeof(*r));
          memcpy(r->peer_principal,candidate->peer.principal,16U); r->peer_binding_generation=candidate->peer.binding_generation;
          r->protocol_opcode=route_ops[index]; r->direction=(uint8_t)direction;
          memcpy(r->context_fingerprint,layer?candidate->hop_fingerprint:candidate->origin_fingerprint,16U);
      }
    }
#endif
    *out = rules; *count = n; return UCN_OK;
}
static ucn_result_t capability_policy(void *ctx, const ucn_i_security_candidate_t *candidate,
    const ucn_i_security_acl_rule_t **out, uint16_t *count)
{
    return fill_capability_policy(ctx == &device ? device_rules : authority_rules, candidate, out, count);
}
static ucn_result_t cap_lock_enter(void *ctx)
{
    native_join_fixture_lock_t *lock = ctx;
    if (lock->held) return UCN_ERR_STATE;
    lock->held = 1U; return UCN_OK;
}
static void cap_lock_leave(void *ctx) { ((native_join_fixture_lock_t *)ctx)->held = 0U; }

static ucn_result_t reserve_c0(void *ctx, ucn_i_security_owner_t *security,
    ucn_i_security_handle_t session, uint64_t *out)
{
    uint64_t *counter = ctx;
    (void)security; (void)session;
    if (*counter == UINT64_MAX) return UCN_ERR_EXHAUSTED;
    *out = (*counter)++; return UCN_OK;
}

/* The baseline deliberately has no Coordinator. A RED run links this explicit
 * absent-feature shim, so failure is the requested behavioral assertion. */
#ifdef UCN_CAPABILITY_RED
ucn_result_t ucn_i_native_capability_init(ucn_i_native_capability_t *c,
    const ucn_i_native_capability_config_t *config, uint64_t now)
{ (void)c; (void)config; (void)now; return UCN_ERR_UNSUPPORTED; }
ucn_result_t ucn_i_native_capability_selected(ucn_i_native_capability_t *c, uint64_t now,
    ucn_i_capability_ref_t *r, ucn_i_cached_capability_t *v, ucn_i_profile_select_t *s)
{ (void)c; (void)now; (void)r; (void)v; (void)s; return UCN_ERR_UNSUPPORTED; }
#endif
#ifdef UCN_CAPABILITY_RECEIVE_RED
ucn_result_t ucn_i_native_capability_receive_claimed(ucn_i_native_capability_t *c,
    const ucn_i_adapter_rx_view_t *rx, uint64_t now)
{ (void)c; (void)rx; (void)now; return UCN_ERR_UNSUPPORTED; }
#endif
#if defined(UCN_CAPABILITY_RED) || defined(UCN_CAPABILITY_DRIVE_RED)
ucn_result_t ucn_i_native_capability_drive_one(ucn_i_native_capability_t *c, uint64_t now)
{ (void)c; (void)now; return UCN_ERR_UNSUPPORTED; }
#endif
#ifdef UCN_CAPABILITY_STOP_RED
ucn_result_t ucn_i_native_capability_stop(ucn_i_native_capability_t *c, uint64_t now)
{ (void)c; (void)now; return UCN_ERR_UNSUPPORTED; }
ucn_result_t ucn_i_native_capability_quiescent(ucn_i_native_capability_t *c, bool *quiet)
{ (void)c; (void)quiet; return UCN_ERR_UNSUPPORTED; }
#endif

static int capability_ready_pair_with_peer_discovery_lease(uint64_t discovery_lease_us)
{
    ucn_i_native_capability_config_t config = {0};
    ucn_i_lock_ops_t lock = {0};
    ucn_i_capability_ref_t ref;
    ucn_i_cached_capability_t value;
    ucn_i_profile_select_t selected;
    uint64_t now, selected_now;
    REQUIRE(reset_pair() == 0);
    for (now = 301U; now < 4000U; ++now) {
        REQUIRE(tick(now, true) == 0);
        if (device.join.active && authority.join.active) break;
    }
    REQUIRE(now < 4000U);
    REQUIRE(ucn_i_native_join_handoff(&device.join, now, &current_device) == UCN_OK);
    REQUIRE(ucn_i_native_join_handoff(&authority.join, now, &current_authority) == UCN_OK);
    lock.struct_size = sizeof(lock); lock.api_version = UCN_I_LOCK_OPS_VERSION;
    lock.context = &cap_lock; lock.enter = cap_lock_enter; lock.leave = cap_lock_leave;
    REQUIRE(ucn_i_capability_owner_init(&cap_owner, 10U, 42U, 30U, 23U,
        1000000U, 1000000U, &lock) == UCN_OK);
    config.adapter = &device.adapter; config.security = &device.security;
    config.capability_owner = &cap_owner; config.join_parents = &device.join;
    config.callback_gate = &device.callback_gate; config.session = current_device.session;
    config.candidate = current_device.candidate; config.reserve_c0 = reserve_c0; config.counter_context = &next_c0;
    config.deadline_us = now + 1000000U; config.retry_interval_us = 1000U;
    config.physical_peer = 77U; config.link_generation = device.config.link_generation; config.owner_instance = 31U;
    config.max_attempts = 100U; config.device = 1U; config.service = 1U;
    config.local_record.capability_generation = 1U;
    config.local_record.link.link_instance_generation = device.config.link_generation;
    config.local_record.link.carrier_mtu = 1500U; config.local_record.link.link_frame_mtu = UCN_ADAPTER_FRAME_BYTES;
    config.local_record.link.processing_frame_mtu = UCN_ADAPTER_FRAME_BYTES;
    config.local_record.link.carrier_max_fragments = 8U; config.local_record.link.nominal_rate_bps = 1000000U;
    config.local_record.link.hardware_priority_count = 4U; config.local_record.link.link_flags = 0x000cU;
    config.local_record.peer.feature_bits = UCN_I_CAPABILITY_REQUIRED_BASE_FEATURES;
    config.local_record.peer.hop_suite_bits = 2U; config.local_record.peer.e2e_suite_bits = 2U;
    config.local_record.peer.max_message_class = UCN_I_MESSAGE_T512;
    config.local_record.peer.max_rx_window = 16U; config.local_record.peer.max_concurrent_transfers = 2U;
    config.requirements.minimum_rx_window = 1U; config.requirements.minimum_concurrent_transfers = 1U;
    REQUIRE(ucn_i_native_capability_init(NULL, &config, now) == UCN_ERR_ARGUMENT);
    REQUIRE(ucn_i_native_capability_init((ucn_i_native_capability_t *)(void *)device.persistence,
        &config, now) == UCN_ERR_ARGUMENT);
    cap.tx_ready = 1U;
    REQUIRE(ucn_i_native_capability_init(&cap, &config, now) == UCN_ERR_STATE && cap.tx_ready == 1U);
    cap.tx_ready = 0U;
    {
        ucn_i_native_capability_config_t invalid = config;
        invalid.max_attempts = 1U;
        REQUIRE(ucn_i_native_capability_init(&cap, &invalid, now) == UCN_ERR_CONFIG && cap.magic == 0U);
        invalid = config; invalid.deadline_us = now;
        REQUIRE(ucn_i_native_capability_init(&cap, &invalid, now) == UCN_ERR_CONFIG && cap.magic == 0U);
        invalid = config; ++invalid.candidate.origin_tx.key_id;
        REQUIRE(ucn_i_native_capability_init(&cap, &invalid, now) == UCN_ERR_SECURITY && cap.magic == 0U);
    }
    { ucn_result_t result = ucn_i_native_capability_init(&cap, &config, now);
      if (result != UCN_OK) fprintf(stderr, "cap init result %ld\n", (long)result);
      REQUIRE(result == UCN_OK); }
    memset(&ref, 0xa5, sizeof(ref)); memset(&value, 0xa5, sizeof(value)); memset(&selected, 0xa5, sizeof(selected));
    REQUIRE(ucn_i_native_capability_selected(&cap, now, &ref, &value, &selected) != UCN_OK);
    REQUIRE(ref.runtime_instance == UINT32_C(0xa5a5a5a5) && value.reference.runtime_instance == UINT32_C(0xa5a5a5a5) &&
        selected.local_generation == UINT32_C(0xa5a5a5a5));
    { uint32_t magic = cap_owner.magic;
      REQUIRE(ucn_i_native_capability_selected(&cap, now, (ucn_i_capability_ref_t *)(void *)&cap_owner,
          &value, &selected) == UCN_ERR_ARGUMENT && cap_owner.magic == magic); }
    REQUIRE(ucn_i_native_capability_selected(&cap, now,
        (ucn_i_capability_ref_t *)(void *)device.persistence, &value, &selected) == UCN_ERR_ARGUMENT);
    REQUIRE(ucn_i_native_capability_selected(&cap, now,
        (ucn_i_capability_ref_t *)(void *)device.identity_rules, &value, &selected) == UCN_ERR_ARGUMENT);
#ifndef UCN_CAPABILITY_RED
    /* Fixture's pre-ACL session must never emit a Capability HELLO. */
    REQUIRE(ucn_i_native_capability_drive_one(&cap, now) == UCN_ERR_ACCESS);
    REQUIRE(device.captured_bytes == 0U && next_c0 == 1U);
    { bool quiet = false;
      REQUIRE(ucn_i_native_capability_stop(&cap, now) == UCN_OK);
      REQUIRE(ucn_i_native_capability_quiescent(&cap, &quiet) == UCN_OK && quiet);
      REQUIRE(ucn_i_native_capability_drive_one(&cap, now) == UCN_ERR_STATE); }
    REQUIRE(ucn_i_capability_owner_destroy(&cap_owner) == UCN_OK);
    memset(&cap, 0, sizeof(cap)); next_c0 = 1U;
    device_sent = authority_sent = 0U; memset(opcodes, 0, sizeof(opcodes));
#ifdef UCN_NATIVE_SMALL_MTU_TEST
    REQUIRE(native_join_fixture_init_with_mtu(&device,true,127U)==UCN_OK);
    REQUIRE(native_join_fixture_init_with_mtu(&authority,false,128U)==UCN_OK);
#else
    REQUIRE(native_join_fixture_init(&device, true) == UCN_OK);
    REQUIRE(native_join_fixture_init(&authority, false) == UCN_OK);
#endif
    device.config.configure_session_policy = capability_policy;
    authority.config.configure_session_policy = capability_policy;
    REQUIRE(ucn_i_native_join_init(&device.join, &device.config, 300U) == UCN_OK);
    REQUIRE(ucn_i_native_join_init(&authority.join, &authority.config, 300U) == UCN_OK);
    for (now = 301U; now < 4000U; ++now) {
        REQUIRE(tick(now, true) == 0);
        if (device.join.active && authority.join.active) break;
    }
    REQUIRE(now < 4000U);
    REQUIRE(ucn_i_native_join_handoff(&device.join, now, &current_device) == UCN_OK);
    REQUIRE(ucn_i_native_join_handoff(&authority.join, now, &current_authority) == UCN_OK);
    REQUIRE(ucn_i_capability_owner_init(&cap_owner, 10U, 42U, 30U, 23U,
        1000000U, 1000000U, &lock) == UCN_OK);
    config.session = current_device.session; config.candidate = current_device.candidate;
    config.local_record.link.link_frame_mtu = UCN_ADAPTER_FRAME_BYTES;
    config.local_record.link.processing_frame_mtu = UCN_ADAPTER_FRAME_BYTES;
#ifdef UCN_NATIVE_SMALL_MTU_TEST
    config.local_record.link.link_frame_mtu=127U; config.local_record.link.processing_frame_mtu=127U;
#endif
    config.deadline_us = now + 1000000U;
    REQUIRE(ucn_i_native_capability_init(&cap, &config, now) == UCN_OK);
    REQUIRE(ucn_i_native_capability_drive_one(&cap, now) == UCN_OK);
    if (capability_first_not_submitted) {
        uint8_t saved[UCN_ADAPTER_FRAME_BYTES]; size_t saved_bytes;
        uint64_t counter_before = next_c0;
        device.driver_mode = 1U;
        REQUIRE(ucn_i_native_capability_drive_one(&cap, now + 1U) == UCN_OK);
        REQUIRE(cap.tx_live && device.captured_bytes == 0U);
        saved_bytes = cap.tx_refresh_bytes; memcpy(saved, cap.tx_refresh, saved_bytes);
        REQUIRE(ucn_i_native_capability_retire_one(&cap, now + 1U) == UCN_OK);
        REQUIRE(cap.tx_ready && !cap.tx_live && next_c0 == counter_before);
        device.driver_mode = 0U;
        REQUIRE(ucn_i_native_capability_drive_one(&cap, now + 1U) == UCN_OK);
        REQUIRE(device.captured_bytes == saved_bytes && memcmp(saved, device.captured, saved_bytes) == 0);
    }
    REQUIRE(ucn_i_native_capability_drive_one(&cap, now + 1U) == UCN_OK);
    REQUIRE(device.captured_bytes > 0U && cap.tx_live);
    {
        ucn_i_native_capability_config_t peer_config = config;
        ucn_i_adapter_rx_view_t rx;
        ucn_rx_meta_t meta = {0}; ucn_link_handle_t link;
        ucn_i_lock_ops_t peer_ops = lock;
        peer_counter = 1U;
        peer_ops.context = &peer_lock;
        REQUIRE(ucn_i_capability_owner_init(&peer_owner, 10U, 42U, 32U, 23U,
            discovery_lease_us, 1000000U, &peer_ops) == UCN_OK);
        peer_config.adapter = &authority.adapter; peer_config.security = &authority.security;
        peer_config.capability_owner = &peer_owner; peer_config.join_parents = &authority.join;
        peer_config.callback_gate = &authority.callback_gate; peer_config.session = current_authority.session;
        peer_config.candidate = current_authority.candidate; peer_config.counter_context = &peer_counter;
        peer_config.device = 0U; peer_config.link_generation = authority.config.link_generation;
        peer_config.local_record.link.link_instance_generation = authority.config.link_generation;
        peer_config.local_record.link.link_frame_mtu = UCN_ADAPTER_FRAME_BYTES;
        peer_config.local_record.link.processing_frame_mtu = UCN_ADAPTER_FRAME_BYTES;
#ifdef UCN_NATIVE_SMALL_MTU_TEST
        peer_config.local_record.link.link_frame_mtu=128U; peer_config.local_record.link.processing_frame_mtu=128U;
#endif
        REQUIRE(ucn_i_native_capability_init(&peer_cap, &peer_config, now + 1U) == UCN_OK);
        REQUIRE(ucn_i_adapter_link_handle(&authority.adapter, 0U, &link) == UCN_OK);
        meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
        meta.timestamp_us = now + 2U; meta.sender_discriminator = authority.config.physical_peer;
        REQUIRE(ucn_i_adapter_rx_publish(&authority.adapter, link, device.captured,
            device.captured_bytes, &meta) == UCN_OK);
        device.captured_bytes = 0U;
        REQUIRE(ucn_i_adapter_rx_claim(&authority.adapter, &rx) == UCN_OK);
        REQUIRE(ucn_i_native_capability_receive_claimed(&peer_cap, &rx, now + 2U) == UCN_OK);
        REQUIRE(ucn_i_adapter_rx_retire(&authority.adapter, &rx.token) == UCN_OK);
        REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, now + 3U) == UCN_OK);
        REQUIRE(peer_cap.tx_opcode == UCN_I_OPCODE_CAPABILITY_QUERY);
        REQUIRE(ucn_i_native_capability_retire_one(&cap, now + 3U) == UCN_OK);
        REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, now + 4U) == UCN_OK);
        REQUIRE(authority.captured_bytes > 0U);
        REQUIRE(ucn_i_adapter_link_handle(&device.adapter, 0U, &link) == UCN_OK);
        meta.timestamp_us = now + 5U; meta.sender_discriminator = device.config.physical_peer;
        REQUIRE(ucn_i_adapter_rx_publish(&device.adapter, link, authority.captured,
            authority.captured_bytes, &meta) == UCN_OK);
        authority.captured_bytes = 0U;
        REQUIRE(ucn_i_adapter_rx_claim(&device.adapter, &rx) == UCN_OK);
        REQUIRE(ucn_i_native_capability_receive_claimed(&cap, &rx, now + 5U) == UCN_OK);
        REQUIRE(ucn_i_adapter_rx_retire(&device.adapter, &rx.token) == UCN_OK);
        REQUIRE(ucn_i_native_capability_drive_one(&cap, now + 6U) == UCN_OK);
        REQUIRE(cap.tx_ready && cap.tx_count == 2U);
        REQUIRE(ucn_i_native_capability_retire_one(&peer_cap, now + 6U) == UCN_OK);
        {
            unsigned fragment_index;
            for (fragment_index = 0U; fragment_index < 2U; ++fragment_index) {
                uint64_t stamp = now + 7U + 3U * fragment_index;
                REQUIRE(ucn_i_native_capability_drive_one(&cap, stamp) == UCN_OK);
                REQUIRE(device.captured_bytes > 0U);
                REQUIRE(ucn_i_adapter_link_handle(&authority.adapter, 0U, &link) == UCN_OK);
                meta.timestamp_us = stamp; meta.sender_discriminator = authority.config.physical_peer;
                REQUIRE(ucn_i_adapter_rx_publish(&authority.adapter, link, device.captured,
                    device.captured_bytes, &meta) == UCN_OK);
                device.captured_bytes = 0U;
                REQUIRE(ucn_i_adapter_rx_claim(&authority.adapter, &rx) == UCN_OK);
                REQUIRE(ucn_i_native_capability_receive_claimed(&peer_cap, &rx, stamp) == UCN_OK);
                REQUIRE(ucn_i_adapter_rx_retire(&authority.adapter, &rx.token) == UCN_OK);
                REQUIRE(ucn_i_native_capability_retire_one(&cap, stamp + 1U) == UCN_OK);
                if (fragment_index == 0U) REQUIRE(!peer_cap.pending_control);
            }
        }
        REQUIRE(peer_cap.pending_control && peer_cap.tx_opcode == UCN_I_OPCODE_CAPABILITY_ADVERTISE);
        REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, now + 13U) == UCN_OK);
        REQUIRE(peer_cap.tx_ready && peer_cap.tx_count == 2U);
        {
            unsigned fragment_index;
            for (fragment_index = 0U; fragment_index < 2U; ++fragment_index) {
                uint64_t stamp = now + 14U + 3U * fragment_index;
                REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, stamp) == UCN_OK);
                REQUIRE(authority.captured_bytes > 0U);
                REQUIRE(ucn_i_adapter_link_handle(&device.adapter, 0U, &link) == UCN_OK);
                meta.timestamp_us = stamp; meta.sender_discriminator = device.config.physical_peer;
                REQUIRE(ucn_i_adapter_rx_publish(&device.adapter, link, authority.captured,
                    authority.captured_bytes, &meta) == UCN_OK);
                authority.captured_bytes = 0U;
                REQUIRE(ucn_i_adapter_rx_claim(&device.adapter, &rx) == UCN_OK);
                REQUIRE(ucn_i_native_capability_receive_claimed(&cap, &rx, stamp) == UCN_OK);
                REQUIRE(ucn_i_adapter_rx_retire(&device.adapter, &rx.token) == UCN_OK);
                REQUIRE(ucn_i_native_capability_retire_one(&peer_cap, stamp + 1U) == UCN_OK);
            }
        }
        REQUIRE(cap.pending_control && cap.tx_opcode == UCN_I_OPCODE_CAPABILITY_SELECT);
        REQUIRE(ucn_i_native_capability_drive_one(&cap, now + 20U) == UCN_OK);
        REQUIRE(ucn_i_native_capability_drive_one(&cap, now + 21U) == UCN_OK);
        REQUIRE(device.captured_bytes > 0U);
        REQUIRE(ucn_i_adapter_link_handle(&authority.adapter, 0U, &link) == UCN_OK);
        meta.timestamp_us = now + 22U; meta.sender_discriminator = authority.config.physical_peer;
        REQUIRE(ucn_i_adapter_rx_publish(&authority.adapter, link, device.captured,
            device.captured_bytes, &meta) == UCN_OK);
        device.captured_bytes = 0U;
        REQUIRE(ucn_i_adapter_rx_claim(&authority.adapter, &rx) == UCN_OK);
        REQUIRE(ucn_i_native_capability_receive_claimed(&peer_cap, &rx, now + 22U) == UCN_OK);
        REQUIRE(ucn_i_adapter_rx_retire(&authority.adapter, &rx.token) == UCN_OK);
        REQUIRE(peer_cap.pending_control && peer_cap.tx_opcode == UCN_I_OPCODE_CAPABILITY_ACK);
        REQUIRE(ucn_i_native_capability_retire_one(&cap, now + 23U) == UCN_OK);
        REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, now + 23U) == UCN_OK);
        {
            unsigned fragment_index;
            for (fragment_index = 0U; fragment_index < 2U; ++fragment_index) {
                uint64_t stamp = now + 24U + 3U * fragment_index;
                REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, stamp) == UCN_OK);
                REQUIRE(authority.captured_bytes > 0U);
                if (capability_drop_ack && fragment_index == 1U) {
                    authority.captured_bytes = 0U;
                    REQUIRE(ucn_i_native_capability_retire_one(&peer_cap, stamp + 1U) == UCN_OK);
                    continue;
                }
                REQUIRE(ucn_i_adapter_link_handle(&device.adapter, 0U, &link) == UCN_OK);
                meta.timestamp_us = stamp; meta.sender_discriminator = device.config.physical_peer;
                REQUIRE(ucn_i_adapter_rx_publish(&device.adapter, link, authority.captured,
                    authority.captured_bytes, &meta) == UCN_OK);
                authority.captured_bytes = 0U;
                REQUIRE(ucn_i_adapter_rx_claim(&device.adapter, &rx) == UCN_OK);
                REQUIRE(ucn_i_native_capability_receive_claimed(&cap, &rx, stamp) == UCN_OK);
                REQUIRE(ucn_i_adapter_rx_retire(&device.adapter, &rx.token) == UCN_OK);
                REQUIRE(ucn_i_native_capability_retire_one(&peer_cap, stamp + 1U) == UCN_OK);
            }
        }
        selected_now = now + 31U;
        if (capability_drop_ack) {
            unsigned retry_index;
            REQUIRE(ucn_i_native_capability_selected(&cap, selected_now, &ref, &value, &selected) != UCN_OK);
            REQUIRE(ucn_i_native_capability_drive_one(&cap, now + 1024U) == UCN_OK);
            REQUIRE(ucn_i_native_capability_drive_one(&cap, now + 1025U) == UCN_OK);
            REQUIRE(ucn_i_adapter_link_handle(&authority.adapter, 0U, &link) == UCN_OK);
            meta.timestamp_us = now + 1026U; meta.sender_discriminator = authority.config.physical_peer;
            REQUIRE(ucn_i_adapter_rx_publish(&authority.adapter, link, device.captured, device.captured_bytes, &meta) == UCN_OK);
            device.captured_bytes = 0U;
            REQUIRE(ucn_i_adapter_rx_claim(&authority.adapter, &rx) == UCN_OK);
            REQUIRE(ucn_i_native_capability_receive_claimed(&peer_cap, &rx, now + 1026U) == UCN_OK);
            REQUIRE(ucn_i_adapter_rx_retire(&authority.adapter, &rx.token) == UCN_OK);
            REQUIRE(ucn_i_native_capability_retire_one(&cap, now + 1027U) == UCN_OK);
            for (retry_index = 0U; retry_index < 2U; ++retry_index) {
                uint64_t stamp = now + 1028U + 3U * retry_index;
                REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, stamp) == UCN_OK);
                REQUIRE(authority.captured_bytes > 0U);
                REQUIRE(ucn_i_adapter_link_handle(&device.adapter, 0U, &link) == UCN_OK);
                meta.timestamp_us = stamp; meta.sender_discriminator = device.config.physical_peer;
                REQUIRE(ucn_i_adapter_rx_publish(&device.adapter, link, authority.captured, authority.captured_bytes, &meta) == UCN_OK);
                authority.captured_bytes = 0U;
                REQUIRE(ucn_i_adapter_rx_claim(&device.adapter, &rx) == UCN_OK);
                REQUIRE(ucn_i_native_capability_receive_claimed(&cap, &rx, stamp) == UCN_OK);
                REQUIRE(ucn_i_adapter_rx_retire(&device.adapter, &rx.token) == UCN_OK);
                REQUIRE(ucn_i_native_capability_retire_one(&peer_cap, stamp + 1U) == UCN_OK);
            }
            selected_now = now + 1036U;
        }
        REQUIRE(ucn_i_native_capability_selected(&cap, selected_now, &ref, &value, &selected) == UCN_OK);
        REQUIRE(value.reference.link_generation == device.config.link_generation);
        REQUIRE(value.record.link.link_instance_generation == authority.config.link_generation);
        REQUIRE(ucn_i_native_capability_selected(&peer_cap, selected_now, &ref, &value, &selected) == UCN_OK);
        REQUIRE(!cap.tx_live && !peer_cap.tx_live && !cap.rx_bitmap && !peer_cap.rx_bitmap);
        capability_ready_now = selected_now;
    }
#endif
    puts("actual JOIN parents accepted; Capability not selected before exchange");
    return 0;
}
static int capability_ready_pair(void)
{
    return capability_ready_pair_with_peer_discovery_lease(1000000U);
}
#ifndef UCN_CAPABILITY_FIXTURE_ONLY
#include "ucn_product_boot.h"

static int product_boot_recovery(void)
{
    static ucn_persistence_storage_t restarted;
    static ucn_i_native_join_t join;
    ucn_i_native_join_config_t cfg;
    ucn_persistence_step_result_t step;
    ucn_persistence_owner_t *owner = NULL;
    ucn_link_handle_t link;
    const uint8_t byte = 0x60U;
    ucn_rx_meta_t meta = {0};
    uint64_t now;
    REQUIRE(native_join_fixture_init_initial(&device, true, 160U) == UCN_OK);
    REQUIRE(ucn_i_adapter_set_rx_enabled(&device.adapter, false) == UCN_OK);
    REQUIRE(ucn_i_adapter_link_handle(&device.adapter, device.config.link_index, &link) == UCN_OK);
    meta.struct_size = sizeof(meta);
    meta.api_version = UCN_API_VERSION;
    meta.timestamp_us = 300U;
    meta.sender_discriminator = 77U;
    REQUIRE(ucn_persistence_init_in_place(&restarted, sizeof(restarted),
        &device.persistence_config, &owner) == UCN_OK);
    cfg = device.config;
    cfg.persistence = owner;
    REQUIRE(ucn_product_boot_join(&join, &cfg, device.entries[0].domain.domain_id, 300U) == UCN_ERR_STATE);
    REQUIRE(ucn_i_adapter_rx_publish(&device.adapter, link, &byte, 1U, &meta) == UCN_ERR_STATE);
    REQUIRE(join.magic == 0U && device.submit_calls == 0U);
    REQUIRE(ucn_i_persistence_start_recovery(owner) == UCN_OK);
    REQUIRE(ucn_i_persistence_step(owner, 300U, 1U, &step) == UCN_OK && !step.owner_ready);
    REQUIRE(ucn_product_boot_join(&join, &cfg, device.entries[0].domain.domain_id, 300U) == UCN_ERR_STATE);
    for (now = 301U; now < 370U; ++now) {
        REQUIRE(ucn_i_persistence_step(owner, now, 1U, &step) == UCN_OK);
        if (step.owner_ready) break;
    }
    REQUIRE(now < 370U);
    cfg.authority_binding.slot_generation++;
    REQUIRE(ucn_product_boot_join(&join, &cfg, device.entries[0].domain.domain_id, now) != UCN_OK);
    REQUIRE(join.magic == 0U && device.submit_calls == 0U);
    cfg.authority_binding = device.config.authority_binding;
    REQUIRE(ucn_product_boot_join(&join, &cfg, device.entries[0].domain.domain_id, now) == UCN_OK);
    REQUIRE(ucn_i_adapter_rx_publish(&device.adapter, link, &byte, 1U, &meta) == UCN_OK);
    REQUIRE(ucn_i_native_join_session_current(&join, now, &current_device) != UCN_OK);
    return 0;
}

static int product_boot_witness(void)
{
    static ucn_persistence_storage_t restarted;
    static ucn_i_native_join_t join;
    ucn_i_native_join_config_t cfg;
    ucn_persistence_step_result_t step;
    ucn_persistence_owner_t *owner = NULL;
    ucn_result_t recovery = UCN_OK;
    ucn_persistence_domain_view_t failed;
    uint64_t now;
    REQUIRE(native_join_fixture_init_initial(&device, true, 160U) == UCN_OK);
    REQUIRE(ucn_i_adapter_set_rx_enabled(&device.adapter, false) == UCN_OK);
    device.fake.domains[0].witness_generation++;
    REQUIRE(ucn_persistence_init_in_place(&restarted, sizeof(restarted),
        &device.persistence_config, &owner) == UCN_OK);
    REQUIRE(ucn_i_persistence_start_recovery(owner) == UCN_OK);
    for (now = 300U; now < 370U; ++now) {
        recovery = ucn_i_persistence_step(owner, now, 1U, &step);
        if (recovery != UCN_OK) break;
    }
    REQUIRE(now < 370U && recovery == UCN_ERR_MALFORMED);
    REQUIRE(ucn_i_persistence_domain_get(owner, device.entries[0].domain, &failed) == UCN_OK);
    REQUIRE(failed.state == UCN_PERSIST_DOMAIN_FAULTED);
    cfg = device.config;
    cfg.persistence = owner;
    REQUIRE(ucn_product_boot_join(&join, &cfg, device.entries[0].domain.domain_id, now) == UCN_ERR_STATE);
    REQUIRE(join.magic == 0U && device.submit_calls == 0U);
    return 0;
}

static ucn_i_native_reauth_t reauth_device, reauth_authority;
static native_reauth_fixture_t reauth_device_product, reauth_authority_product;
static ucn_i_native_capability_t successor_cap, successor_peer;
static ucn_i_security_acl_rule_t successor_device_rules[64], successor_authority_rules[64];
static uint64_t successor_device_counter = 1U, successor_authority_counter = 1U;
static ucn_result_t successor_policy(void *ctx, const ucn_i_security_candidate_t *candidate,
    const ucn_i_security_acl_rule_t **out, uint16_t *count)
{
    native_reauth_fixture_t *f = ctx;
#ifdef UCN_MIXED_NATIVE_FIXTURE
    /* Policy storage is borrowed until the exact old Session retires. */
    static ucn_i_security_acl_rule_t fresh_rules[64];
    if (mixed_fresh && candidate->session_generation == 3U)
        return fill_capability_policy(fresh_rules, candidate, out, count);
#endif
    return fill_capability_policy(f->prior == &device ? successor_device_rules : successor_authority_rules,
        candidate, out, count);
}

static int start_join_peer(native_join_fixture_t *node, bool is_device, uint16_t mtu, bool initial)
{
    REQUIRE((initial ? native_join_fixture_init_initial(node, is_device, mtu) :
        native_join_fixture_init_with_mtu(node, is_device, mtu)) == UCN_OK);
    node->config.configure_session_policy = capability_policy;
    REQUIRE(ucn_i_adapter_set_rx_enabled(&node->adapter, false) == UCN_OK);
    REQUIRE(ucn_product_boot_join(&node->join, &node->config, node->entries[0].domain.domain_id, 300U) == UCN_OK);
    return 0;
}

static int start_capability(bool is_device, uint16_t mtu, uint64_t now)
{
    native_join_fixture_t *node = is_device ? &device : &authority;
    ucn_i_native_join_current_t *joined = is_device ? &current_device : &current_authority;
    ucn_i_native_capability_config_t cfg = {0};
    ucn_i_lock_ops_t lock = {0};
    REQUIRE(ucn_i_native_join_handoff(&node->join, now, joined) == UCN_OK);
    lock.struct_size = sizeof(lock); lock.api_version = UCN_I_LOCK_OPS_VERSION;
    lock.context = is_device ? &cap_lock : &peer_lock;
    lock.enter = cap_lock_enter; lock.leave = cap_lock_leave;
    cfg.capability_owner = is_device ? &cap_owner : &peer_owner;
    REQUIRE(ucn_i_capability_owner_init(cfg.capability_owner, 10U, 42U,
        is_device ? 30U : 32U, 23U, 1000000U, 1000000U, &lock) == UCN_OK);
    cfg.adapter = &node->adapter; cfg.security = &node->security;
    cfg.join_parents = &node->join; cfg.callback_gate = &node->callback_gate;
    cfg.session = joined->session; cfg.candidate = joined->candidate;
    cfg.reserve_c0 = reserve_c0; cfg.counter_context = is_device ? &next_c0 : &peer_counter;
    cfg.deadline_us = now + 1000000U; cfg.retry_interval_us = 1000U;
    cfg.physical_peer = node->config.physical_peer; cfg.link_generation = node->config.link_generation;
    cfg.owner_instance = 31U; cfg.max_attempts = 100U; cfg.device = is_device ? 1U : 0U; cfg.service = 1U;
    cfg.local_record.capability_generation = 1U; cfg.local_record.link.link_instance_generation = cfg.link_generation;
    cfg.local_record.link.carrier_mtu = 1500U; cfg.local_record.link.link_frame_mtu = mtu;
    cfg.local_record.link.processing_frame_mtu = mtu;
    cfg.local_record.link.carrier_max_fragments = 8U; cfg.local_record.link.nominal_rate_bps = 1000000U;
    cfg.local_record.link.hardware_priority_count = 4U; cfg.local_record.link.link_flags = 0x000cU;
    cfg.local_record.peer.feature_bits = UCN_I_CAPABILITY_REQUIRED_BASE_FEATURES;
    cfg.local_record.peer.hop_suite_bits = 2U; cfg.local_record.peer.e2e_suite_bits = 2U;
    cfg.local_record.peer.max_message_class = UCN_I_MESSAGE_T512;
#ifdef UCN_MIXED_NATIVE_FIXTURE
    if (mixed_msg_small) cfg.local_record.peer.max_message_class = UCN_I_MESSAGE_T32;
#endif
    cfg.local_record.peer.max_rx_window = 16U; cfg.local_record.peer.max_concurrent_transfers = 2U;
    cfg.requirements.minimum_rx_window = 1U; cfg.requirements.minimum_concurrent_transfers = 1U;
    REQUIRE(ucn_i_native_capability_init(is_device ? &cap : &peer_cap, &cfg, now) == UCN_OK);
    return 0;
}

static int start_pair(uint16_t device_mtu, uint16_t authority_mtu, uint64_t *started)
{
    uint64_t now;
    REQUIRE(start_join_peer(&device, true, device_mtu, false) == 0);
    REQUIRE(start_join_peer(&authority, false, authority_mtu, false) == 0);
    for (now = 301U; now < 4000U; ++now) {
        REQUIRE(tick(now, true) == 0);
        if (device.join.active && authority.join.active) break;
    }
    REQUIRE(now < 4000U);
    REQUIRE(start_capability(true, device_mtu, now) == 0);
    REQUIRE(start_capability(false, authority_mtu, now) == 0);
    *started = now;
    return 0;
}

static void print_hex(const uint8_t *bytes, size_t length)
{
    size_t i;
    if (!length) putchar('-');
    for (i = 0U; i < length; ++i) printf("%02x", (unsigned)bytes[i]);
}

static int print_wire(const uint8_t *frame, size_t size)
{
    uint8_t carrier[UCN_PRODUCT_UART_CARRIER_MAX];
    size_t length = size ? ucn_product_uart_encode(frame, size, carrier, sizeof(carrier)) : 0U;
    REQUIRE(!size || length);
    print_hex(carrier, length);
    return 0;
}

static int join_records(const native_join_fixture_t *node, uint64_t generation)
{
    ucn_persistence_domain_view_t view;
    unsigned i;
    /* entries[0] is the preconfigured Authority Binding, not this JOIN. */
    for (i = 1U; i < 3U; ++i) {
        REQUIRE(ucn_i_persistence_domain_get(node->persistence, node->entries[i].domain, &view) == UCN_OK);
        REQUIRE(view.record_generation == generation && !view.pending);
        REQUIRE(node->fake.domains[i].key.domain_id == view.domain.domain_id &&
            node->fake.domains[i].key.domain_kind == view.domain.domain_kind &&
            node->fake.domains[i].witness_generation == generation);
    }
    return 0;
}

/* Test product's application payload, using the live JOIN Session and the
 * production C1 Security, Replay and Adapter paths. No Native Root is implied. */
static int mixed_business_send(native_join_fixture_t *node, ucn_i_native_capability_t *leaf)
{
    const uint8_t sample[4] = { 'c', '-', '>', 'r' };
    ucn_i_security_c1_origin_material_t material = {0};
    ucn_i_security_access_request_t access = {0};
    ucn_i_security_tx_handle_t tx;
    ucn_driver_token_t token;
    ucn_i_adapter_tx_view_t tx_view;
    uint8_t packet[UCN_ADAPTER_FRAME_BYTES];
    size_t bytes;
    access.session = leaf->config.session;
    access.service_id = leaf->config.service;
    access.direction = UCN_I_SECURITY_ACCESS_OUTBOUND;
    memcpy(access.context_fingerprint, leaf->config.candidate.origin_fingerprint, 16U);
    REQUIRE(ucn_i_security_tx_reserve(&node->security, &access, &leaf->facts, &tx) == UCN_OK);
    material.session = access.session; material.facts = leaf->facts;
    material.payload_bytes = sizeof(sample); material.source_address = leaf->facts.local.address;
    material.destination_address = leaf->facts.peer.address; material.service_id = access.service_id;
    material.origin_sequence = tx.origin_sequence; material.direction = access.direction;
    material.common_header[0] = 0x61U; material.common_header[1] = 0x40U; material.common_header[2] = 0x41U;
    REQUIRE(ucn_i_security_c1_protect(&node->security, tx, &material, sample, &leaf->packet_work,
        packet, sizeof(packet), &bytes) == UCN_OK);
    REQUIRE(bytes == 49U);
    REQUIRE(ucn_i_adapter_tx_reserve(&node->adapter, 0U, leaf->config.link_generation, 0U, &token) == UCN_OK);
    REQUIRE(ucn_i_adapter_tx_submit_ref(&node->adapter, &token, packet, bytes, &tx_view) == UCN_OK);
    REQUIRE(tx_view.state == UCN_I_ADAPTER_TX_COMPLETED && tx_view.terminal_result == UCN_OK);
    REQUIRE(ucn_i_adapter_tx_retire(&node->adapter, &token) == UCN_OK);
    return 0;
}

static ucn_result_t mixed_business_receive(native_join_fixture_t *node, ucn_i_native_capability_t *leaf,
    const ucn_i_adapter_rx_view_t *rx, uint8_t plain[4], size_t *plain_bytes)
{
    ucn_i_security_access_request_t access = {0};
    ucn_i_security_replay_handle_t replay;
    ucn_result_t r;
    if (rx->link_instance_generation != leaf->config.link_generation ||
        rx->meta.sender_discriminator != leaf->config.physical_peer) return UCN_ERR_SECURITY;
    access.session = leaf->config.session; access.service_id = leaf->config.service;
    access.direction = UCN_I_SECURITY_ACCESS_INBOUND;
    memcpy(access.context_fingerprint, leaf->config.candidate.origin_fingerprint, 16U);
    r = ucn_i_security_c1_open(&node->security, access.session, &leaf->facts, &access, rx->frame,
        rx->frame_bytes, &leaf->packet_work, plain, 4U, plain_bytes, &replay);
    if (r == UCN_OK) r = ucn_i_security_replay_commit(&node->security, &replay, &leaf->facts);
    if (r != UCN_OK) *plain_bytes = 0U;
    return r;
}

/* Continue the actual JOIN; never import a peer Session Record. */
static int mixed_reauth_start(native_join_fixture_t *node, ucn_i_native_reauth_t *root,
    native_reauth_fixture_t *product, bool initiator, uint64_t transaction, uint64_t now,
    uint32_t link_generation)
{
    native_reauth_fixture_configure(product, node, root, initiator,
        (initiator ? 0x1234U : 0x5678U) + transaction, initiator ? transaction : 0U);
    product->config.configure_session_policy = successor_policy;
    product->config.link_generation = link_generation;
#ifdef UCN_MIXED_NATIVE_FIXTURE
    if (mixed_fresh && transaction == 101U) product->config.session_lifetime_us = 110000U;
#endif
    REQUIRE(ucn_i_native_reauth_init(root, &product->config, now) == UCN_OK);
    return 0;
}

static int mixed_reauth_media(native_join_fixture_t *node, ucn_i_native_reauth_t *root, uint64_t now)
{
    ucn_persistence_step_result_t step;
    ucn_i_native_join_current_t unpublished;
    if (!root->work) return 0;
    REQUIRE(ucn_i_native_reauth_session_current(root, now, &unpublished) == UCN_ERR_STATE);
    REQUIRE(ucn_i_persistence_step(node->persistence, now, 1U, &step) == UCN_OK);
    REQUIRE(ucn_i_native_reauth_finish_durability(root, now) == UCN_OK);
    return 0;
}

static bool mixed_reauth_frame(const uint8_t *raw, size_t size)
{
    return size >= 29U && !raw[27] && (raw[28] == 16U || raw[28] == 17U ||
        raw[28] == 18U || raw[28] == 20U);
}

/* Simulate restarting only the Session Foundation/continuation. The already
 * live Binding/Authority Owners are intentionally not restored from disk. */
static int mixed_reauth_reload(native_join_fixture_t *node, uint64_t now)
{
    unsigned i;
    ucn_persistence_domain_view_t view;
    uint64_t expected = node->fake.domains[2].witness_generation;
    for (i = 0U; i < 3U; ++i) {
        REQUIRE(ucn_i_persistence_domain_get(node->persistence, node->entries[i].domain, &view) == UCN_OK);
        REQUIRE(view.state == UCN_PERSIST_DOMAIN_READY && !view.pending);
    }
    memset(&node->storage, 0, sizeof(node->storage));
    REQUIRE(ucn_persistence_init_in_place(&node->storage, sizeof(node->storage),
        &node->persistence_config, &node->persistence) == UCN_OK);
    REQUIRE(ucn_i_persistence_start_recovery(node->persistence) == UCN_OK);
    for (i = 0U; i < 128U; ++i) {
        ucn_persistence_step_result_t step;
        REQUIRE(ucn_i_persistence_step(node->persistence, now, 1U, &step) == UCN_OK);
        if (step.owner_ready) break;
    }
    REQUIRE(i < 128U);
    REQUIRE(ucn_i_persistence_domain_get(node->persistence, node->entries[2].domain, &view) == UCN_OK);
    REQUIRE(view.state == UCN_PERSIST_DOMAIN_READY && !view.pending && view.record_generation == expected);
    return 0;
}

static int mixed_parse_step(char *line, uint64_t *now, uint8_t *frame, size_t capacity, size_t *size)
{
    static const char hex[] = "0123456789abcdef";
    char *cursor;
    *size = 0U;
    *now = (uint64_t)strtoull(line, &cursor, 10);
    REQUIRE(cursor != line && (*cursor == '\n' || *cursor == ' '));
    if (*cursor == ' ') {
        ucn_product_uart_rx_t rx = {0};
        ucn_uart_receive_t event = UCN_UART_MORE;
        ++cursor;
        REQUIRE(cursor[0] == 'c' && cursor[1] == '0');
        while (*cursor && *cursor != '\n') {
            const char *high = strchr(hex, cursor[0]);
            const char *low = cursor[1] ? strchr(hex, cursor[1]) : NULL;
            REQUIRE(high && low && event == UCN_UART_MORE);
            event = ucn_product_uart_rx_push(&rx, (uint8_t)((high - hex) * 16 + (low - hex)));
            cursor += 2;
        }
        REQUIRE(*cursor == '\n' && event == UCN_UART_FRAME && rx.frame_size <= capacity);
        memcpy(frame, rx.body, rx.frame_size);
        *size = rx.frame_size;
    }
    return 0;
}

#ifdef UCN_MIXED_NATIVE_FIXTURE
#include "mixed_native_peer.h"
#endif

/* Host virtual cable. Only the historical "mixed" leg seeds a Session
 * Record; both "mixed-join" and "mixed-native" start with a real JOIN. */
static int mixed_capability(bool c_device, uint16_t device_mtu, uint16_t authority_mtu, bool stall_owner,
    bool real_join, bool native)
{
    native_join_fixture_t *node = c_device ? &device : &authority;
    ucn_i_native_capability_t *leaf = c_device ? &cap : &peer_cap;
    ucn_i_native_reauth_t *reauth = c_device ? &reauth_device : &reauth_authority;
    native_reauth_fixture_t *reauth_product = c_device ? &reauth_device_product : &reauth_authority_product;
    ucn_i_native_join_current_t *joined = c_device ? &current_device : &current_authority;
    ucn_i_native_capability_config_t successor_config;
    const ucn_i_security_candidate_t *seed = c_device ? &current_authority.candidate : &current_device.candidate;
    uint8_t frame[UCN_ADAPTER_FRAME_BYTES], record[UCN_I_SECURITY_RECORD_BYTES];
    char line[32U + 2U * UCN_PRODUCT_UART_CARRIER_MAX];
    uint64_t now = 300U;
    uint64_t owner_blocked_at = 0U;
    bool in_join = real_join, business = false, business_sent = false;
    bool saw_pending_session = false;
    bool in_reauth = false, successor = false, capability_turn = false;
    bool reloaded = false;
    uint64_t reauth_transaction = 101U;
    uint16_t mtu = c_device ? device_mtu : authority_mtu;
    ucn_link_handle_t link;
    if (real_join) {
        REQUIRE(start_join_peer(node, c_device, mtu, true) == 0);
        REQUIRE(join_records(node, 0U) == 0);
    }
    else REQUIRE(start_pair(device_mtu, authority_mtu, &now) == 0);
    REQUIRE(ucn_i_adapter_link_handle(&node->adapter, 0U, &link) == UCN_OK);
    if (real_join) printf("JOIN %" PRIu64 "\n", now);
    else {
        REQUIRE(ucn_i_security_record_encode(42U, seed, record) == UCN_OK);
        printf("SESSION %" PRIu64 " ", now); print_hex(record, sizeof(record)); puts("");
    }
    fflush(stdout);
    while (fgets(line, (int)sizeof(line), stdin)) {
        char *cursor;
        size_t size = 0U;
        size_t plain_bytes = 0U;
        uint8_t plain[4];
        ucn_result_t rx_result = UCN_OK, tx_result;
        ucn_i_capability_ref_t ref;
        ucn_i_cached_capability_t cached;
        ucn_i_profile_select_t selected;
        if (native && !in_join && line[0] == 'H') {
#ifdef UCN_MIXED_NATIVE_FIXTURE
            REQUIRE(!in_reauth && !business && line[1] == ' ');
            now = (uint64_t)strtoull(line + 2U, &cursor, 10);
            REQUIRE(cursor != line + 2U && *cursor == '\n');
            return mixed_native_peer(c_device, node, joined, leaf, now, link);
#else
            return 1;
#endif
        }
        if (in_reauth && (line[0] == 'S' || line[0] == 'N')) {
            REQUIRE(!business && !successor && line[1] == ' ');
            now = (uint64_t)strtoull(line + 2U, &cursor, 10);
            REQUIRE(cursor != line + 2U && *cursor == '\n');
            if (line[0] == 'S') {
                bool quiet = false;
                REQUIRE(!reloaded && !reauth->work);
                REQUIRE(ucn_i_native_reauth_stop(reauth, now) == UCN_OK);
                REQUIRE(ucn_i_native_reauth_retire_one(reauth, now) == UCN_OK);
                REQUIRE(ucn_i_native_reauth_quiescent(reauth, &quiet) == UCN_OK && quiet);
                REQUIRE(ucn_i_adapter_obligations_drained(&node->adapter, &quiet) == UCN_OK && quiet);
                if (reauth->session.session_generation)
                    REQUIRE(ucn_i_security_retire_fenced(&node->security, reauth->session) == UCN_OK);
                REQUIRE(mixed_reauth_reload(node, now) == 0);
                reloaded = true;
                puts("RELOADED");
            } else {
                REQUIRE(reloaded && reauth->stopped && reauth_transaction < 103U);
                memset(reauth, 0, sizeof(*reauth));
                REQUIRE(mixed_reauth_start(node, reauth, reauth_product, c_device, ++reauth_transaction, now, 0U) == 0);
                reloaded = false;
                puts("REAUTH");
            }
            fflush(stdout);
            continue;
        }
        if (real_join && !native && !in_join && line[0] == 'R') {
            bool quiet = false;
            REQUIRE(business && !in_reauth && line[1] == ' ');
            now = (uint64_t)strtoull(line + 2U, &cursor, 10);
            REQUIRE(cursor != line + 2U && *cursor == '\n');
            REQUIRE(ucn_i_native_capability_selected(leaf, now, &ref, &cached, &selected) == UCN_OK);
            successor_config = leaf->config;
            successor_config.has_predecessor = 1U;
            successor_config.predecessor = ref;
            successor_config.counter_context = c_device ? &successor_device_counter : &successor_authority_counter;
            REQUIRE(ucn_i_native_capability_stop(leaf, now) == UCN_OK);
            REQUIRE(ucn_i_native_capability_quiescent(leaf, &quiet) == UCN_OK && quiet);
            REQUIRE(ucn_i_security_fence(&node->security, joined->session) == UCN_OK);
            REQUIRE(ucn_i_security_retire_fenced(&node->security, joined->session) == UCN_OK);
            REQUIRE(mixed_reauth_start(node, reauth, reauth_product, c_device, reauth_transaction, now, 0U) == 0);
            in_reauth = true;
            business = false; business_sent = false;
            puts("REAUTH"); fflush(stdout);
            continue;
        }
        if (in_join && line[0] == 'C') {
            REQUIRE(line[1] == ' ' && saw_pending_session && node->join.active && !node->join.work_kind);
            now = (uint64_t)strtoull(line + 2U, &cursor, 10);
            REQUIRE(cursor != line + 2U && *cursor == '\n');
            REQUIRE(join_records(node, 1U) == 0);
            REQUIRE(start_capability(c_device, mtu, now) == 0);
            in_join = false;
            puts("HANDOFF"); fflush(stdout);
            continue;
        }
        if (real_join && !native && !in_join && !business && line[0] == 'B') {
            REQUIRE(line[1] == ' ');
            now = (uint64_t)strtoull(line + 2U, &cursor, 10);
            REQUIRE(cursor != line + 2U && *cursor == '\n');
            REQUIRE(ucn_i_native_capability_selected(leaf, now, &ref, &cached, &selected) == UCN_OK);
            business = true;
            puts("BUSINESS"); fflush(stdout);
            continue;
        }
        REQUIRE(mixed_parse_step(line, &now, frame, sizeof(frame), &size) == 0);
        if (in_reauth && !business) {
            REQUIRE(ucn_i_native_reauth_retire_one(reauth, now) == UCN_OK);
            REQUIRE(mixed_reauth_media(node, reauth, now) == 0);
            if (!successor && !reauth->tx_live && ucn_i_native_reauth_session_current(reauth, now, joined) == UCN_OK) {
                successor_config.session = joined->session;
                successor_config.candidate = joined->candidate;
                successor_config.deadline_us = now + 500000U;
                leaf = &successor_cap;
                REQUIRE(ucn_i_native_capability_init(leaf, &successor_config, now) == UCN_OK);
                successor = true;
            }
            if (successor) REQUIRE(ucn_i_native_capability_retire_one(leaf, now) == UCN_OK);
        } else if (business) {
            REQUIRE(ucn_i_native_capability_selected(leaf, now, &ref, &cached, &selected) == UCN_OK);
        } else if (in_join) {
            REQUIRE(ucn_i_native_join_retire_one(&node->join, now) == UCN_OK);
            if (node->join.work_kind == 2U) {
                ucn_i_security_session_view_t view;
                REQUIRE(!node->join.active);
                REQUIRE(ucn_i_security_session_get(&node->security, node->join.session, &view) == UCN_OK);
                REQUIRE(view.phase == UCN_I_SECURITY_SESSION_AWAITING_DURABILITY);
                saw_pending_session = true;
            }
            REQUIRE(media(node, now, true) == 0);
        } else REQUIRE(ucn_i_native_capability_retire_one(leaf, now) == UCN_OK);
        if (size) {
            ucn_rx_meta_t meta = {0}; ucn_i_adapter_rx_view_t rx;
            if (stall_owner && size >= 29U && frame[27] == 1U && frame[28] == 3U) {
                if (owner_blocked_at) size = 0U; /* No duplicate may rescue the C Owner. */
                else { owner_blocked_at = now; cap_lock.held = 1U; }
            }
            meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
            meta.timestamp_us = now; meta.sender_discriminator = node->config.physical_peer;
            if (size) {
                REQUIRE(ucn_i_adapter_rx_publish(&node->adapter, link, frame, size, &meta) == UCN_OK);
                REQUIRE(ucn_i_adapter_rx_claim(&node->adapter, &rx) == UCN_OK);
                if (business) rx_result = mixed_business_receive(node, leaf, &rx, plain, &plain_bytes);
                else if (in_join) rx_result = ucn_i_native_join_receive_claimed(&node->join, &rx, now);
                else if (in_reauth && (mixed_reauth_frame(frame, size) || !successor))
                    rx_result = ucn_i_native_reauth_receive_claimed(reauth, &rx, now);
                else {
                    rx_result = ucn_i_native_capability_receive_claimed(leaf, &rx, now);
                    if (in_reauth && rx_result == UCN_OK) reauth->peer_observed = 1U;
                }
                REQUIRE(ucn_i_adapter_rx_retire(&node->adapter, &rx.token) == UCN_OK);
            }
        }
        if (business) {
            if (!business_sent) {
                REQUIRE(mixed_business_send(node, leaf) == 0);
                business_sent = true;
            }
            printf("BIZ %ld ", (long)rx_result); print_hex(plain, plain_bytes);
            putchar(' '); REQUIRE(print_wire(node->captured, node->captured_bytes) == 0); puts(""); fflush(stdout);
            node->captured_bytes = 0U;
            continue;
        }
        if (in_join) {
            tx_result = ucn_i_native_join_drive_one(&node->join, now);
            printf("JOINSTEP %ld %ld %u %u ", (long)rx_result, (long)tx_result,
                (unsigned)node->join.phase, node->join.active && !node->join.tx_live ? 1U : 0U);
            REQUIRE(print_wire(node->captured, node->captured_bytes) == 0); puts(""); fflush(stdout);
            node->captured_bytes = 0U;
            continue;
        }
        if (owner_blocked_at && now - owner_blocked_at >= 1200U) cap_lock.held = 0U;
        if (in_reauth && (!successor || !capability_turn)) {
            tx_result = successor && leaf->tx_live ? UCN_OK : ucn_i_native_reauth_drive_one(reauth, now);
        } else tx_result = in_reauth && reauth->tx_live ? UCN_OK : ucn_i_native_capability_drive_one(leaf, now);
        if (in_reauth) {
            ucn_persistence_domain_view_t view;
            REQUIRE(ucn_i_persistence_domain_get(node->persistence, node->entries[2].domain, &view) == UCN_OK);
            printf("AUTH %" PRIu64 " %" PRIu64 " %u ", view.record_generation,
                node->fake.domains[2].witness_generation, successor ? joined->candidate.session_generation : 0U);
            capability_turn = !capability_turn;
        }
        printf("STEP %ld %ld ", (long)rx_result, (long)tx_result);
        if ((!in_reauth || successor) && ucn_i_native_capability_selected(leaf, now, &ref, &cached, &selected) == UCN_OK) {
            if (in_reauth) {
                ucn_i_cached_capability_t predecessor;
                REQUIRE(ref.session_generation == joined->candidate.session_generation);
                REQUIRE(ucn_i_capability_get(leaf->config.capability_owner, &successor_config.predecessor,
                    now, &predecessor) != UCN_OK);
            }
            if (stall_owner) REQUIRE(owner_blocked_at && now - owner_blocked_at >= 1200U &&
                cached.capability_deadline_us == owner_blocked_at + cap_owner.capability_lease_us);
            REQUIRE(ucn_i_profile_select_encode(&selected, record) == UCN_OK);
            print_hex(record, UCN_I_PROFILE_SELECT_BYTES);
        } else putchar('-');
        putchar(' '); REQUIRE(print_wire(node->captured, node->captured_bytes) == 0); puts(""); fflush(stdout);
        node->captured_bytes = 0U;
    }
    return ferror(stdin) ? 1 : 0;
}

static int rejected_advertise_preserves_select(uint64_t now)
{
    static ucn_i_security_packet_workspace_t work;
    ucn_i_security_c0_protect_request_t request = {0};
    ucn_i_capability_record_t changed = cap.config.local_record;
    ucn_i_callback_claim_t claim = {0};
    ucn_i_adapter_rx_view_t rx;
    ucn_link_handle_t link;
    ucn_rx_meta_t meta = {0};
    uint8_t frame[UCN_ADAPTER_FRAME_BYTES], body[UCN_I_CAPABILITY_RECORD_BYTES];
    size_t frame_bytes;
    REQUIRE(peer_cap.phase == 2U && peer_cap.rx_highest_end && !peer_cap.rx_bitmap);
    ++changed.capability_generation; /* Valid canonical record, different HELLO digest. */
    REQUIRE(ucn_i_capability_record_encode(&changed, body) == UCN_OK);
    request.session = cap.config.session; request.facts = cap.facts;
    request.facts.now_us = now;
    claim.owner_instance = cap.config.owner_instance; claim.operation_id = UINT32_MAX;
    claim.operation_generation = 1U; claim.operation_kind = 1U;
    REQUIRE(ucn_i_callback_gate_enter(&device.callback_gate, &claim) == UCN_OK);
    REQUIRE(reserve_c0(&next_c0, &device.security, request.session, &request.transaction_id) == UCN_OK);
    REQUIRE(ucn_i_callback_gate_leave(&device.callback_gate, &claim) == UCN_OK);
    request.protocol_opcode = UCN_I_OPCODE_CAPABILITY_ADVERTISE;
    memcpy(request.context_fingerprint, cap.config.candidate.origin_fingerprint, 16U);
    request.traffic_class = UCN_TRAFFIC_Q2; request.delivery_guarantee = UCN_DELIVERY_BEST_EFFORT;
    request.interaction_role = UCN_INTERACTION_ONE_WAY; request.payload_kind = UCN_I_PAYLOAD_CONTROL;
    request.hop_limit = 1U; request.direction = UCN_I_SECURITY_ACCESS_OUTBOUND;
    REQUIRE(ucn_i_security_c0_protect(&device.security, &request,
        body, sizeof(body), &work, frame, sizeof(frame), &frame_bytes) == UCN_OK);
    REQUIRE(ucn_i_adapter_link_handle(&authority.adapter, 0U, &link) == UCN_OK);
    meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
    meta.sender_discriminator = authority.config.physical_peer; meta.timestamp_us = now;
    REQUIRE(ucn_i_adapter_rx_publish(&authority.adapter, link, frame, frame_bytes, &meta) == UCN_OK);
    REQUIRE(ucn_i_adapter_rx_claim(&authority.adapter, &rx) == UCN_OK);
    REQUIRE(ucn_i_native_capability_receive_claimed(&peer_cap, &rx, now) == UCN_ERR_SECURITY);
    REQUIRE(ucn_i_adapter_rx_retire(&authority.adapter, &rx.token) == UCN_OK);
    REQUIRE(peer_cap.remote_record.capability_generation == cap.config.local_record.capability_generation);
    REQUIRE(memcmp(peer_cap.remote_digest, cap.local_digest, sizeof(cap.local_digest)) == 0);
    return 0;
}

enum pair_check {
    PAIR_LOSS, PAIR_REJECTED, PAIR_OWNER_RETRY, PAIR_OWNER_DEADLINE, PAIR_OWNER_STOP, PAIR_OWNER_FENCE
};

static int capability_pair(uint16_t lost_opcode, unsigned lost_occurrence, enum pair_check check)
{
    uint64_t now; unsigned step, matching = 0U, transient_rejections = 0U; bool dropped = false;
    uint64_t owner_blocked_at = 0U;
    ucn_i_capability_ref_t ref; ucn_i_cached_capability_t cache; ucn_i_profile_select_t selected;
    REQUIRE(start_pair(check == PAIR_REJECTED ? 160U : 127U,
        check == PAIR_REJECTED ? 160U : 128U, &now) == 0);
    for (step = 1U; step < 1000U; ++step) {
        native_join_fixture_t *nodes[2] = { &device, &authority };
        ucn_i_native_capability_t *leaves[2] = { &cap, &peer_cap };
        uint64_t stamp = now + (uint64_t)step * 100U; unsigned side;
        if (owner_blocked_at && stamp == owner_blocked_at + 1200U) peer_lock.held = 0U;
        for (side = 0U; side < 2U; ++side) {
            ucn_result_t r = ucn_i_native_capability_retire_one(leaves[side], stamp);
            REQUIRE(r == UCN_OK);
            r = ucn_i_native_capability_drive_one(leaves[side], stamp);
            if (r != UCN_OK) {
                ucn_i_c0_frame_t dbg;
                ucn_result_t dr = ucn_i_c0_decode(leaves[side]->tx_frame[leaves[side]->tx_index], leaves[side]->tx_bytes[leaves[side]->tx_index], 2U, UCN_I_CONTROL_H1, &dbg);
                fprintf(stderr, "loss drive side=%u phase=%u op=%u r=%ld frame=%zu refresh=%zu body=%zu mtu=%u live=%u decode=%ld wireop=%u origin=%u payload=%zu\n", side, leaves[side]->phase, leaves[side]->tx_opcode, (long)r, leaves[side]->tx_bytes[leaves[side]->tx_index], leaves[side]->tx_refresh_bytes, leaves[side]->tx_body_bytes, nodes[side]->adapter.links[0].frame_mtu, leaves[side]->tx_live, (long)dr, dr == UCN_OK ? dbg.opcode : 0U, dr == UCN_OK ? dbg.origin_security : 0U, dr == UCN_OK ? dbg.payload_bytes : 0U);
            }
            REQUIRE(r == UCN_OK);
        }
        if (check == PAIR_OWNER_RETRY && owner_blocked_at &&
            stamp == owner_blocked_at + 1200U) {
            REQUIRE(!peer_owner.peers[0].occupied); /* Unlock is earlier than scheduled retry. */
        }
        for (side = 0U; side < 2U; ++side) {
            native_join_fixture_t *from = nodes[side], *to = nodes[1U-side];
            ucn_i_c0_frame_t decoded; ucn_i_adapter_rx_view_t rx; ucn_link_handle_t link; ucn_rx_meta_t meta = {0};
            ucn_result_t r;
            bool owner_block_now = false;
            if (!from->captured_bytes) continue;
            REQUIRE(ucn_i_c0_decode(from->captured, from->captured_bytes, 2U, UCN_I_CONTROL_H1, &decoded) == UCN_OK);
            if (decoded.opcode == UCN_I_OPCODE_NEIGHBOR_HELLO) REQUIRE(from->captured_bytes == 85U);
            if (decoded.opcode == UCN_I_OPCODE_CAPABILITY_QUERY) REQUIRE(from->captured_bytes == 81U);
            if (decoded.opcode == UCN_I_OPCODE_CAPABILITY_SELECT) {
                REQUIRE(from->captured_bytes == 120U);
                if (check == PAIR_REJECTED) {
                    REQUIRE(!dropped && side == 0U);
                    REQUIRE(rejected_advertise_preserves_select(stamp) == 0);
                    dropped = true;
                }
            }
            if (decoded.opcode == UCN_I_OPCODE_CAPABILITY_FRAGMENT) {
                uint16_t inner;
                REQUIRE(decoded.payload_bytes >= 6U);
                inner = (uint16_t)(((uint16_t)decoded.payload[0] << 8U) | decoded.payload[1]);
                if (inner == UCN_I_OPCODE_CAPABILITY_ADVERTISE) REQUIRE(from->captured_bytes == 101U);
                else { REQUIRE(inner == UCN_I_OPCODE_CAPABILITY_ACK);
                    REQUIRE(from->captured_bytes == (decoded.payload[4] == 0U ? 105U : 104U)); }
                if (check >= PAIR_OWNER_RETRY && side == 0U && inner == UCN_I_OPCODE_CAPABILITY_ADVERTISE) {
                    /* After the accepted final fragment, no retransmission may
                     * rescue publication: this tests a local continuation. */
                    if (owner_blocked_at) { from->captured_bytes = 0U; continue; }
                    if (decoded.payload[4] == 1U) {
                        owner_blocked_at = stamp; peer_lock.held = 1U;
                        owner_block_now = true; dropped = true;
                    }
                }
            }
            if (decoded.opcode == lost_opcode && ++matching == lost_occurrence) { dropped = true; from->captured_bytes = 0U; continue; }
            REQUIRE(ucn_i_adapter_link_handle(&to->adapter, 0U, &link) == UCN_OK);
            meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
            meta.timestamp_us = stamp; meta.sender_discriminator = to->config.physical_peer;
            REQUIRE(ucn_i_adapter_rx_publish(&to->adapter, link, from->captured, from->captured_bytes, &meta) == UCN_OK);
            from->captured_bytes = 0U;
            REQUIRE(ucn_i_adapter_rx_claim(&to->adapter, &rx) == UCN_OK);
            r = ucn_i_native_capability_receive_claimed(leaves[1U-side], &rx, stamp);
            REQUIRE(ucn_i_adapter_rx_retire(&to->adapter, &rx.token) == UCN_OK);
            if (owner_block_now) {
                REQUIRE(r == UCN_OK && peer_cap.advertise_received_us == stamp);
                REQUIRE(!peer_owner.peers[0].occupied && !peer_cap.pending_control);
            }
            if (owner_block_now && check != PAIR_OWNER_RETRY) {
                bool quiet = false;
                peer_lock.held = 0U;
                if (check == PAIR_OWNER_DEADLINE) {
                    REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, peer_cap.config.deadline_us) == UCN_ERR_TIMEOUT);
                    REQUIRE(!peer_cap.advertise_received_us);
                    REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, stamp + 1200U) == UCN_ERR_STATE);
                } else if (check == PAIR_OWNER_FENCE) {
                    REQUIRE(ucn_i_security_fence(&authority.security, peer_cap.config.session) == UCN_OK);
                    REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, stamp + 1200U) != UCN_OK);
                    REQUIRE(!peer_cap.advertise_received_us);
                } else {
                    REQUIRE(ucn_i_native_capability_stop(&peer_cap, stamp) == UCN_OK);
                    REQUIRE(ucn_i_native_capability_quiescent(&peer_cap, &quiet) == UCN_OK && quiet);
                    REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, stamp + 1200U) == UCN_ERR_STATE);
                }
                REQUIRE(!authority.captured_bytes && !peer_owner.peers[0].occupied);
                return 0;
            }
            if (r != UCN_OK && r != UCN_ERR_STATE && r != UCN_ERR_REPLAY)
                fprintf(stderr, "loss receive side=%u phase=%u op=%u r=%ld\n", 1U-side, leaves[1U-side]->phase, decoded.opcode, (long)r);
            REQUIRE(r == UCN_OK || r == UCN_ERR_STATE || r == UCN_ERR_REPLAY);
            if (r != UCN_OK) ++transient_rejections;
        }
        if (ucn_i_native_capability_selected(&cap, stamp, &ref, &cache, &selected) == UCN_OK &&
            ucn_i_native_capability_selected(&peer_cap, stamp, &ref, &cache, &selected) == UCN_OK &&
            !cap.tx_live && !peer_cap.tx_live && !cap.tx_ready && !peer_cap.tx_ready) {
            REQUIRE(dropped);
            if (check == PAIR_REJECTED) puts("rejected ADVERTISE did not change the SELECT result");
            else if (check == PAIR_OWNER_RETRY) {
                REQUIRE(owner_blocked_at && stamp > owner_blocked_at + 1200U);
                REQUIRE(cache.capability_deadline_us == owner_blocked_at + peer_owner.capability_lease_us);
                REQUIRE(cache.discovery_deadline_us == owner_blocked_at + peer_owner.discovery_lease_us);
                puts("retired RX published after Owner recovery without refreshing lease");
            }
            else printf("loss opcode=%u occurrence=%u transient=%u converged\n", lost_opcode, lost_occurrence, transient_rejections);
            return 0;
        }
    }
    REQUIRE(false); return 1;
}

static int loss_pair(uint16_t lost_opcode, unsigned lost_occurrence)
{
    return capability_pair(lost_opcode, lost_occurrence, PAIR_LOSS);
}

/* Real first JOIN + selected Capability, actual fence/drain, signed Reauth,
 * Foundation reload, then new leaves replace the same Owner's old references. */
static int successor_pair(void)
{
    ucn_i_capability_ref_t old_device, old_authority, ref;
    ucn_i_cached_capability_t cache; ucn_i_profile_select_t profile;
    ucn_i_native_capability_config_t a, b;
    uint64_t now, stamp; unsigned step, side;
    bool quiet;
    if (capability_ready_pair()) return 1;
    now = capability_ready_now;
    old_device = cap.reference; old_authority = peer_cap.reference;
    REQUIRE(ucn_i_native_capability_stop(&cap, now) == UCN_OK);
    REQUIRE(ucn_i_native_capability_stop(&peer_cap, now) == UCN_OK);
    REQUIRE(ucn_i_native_capability_quiescent(&cap, &quiet) == UCN_OK && quiet);
    REQUIRE(ucn_i_native_capability_quiescent(&peer_cap, &quiet) == UCN_OK && quiet);
    REQUIRE(ucn_i_security_fence(&device.security, current_device.session) == UCN_OK);
    REQUIRE(ucn_i_security_fence(&authority.security, current_authority.session) == UCN_OK);
    native_reauth_fixture_configure(&reauth_device_product, &device, &reauth_device, true, 0x1234U, 101U);
    native_reauth_fixture_configure(&reauth_authority_product, &authority, &reauth_authority, false, 0x5678U, 0U);
    reauth_device_product.config.configure_session_policy = successor_policy;
    reauth_authority_product.config.configure_session_policy = successor_policy;
    REQUIRE(ucn_i_native_reauth_init(&reauth_device, &reauth_device_product.config, ++now) == UCN_OK);
    REQUIRE(ucn_i_native_reauth_init(&reauth_authority, &reauth_authority_product.config, now) == UCN_OK);
    for (step = 1U; step < 10000U; ++step) {
        native_join_fixture_t *nodes[2] = { &device, &authority };
        ucn_i_native_reauth_t *roots[2] = { &reauth_device, &reauth_authority };
        stamp = now + step;
        for (side = 0U; side < 2U; ++side) {
            ucn_persistence_step_result_t io;
            REQUIRE(ucn_i_native_reauth_retire_one(roots[side], stamp) == UCN_OK);
            if (roots[side]->work) {
                REQUIRE(ucn_i_persistence_step(nodes[side]->persistence, stamp, 1U, &io) == UCN_OK);
                REQUIRE(ucn_i_native_reauth_finish_durability(roots[side], stamp) == UCN_OK);
            }
            REQUIRE(ucn_i_native_reauth_drive_one(roots[side], stamp) == UCN_OK);
        }
        for (side = 0U; side < 2U; ++side) {
            native_join_fixture_t *from = nodes[side], *to = nodes[1U-side];
            ucn_link_handle_t link; ucn_rx_meta_t meta = {0}; ucn_i_adapter_rx_view_t rx;
            if (!from->captured_bytes) continue;
            REQUIRE(ucn_i_adapter_link_handle(&to->adapter, 0U, &link) == UCN_OK);
            meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
            meta.timestamp_us = stamp; meta.sender_discriminator = to->config.physical_peer;
            REQUIRE(ucn_i_adapter_rx_publish(&to->adapter, link, from->captured, from->captured_bytes, &meta) == UCN_OK);
            from->captured_bytes = 0U;
            REQUIRE(ucn_i_adapter_rx_claim(&to->adapter, &rx) == UCN_OK);
            REQUIRE(ucn_i_native_reauth_receive_claimed(roots[1U-side], &rx, stamp) == UCN_OK);
            REQUIRE(ucn_i_adapter_rx_retire(&to->adapter, &rx.token) == UCN_OK);
        }
        if (ucn_i_native_reauth_session_current(&reauth_device, stamp, &current_device) == UCN_OK &&
            ucn_i_native_reauth_session_current(&reauth_authority, stamp, &current_authority) == UCN_OK) break;
    }
    REQUIRE(step < 10000U);
    REQUIRE(current_device.candidate.session_generation == 2U && current_authority.candidate.session_generation == 2U);
    REQUIRE(ucn_i_native_reauth_handoff(&reauth_device, stamp, &current_device) == UCN_OK);
    REQUIRE(ucn_i_native_reauth_handoff(&reauth_authority, stamp, &current_authority) == UCN_OK);
    a = cap.config; b = peer_cap.config;
    a.session = current_device.session; a.candidate = current_device.candidate; a.has_predecessor = 1U;
    a.predecessor = old_device; a.counter_context = &successor_device_counter; a.deadline_us = stamp + 500000U;
    b.session = current_authority.session; b.candidate = current_authority.candidate; b.has_predecessor = 1U;
    b.predecessor = old_authority; b.counter_context = &successor_authority_counter; b.deadline_us = stamp + 500000U;
    REQUIRE(ucn_i_native_capability_init(&successor_cap, &a, stamp) == UCN_OK);
    REQUIRE(ucn_i_native_capability_init(&successor_peer, &b, stamp) == UCN_OK);
    /* The predecessor slot exists until the new authenticated Advertise;
     * this Owner snapshot does not re-authorize its fenced old Session. */
    REQUIRE(ucn_i_capability_get(&cap_owner, &old_device, stamp, &cache) == UCN_OK);
    REQUIRE(ucn_i_capability_get(&peer_owner, &old_authority, stamp, &cache) == UCN_OK);
    now = stamp;
    for (step = 1U; step < 10000U; ++step) {
        native_join_fixture_t *nodes[2] = { &device, &authority };
        ucn_i_native_capability_t *roots[2] = { &successor_cap, &successor_peer };
        stamp = now + step;
        for (side = 0U; side < 2U; ++side) {
            REQUIRE(ucn_i_native_capability_retire_one(roots[side], stamp) == UCN_OK);
            REQUIRE(ucn_i_native_capability_drive_one(roots[side], stamp) == UCN_OK);
        }
        for (side = 0U; side < 2U; ++side) {
            native_join_fixture_t *from = nodes[side], *to = nodes[1U-side];
            ucn_link_handle_t link; ucn_rx_meta_t meta = {0}; ucn_i_adapter_rx_view_t rx;
            if (!from->captured_bytes) continue;
            REQUIRE(ucn_i_adapter_link_handle(&to->adapter, 0U, &link) == UCN_OK);
            meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
            meta.timestamp_us = stamp; meta.sender_discriminator = to->config.physical_peer;
            REQUIRE(ucn_i_adapter_rx_publish(&to->adapter, link, from->captured, from->captured_bytes, &meta) == UCN_OK);
            from->captured_bytes = 0U;
            REQUIRE(ucn_i_adapter_rx_claim(&to->adapter, &rx) == UCN_OK);
            REQUIRE(ucn_i_native_capability_receive_claimed(roots[1U-side], &rx, stamp) == UCN_OK);
            REQUIRE(ucn_i_adapter_rx_retire(&to->adapter, &rx.token) == UCN_OK);
        }
        if (ucn_i_native_capability_selected(&successor_cap, stamp, &ref, &cache, &profile) == UCN_OK &&
            ucn_i_native_capability_selected(&successor_peer, stamp, &ref, &cache, &profile) == UCN_OK &&
            !successor_cap.tx_live && !successor_peer.tx_live) break;
    }
    REQUIRE(step < 10000U);
    REQUIRE(ucn_i_capability_get(&cap_owner, &old_device, stamp, &cache) != UCN_OK);
    REQUIRE(ucn_i_capability_get(&peer_owner, &old_authority, stamp, &cache) != UCN_OK);
    REQUIRE(successor_cap.reference.session_generation == 2U && successor_peer.reference.session_generation == 2U);
    {
        ucn_i_security_acl_rule_t saved = successor_device_rules[0];
        uint8_t saved_output[sizeof(ucn_i_security_candidate_t)];
        memcpy(saved_output, successor_device_rules, sizeof(saved_output));
        REQUIRE(ucn_i_security_session_candidate_get(&device.security, successor_cap.config.session,
            (ucn_i_security_candidate_t *)(void *)successor_device_rules) == UCN_ERR_ARGUMENT);
        REQUIRE(memcmp(saved_output, successor_device_rules, sizeof(saved_output)) == 0);
        REQUIRE(ucn_i_native_capability_quiescent(&successor_cap,
            (bool *)(void *)successor_device_rules) == UCN_ERR_ARGUMENT);
        REQUIRE(memcmp(saved_output, successor_device_rules, sizeof(saved_output)) == 0);
        REQUIRE(ucn_i_native_capability_selected(&successor_cap, stamp,
            (ucn_i_capability_ref_t *)(void *)successor_device_rules, &cache, &profile) == UCN_ERR_ARGUMENT);
        REQUIRE(memcmp(&saved, &successor_device_rules[0], sizeof(saved)) == 0);
        REQUIRE(ucn_i_native_capability_init((ucn_i_native_capability_t *)(void *)successor_device_rules,
            &a, stamp) == UCN_ERR_ARGUMENT);
        REQUIRE(memcmp(&saved, &successor_device_rules[0], sizeof(saved)) == 0);
    }
    puts("successor real Reauth + Foundation + Capability atomic replacement passed");
    return 0;
}

static int retirement_query_guards(void)
{
    static ucn_i_native_capability_t before;
    ucn_i_callback_claim_t held = {81U, 1U, 1U, 1U};
    bool quiet = true;
    void *aliases[] = { &cap, &cap_owner, &device.security, &device.adapter,
        &device.callback_gate, &device.join, &device.config, &device.identity,
        device.persistence, device.persistence->callback_gate, device_rules, &next_c0 };
    size_t i;
    before = cap;
    REQUIRE(ucn_i_callback_gate_enter(&device.callback_gate, &held) == UCN_OK);
    REQUIRE(ucn_i_native_capability_retire_one(&cap, cap.now_us + 100U) == UCN_ERR_STATE);
    REQUIRE(memcmp(&cap, &before, sizeof(cap)) == 0);
    REQUIRE(ucn_i_native_capability_quiescent(&cap, &quiet) == UCN_ERR_STATE && quiet);
    REQUIRE(memcmp(&cap, &before, sizeof(cap)) == 0);
    REQUIRE(ucn_i_callback_gate_leave(&device.callback_gate, &held) == UCN_OK);
    for (i = 0U; i < sizeof(aliases)/sizeof(aliases[0]); ++i) {
        uint8_t first = *(uint8_t *)aliases[i];
        REQUIRE(ucn_i_native_capability_quiescent(&cap, (bool *)aliases[i]) == UCN_ERR_ARGUMENT);
        REQUIRE(*(uint8_t *)aliases[i] == first);
    }
    REQUIRE(memcmp(&cap, &before, sizeof(cap)) == 0);
    REQUIRE(ucn_i_native_capability_quiescent(&cap, &quiet) == UCN_OK && !quiet);
    return 0;
}

static int selected_revocation(void)
{
    static ucn_i_security_packet_workspace_t work;
    static ucn_i_security_c0_protect_request_t request;
    ucn_i_capability_query_t query = {0};
    ucn_i_capability_summary_t summary = {0};
    uint8_t body[UCN_I_CAPABILITY_SUMMARY_BYTES], frame[UCN_ADAPTER_FRAME_BYTES];
    size_t frame_bytes; ucn_i_adapter_rx_view_t rx; ucn_link_handle_t link;
    ucn_i_callback_claim_t claim = {0};
    ucn_rx_meta_t meta = {0}; ucn_i_capability_ref_t ref; ucn_i_cached_capability_t cache;
    ucn_i_profile_select_t selected;
    request.session = peer_cap.config.session; request.facts = peer_cap.facts;
    request.facts.now_us = capability_ready_now + 1U;
    claim.owner_instance = 31U; claim.operation_id = 999U;
    claim.operation_generation = 1U; claim.operation_kind = 1U;
    REQUIRE(ucn_i_callback_gate_enter(&authority.callback_gate, &claim) == UCN_OK);
    REQUIRE(reserve_c0(&peer_counter, &authority.security, request.session, &request.transaction_id) == UCN_OK);
    REQUIRE(ucn_i_callback_gate_leave(&authority.callback_gate, &claim) == UCN_OK);
    request.protocol_opcode = UCN_I_OPCODE_NEIGHBOR_KEEPALIVE;
    memcpy(request.context_fingerprint, peer_cap.config.candidate.origin_fingerprint, 16U);
    request.traffic_class = UCN_TRAFFIC_Q2; request.delivery_guarantee = UCN_DELIVERY_BEST_EFFORT;
    request.interaction_role = UCN_INTERACTION_ONE_WAY; request.payload_kind = UCN_I_PAYLOAD_CONTROL;
    request.hop_limit = 1U; request.direction = UCN_I_SECURITY_ACCESS_OUTBOUND;
    summary.capability_generation = peer_cap.config.local_record.capability_generation;
    summary.link_instance_generation = peer_cap.config.local_record.link.link_instance_generation;
    memcpy(summary.digest, peer_cap.local_digest, 16U);
    REQUIRE(ucn_i_capability_summary_encode(&summary, body) == UCN_OK);
    REQUIRE(ucn_i_security_c0_protect(&authority.security, &request,
        body, sizeof(body), &work, frame, sizeof(frame), &frame_bytes) == UCN_OK);
    REQUIRE(ucn_i_adapter_link_handle(&device.adapter, 0U, &link) == UCN_OK);
    meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
    meta.sender_discriminator = device.config.physical_peer; meta.timestamp_us = capability_ready_now + 1U;
    REQUIRE(ucn_i_adapter_rx_publish(&device.adapter, link, frame, frame_bytes, &meta) == UCN_OK);
    REQUIRE(ucn_i_adapter_rx_claim(&device.adapter, &rx) == UCN_OK);
    REQUIRE(ucn_i_native_capability_receive_claimed(&cap, &rx, capability_ready_now + 1U) == UCN_OK);
    REQUIRE(ucn_i_adapter_rx_retire(&device.adapter, &rx.token) == UCN_OK);
    REQUIRE(ucn_i_native_capability_selected(&cap, capability_ready_now + 1U, &ref, &cache, &selected) == UCN_OK);
    query.requested_generation = peer_cap.config.local_record.capability_generation;
    memcpy(query.known_digest, peer_cap.local_digest, 16U);
    REQUIRE(ucn_i_capability_query_encode(&query, body) == UCN_OK);
    request.facts.now_us++; claim.operation_id++;
    REQUIRE(ucn_i_callback_gate_enter(&authority.callback_gate, &claim) == UCN_OK);
    REQUIRE(reserve_c0(&peer_counter, &authority.security, request.session, &request.transaction_id) == UCN_OK);
    REQUIRE(ucn_i_callback_gate_leave(&authority.callback_gate, &claim) == UCN_OK);
    request.protocol_opcode = UCN_I_OPCODE_CAPABILITY_REVOKE;
    REQUIRE(ucn_i_security_c0_protect(&authority.security, &request,
        body, UCN_I_CAPABILITY_QUERY_BYTES, &work, frame, sizeof(frame), &frame_bytes) == UCN_OK);
    meta.timestamp_us++;
    frame[frame_bytes - 1U] ^= 1U;
    REQUIRE(ucn_i_adapter_rx_publish(&device.adapter, link, frame, frame_bytes, &meta) == UCN_OK);
    REQUIRE(ucn_i_adapter_rx_claim(&device.adapter, &rx) == UCN_OK);
    REQUIRE(ucn_i_native_capability_receive_claimed(&cap, &rx, capability_ready_now + 2U) != UCN_OK);
    REQUIRE(ucn_i_adapter_rx_retire(&device.adapter, &rx.token) == UCN_OK);
    REQUIRE(ucn_i_native_capability_selected(&cap, capability_ready_now + 2U, &ref, &cache, &selected) == UCN_OK);
    frame[frame_bytes - 1U] ^= 1U;
    REQUIRE(ucn_i_adapter_rx_publish(&device.adapter, link, frame, frame_bytes, &meta) == UCN_OK);
    REQUIRE(ucn_i_adapter_rx_claim(&device.adapter, &rx) == UCN_OK);
    REQUIRE(ucn_i_native_capability_receive_claimed(&cap, &rx, capability_ready_now + 2U) == UCN_OK);
    REQUIRE(ucn_i_adapter_rx_retire(&device.adapter, &rx.token) == UCN_OK);
    REQUIRE(ucn_i_native_capability_selected(&cap, capability_ready_now + 2U, &ref, &cache, &selected) != UCN_OK);
    return 0;
}
static int duplicate_select_replies(void)
{
    static ucn_i_security_packet_workspace_t work;
    uint8_t packet[UCN_ADAPTER_FRAME_BYTES]; size_t n;
    ucn_i_adapter_rx_view_t rx; ucn_link_handle_t link; ucn_rx_meta_t meta = {0};
    ucn_i_security_current_facts_t facts = cap.facts;
    facts.now_us = capability_ready_now + 3U;
    REQUIRE(cap.tx_opcode == UCN_I_OPCODE_CAPABILITY_SELECT);
    REQUIRE(ucn_i_security_c0_refresh_hop(&device.security, cap.config.session, &facts,
        cap.tx_frame[0], cap.tx_bytes[0], &work, packet, sizeof(packet), &n) == UCN_OK);
    REQUIRE(ucn_i_adapter_link_handle(&authority.adapter, 0U, &link) == UCN_OK);
    meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
    meta.sender_discriminator = authority.config.physical_peer; meta.timestamp_us = facts.now_us;
    REQUIRE(ucn_i_adapter_rx_publish(&authority.adapter, link, packet, n, &meta) == UCN_OK);
    REQUIRE(ucn_i_adapter_rx_claim(&authority.adapter, &rx) == UCN_OK);
    REQUIRE(ucn_i_native_capability_receive_claimed(&peer_cap, &rx, facts.now_us) == UCN_OK);
    REQUIRE(ucn_i_adapter_rx_retire(&authority.adapter, &rx.token) == UCN_OK);
    REQUIRE(peer_cap.tx_ready && peer_cap.tx_opcode == UCN_I_OPCODE_CAPABILITY_ACK);
    authority.driver_mode = 2U; authority.cancel_result = UCN_ERR_IN_DOUBT;
    REQUIRE(ucn_i_native_capability_drive_one(&peer_cap, facts.now_us + 1U) == UCN_OK);
    REQUIRE(peer_cap.tx_live);
    REQUIRE(ucn_i_native_capability_stop(&peer_cap, facts.now_us + 2U) == UCN_OK);
    REQUIRE(ucn_i_native_capability_retire_one(&peer_cap, facts.now_us + 3U) == UCN_ERR_IN_DOUBT);
    {
        bool quiet = true;
        ucn_tx_meta_t complete = {0};
        ucn_link_event_meta_t reopen = {0};
        REQUIRE(ucn_i_native_capability_quiescent(&peer_cap, &quiet) == UCN_OK && !quiet);
        REQUIRE(ucn_i_adapter_link_handle(&authority.adapter, 0U, &link) == UCN_OK);
        reopen.struct_size = sizeof(reopen); reopen.api_version = UCN_API_VERSION;
        reopen.new_link_instance = authority.config.link_generation + 1U;
        REQUIRE(ucn_i_adapter_link_event(&authority.adapter, link, UCN_DRIVER_LINK_REOPENED, &reopen) == UCN_OK);
        complete.struct_size = sizeof(complete); complete.api_version = UCN_API_VERSION;
        complete.timestamp_us = peer_cap.config.deadline_us;
        REQUIRE(ucn_i_adapter_tx_complete(&authority.adapter, peer_cap.tx_token, UCN_ERR_IN_DOUBT, &complete) == UCN_OK);
        REQUIRE(ucn_i_native_capability_retire_one(&peer_cap, complete.timestamp_us) == UCN_OK);
        REQUIRE(ucn_i_native_capability_quiescent(&peer_cap, &quiet) == UCN_OK && quiet);
    }
    return 0;
}
int main(int argc, char **argv) {
    bool native = false;
#ifdef UCN_MIXED_NATIVE_FIXTURE
    mixed_recover_second = argc == 5 && strcmp(argv[1], "mixed-native-multi-recover") == 0;
    mixed_reopen = argc == 5 && (strcmp(argv[1], "mixed-native-multi-reopen-accepted") == 0 ||
        strcmp(argv[1], "mixed-native-multi-reopen-denied") == 0);
    mixed_fresh = mixed_reopen || (argc == 5 && (strcmp(argv[1], "mixed-native-multi-fresh-accepted") == 0 ||
        strcmp(argv[1], "mixed-native-multi-fresh-denied") == 0));
    mixed_deny_second = mixed_recover_second || (argc == 5 && (strcmp(argv[1], "mixed-native-multi-deny") == 0 ||
        strcmp(argv[1], "mixed-native-multi-fresh-denied") == 0 ||
        strcmp(argv[1], "mixed-native-multi-reopen-denied") == 0));
    mixed_msg_one_way = argc == 5 && strcmp(argv[1], "mixed-native-msg-one-way") == 0;
    mixed_msg_small = argc == 5 && strcmp(argv[1], "mixed-native-msg-t32") == 0;
    mixed_msg_m6 = mixed_msg_one_way || mixed_msg_small || (argc == 5 && strcmp(argv[1], "mixed-native-msg") == 0);
    mixed_multiple_services = mixed_msg_m6 || mixed_fresh || mixed_deny_second || (argc == 5 && strcmp(argv[1], "mixed-native-multi") == 0);
    native = mixed_multiple_services || (argc == 5 && strcmp(argv[1], "mixed-native") == 0);
    mixed_route_control = native;
#endif
    if ((argc == 5 || argc == 6) &&
        (native || strcmp(argv[1], "mixed") == 0 || strcmp(argv[1], "mixed-join") == 0)) {
        unsigned side = (unsigned)strtoul(argv[2], NULL, 10);
        unsigned dev = (unsigned)strtoul(argv[3], NULL, 10);
        unsigned auth = (unsigned)strtoul(argv[4], NULL, 10);
        bool stall = argc == 6;
        REQUIRE(side <= 1U && dev >= 127U && dev <= 160U && auth >= 127U && auth <= 160U);
        REQUIRE(!stall || (strcmp(argv[5], "owner-busy") == 0 && side == 1U && dev >= 129U && auth >= 129U));
        return mixed_capability(side != 0U, (uint16_t)dev, (uint16_t)auth, stall,
            native || strcmp(argv[1], "mixed-join") == 0, native);
    }
    if (argc == 2) {
        if (strcmp(argv[1], "product-boot-recovery") == 0) return product_boot_recovery();
        if (strcmp(argv[1], "product-boot-witness") == 0) return product_boot_witness();
        if (strcmp(argv[1], "successor") == 0) return successor_pair();
        if (strcmp(argv[1], "rejected-advertise") == 0) return capability_pair(0U, 0U, PAIR_REJECTED);
        if (strcmp(argv[1], "owner-retry") == 0) return capability_pair(0U, 0U, PAIR_OWNER_RETRY);
        if (strcmp(argv[1], "owner-deadline") == 0) return capability_pair(0U, 0U, PAIR_OWNER_DEADLINE);
        if (strcmp(argv[1], "owner-stop") == 0) return capability_pair(0U, 0U, PAIR_OWNER_STOP);
        if (strcmp(argv[1], "owner-fence") == 0) return capability_pair(0U, 0U, PAIR_OWNER_FENCE);
        if (strcmp(argv[1], "updated") == 0) {
            ucn_i_capability_ref_t ref; ucn_i_cached_capability_t cache; ucn_i_profile_select_t profile;
            ucn_i_capability_record_t changed;
            if (capability_ready_pair()) return 1;
            changed = cap.cached.record; ++changed.capability_generation;
            /* Regression mutation of the real Owner, not a Wire authorization. */
            REQUIRE(ucn_i_capability_advertise_ingest(&cap_owner, &cap.peer, &changed,
                capability_ready_now + 1U, &ref) == UCN_OK);
            REQUIRE(ucn_i_native_capability_selected(&cap, capability_ready_now + 1U, &ref, &cache, &profile) == UCN_ERR_SECURITY);
            return 0;
        }
        if (strcmp(argv[1], "expired") == 0) {
            ucn_i_capability_ref_t ref; ucn_i_cached_capability_t cache; ucn_i_profile_select_t profile;
            if (capability_ready_pair()) return 1;
            memset(&ref, 0xa5, sizeof(ref)); memset(&cache, 0xa5, sizeof(cache)); memset(&profile, 0xa5, sizeof(profile));
            REQUIRE(ucn_i_native_capability_selected(&cap, cap.config.deadline_us, &ref, &cache, &profile) == UCN_ERR_TIMEOUT);
            REQUIRE(ref.runtime_instance == UINT32_C(0xa5a5a5a5) && cache.reference.runtime_instance == UINT32_C(0xa5a5a5a5) &&
                profile.local_generation == UINT32_C(0xa5a5a5a5));
            return 0;
        }
        if (strcmp(argv[1], "hello") == 0) return loss_pair(UCN_I_OPCODE_NEIGHBOR_HELLO, 1U);
        if (strcmp(argv[1], "query") == 0) return loss_pair(UCN_I_OPCODE_CAPABILITY_QUERY, 1U);
        if (strcmp(argv[1], "fragment") == 0) return loss_pair(UCN_I_OPCODE_CAPABILITY_FRAGMENT, 1U);
        if (strcmp(argv[1], "fragment2") == 0) return loss_pair(UCN_I_OPCODE_CAPABILITY_FRAGMENT, 2U);
        if (strcmp(argv[1], "fragment3") == 0) return loss_pair(UCN_I_OPCODE_CAPABILITY_FRAGMENT, 3U);
        if (strcmp(argv[1], "fragment4") == 0) return loss_pair(UCN_I_OPCODE_CAPABILITY_FRAGMENT, 4U);
        if (strcmp(argv[1], "select") == 0) return loss_pair(UCN_I_OPCODE_CAPABILITY_SELECT, 1U);
        return 1;
    }
    capability_drop_ack = 1;
    capability_first_not_submitted = 1;
    if (capability_ready_pair() || retirement_query_guards() || selected_revocation()) return 1;
    return duplicate_select_replies();
}
#endif
#else
#ifndef UCN_CAPABILITY_FIXTURE_ONLY
int main(void) { return 0; }
#endif
#endif
