/* Shared Host assembly: only raw frames and driver transport differ between
 * the same-language and mixed-language Native Root handoff fixtures. */
#ifndef UCN_TEST_NATIVE_DYNAMIC_FIXTURE_H
#define UCN_TEST_NATIVE_DYNAMIC_FIXTURE_H
#include "internal/ucn_native_dynamic.h"
#include "internal/ucn_native_route_control.h"
#ifdef UCN_MIXED_NATIVE_FIXTURE
#include "internal/ucn_native_match.h"
#endif

static ucn_i_native_routed_t backend[2];
static ucn_i_native_dynamic_t dynamic[2];
static ucn_i_route_owner_t route_owner[2];
static ucn_i_native_route_control_t route_control[2];
static native_join_fixture_lock_t route_lock[2], native_lock[2];
static ucn_native_storage_t native_storage[2];
static ucn_native_lifecycle_storage_t lifecycle_storage[2];
static ucn_native_t *application[2];
static ucn_native_handle_t publisher[2], subscription[2];
static ucn_native_handle_t publisher_second[2], subscription_second[2];
#ifdef UCN_MIXED_NATIVE_FIXTURE
static ucn_i_native_match_t msg_match[2];
#endif

static void route_binding_copy(ucn_i_route_binding_t *out, const ucn_i_security_binding_t *in)
{
    out->address = in->address; out->generation = in->binding_generation;
    memcpy(out->principal, in->principal, 16U);
}
static int assemble_dynamic_root_services(unsigned index, native_join_fixture_t *fixture,
    const ucn_i_native_join_current_t *current, ucn_i_native_capability_t *capability,
    uint64_t now, ucn_native_receive_fn receive, void *receive_context, uint16_t service_count)
{
    ucn_i_route_config_t rc = {0}; ucn_i_lock_ops_t lock = {0};
    ucn_i_native_endpoint_t endpoints[2] = {0}; ucn_i_native_neighbor_t neighbor = {0};
    ucn_i_native_routed_config_t cfg = {0}; ucn_i_route_static_entry_t entry = {0};
    ucn_native_channel_t channels[2] = {0}; ucn_native_config_t config = {0};
    const ucn_i_security_candidate_t *candidate = &current->candidate;
    uint16_t i, channel_count = service_count;
#ifdef UCN_MIXED_NATIVE_FIXTURE
    if (mixed_msg_m6) { channel_count = 1U; }
#endif
    REQUIRE(service_count >= 1U && service_count <= 2U);
    REQUIRE(ucn_i_adapter_set_rx_enabled(&fixture->adapter, false) == UCN_OK);
    lock.struct_size = sizeof(lock); lock.api_version = UCN_I_LOCK_OPS_VERSION;
    lock.context = &route_lock[index]; lock.enter = cap_lock_enter; lock.leave = cap_lock_leave;
    rc.runtime_instance = fixture->adapter.runtime_instance; rc.owner_instance = 41U;
    rc.realm = fixture->config.realm_id; rc.local_session_generation = 1U; rc.address_width = 2U;
    route_binding_copy(&rc.local, &candidate->local);
    rc.discovery_lifetime_us = 10000U; rc.discovery_retry_us = 100U;
    rc.reverse_lifetime_us = 10000U; rc.route_lifetime_us = 100000U;
    rc.first_transaction_id = 1U; rc.discovery_max_attempts = 3U; rc.maximum_hops = 4U;
    REQUIRE(ucn_i_route_owner_init(&route_owner[index], &rc, &lock) == UCN_OK);
    for (i = 0U; i < service_count; ++i) {
        ucn_i_native_endpoint_t *e = &endpoints[i];
        e->security = &fixture->security; e->session = current->session;
        e->facts.now_us = now; e->facts.local = candidate->local; e->facts.peer = candidate->peer;
        e->facts.link_generation = candidate->link_generation; e->facts.policy_generation = candidate->policy_generation;
        e->source.address = candidate->peer.address; e->source.binding_generation = candidate->peer.binding_generation;
        e->source.principal_digest = index ? 1U : 2U; e->service = (uint16_t)(i + 1U);
        e->minimum = UCN_NATIVE_ORIGIN_AUTH; memcpy(e->fingerprint, candidate->origin_fingerprint, 16U);
    }
    neighbor.security = &fixture->security; neighbor.session = current->session; neighbor.facts = endpoints[0].facts;
    neighbor.sender_discriminator = 77U; neighbor.capability_bits = 3U;
    memcpy(neighbor.fingerprint, candidate->hop_fingerprint, 16U);
    memcpy(neighbor.control_fingerprint, candidate->origin_fingerprint, 16U);
    cfg.adapter = &fixture->adapter; cfg.routes = &route_owner[index]; cfg.gate = &fixture->callback_gate;
    cfg.local.address = candidate->local.address; cfg.local.binding_generation = candidate->local.binding_generation;
    cfg.local.principal_digest = index + 1U; cfg.now_us = now; cfg.expires_at_us = 900000U;
    cfg.relay_lifetime_us = 100000U; cfg.endpoints = endpoints; cfg.endpoint_count = service_count;
    cfg.neighbors = &neighbor; cfg.neighbor_count = 1U; cfg.hop_limit = 4U;
    cfg.control=&route_control[index]; cfg.reserve_c0=reserve_c0; cfg.counter_context=index?&peer_counter:&next_c0;
    REQUIRE(ucn_i_native_routed_init(&backend[index], &cfg) == UCN_OK);
#ifdef UCN_MIXED_NATIVE_FIXTURE
    if (mixed_msg_m6) {
        const ucn_i_native_match_config_t match = {
            .data_slot = 0U, .control_slot = 1U, .tx_enabled = 1U, .rx_enabled = mixed_msg_one_way ? 0U : 1U,
            .max_attempts = 32U, .retry_us = 300U, .window_us = 15000U,
            .type = { .schema_id = 1413827920U, .revision = 1U, .payload_bytes = 4U,
                .fingerprint = { 0x68, 0x7b, 0x3f, 0x09, 0x0c, 0xa4, 0x43, 0x0a,
                    0xfc, 0x8c, 0xa5, 0x00, 0x7d, 0x06, 0xb3, 0x4b,
                    0x39, 0x75, 0x90, 0x87, 0xbf, 0x5a, 0xb2, 0x73,
                    0x8a, 0x26, 0x7b, 0x6f, 0xab, 0xe9, 0x59, 0xf0 } }
        };
        REQUIRE(ucn_i_native_match_attach(&backend[index], &msg_match[index], &match, 1U) == UCN_OK);
    }
#endif
    route_binding_copy(&entry.destination, &candidate->peer);
    entry.next_hop.peer = entry.destination; entry.next_hop.link_id = 1U;
    entry.next_hop.link_generation = candidate->link_generation; entry.next_hop.cost = 1U;
    entry.next_hop.frame_mtu = UCN_ADAPTER_FRAME_BYTES; entry.next_hop.capability_bits = 3U;
    entry.path_frame_mtu = UCN_ADAPTER_FRAME_BYTES;
    REQUIRE(ucn_i_route_install_static(&route_owner[index], &entry) == UCN_OK);
    for (i = 0U; i < channel_count; ++i) {
        ucn_native_channel_t *ch = &channels[i];
        ch->id = (uint16_t)(i + 1U); ch->service_id = endpoints[i].service; ch->schema_id = 1U; ch->schema_revision = 1U;
#ifdef UCN_MIXED_NATIVE_FIXTURE
        if (mixed_msg_m6) { ch->schema_id = 1413827920U; }
#endif
        ch->payload_bytes = 4U; ch->traffic_class = UCN_TRAFFIC_Q1;
#ifdef UCN_TEST_SECOND_SERVICE_BYTES
        if (i == 1U) ch->payload_bytes = UCN_TEST_SECOND_SERVICE_BYTES;
#endif
        ch->queue_policy = UCN_NATIVE_KEEP_LATEST; ch->security_minimum = UCN_NATIVE_ORIGIN_AUTH;
        ch->max_local_age_us = 100000U; ch->source_count = 2U;
        ch->sources[0] = cfg.local; ch->sources[1] = endpoints[i].source; ch->target_count = 1U;
#ifdef UCN_MIXED_NATIVE_FIXTURE
        if (mixed_msg_one_way) { ch->source_count = 1U; memset(&ch->sources[1], 0, sizeof(ch->sources[1])); }
#endif
        ch->targets[0].address = candidate->peer.address;
        ch->targets[0].binding_generation = candidate->peer.binding_generation;
    }
    config.api_version = UCN_NATIVE_API_VERSION; config.storage_layout = UCN_NATIVE_LAYOUT;
    config.manifest_hash = UCN_NATIVE_MANIFEST_HASH; config.instance = 100U + index;
    config.channels = channels; config.channel_count = channel_count;
    config.lock.struct_size = sizeof(config.lock); config.lock.api_version = UCN_API_VERSION;
    config.lock.context = &native_lock[index]; config.lock.enter = cap_lock_enter; config.lock.leave = cap_lock_leave;
    REQUIRE(ucn_native_init_backend(&native_storage[index], sizeof(native_storage[index]), &backend[index].port,
        &config, &application[index]) == UCN_OK);
    REQUIRE(ucn_native_backend_enable_lifecycle(application[index], &lifecycle_storage[index], sizeof(lifecycle_storage[index])) == UCN_OK);
    REQUIRE(ucn_i_native_dynamic_init(&dynamic[index], &backend[index], application[index], &capability, 1U, now) == UCN_OK);
    REQUIRE(backend[index].port.local_view(&backend[index],(ucn_node_view_t *)lifecycle_storage[index].bytes)==UCN_ERR_ARGUMENT);
    REQUIRE(ucn_publisher_create(application[index], 1U, &publisher[index]) == UCN_OK);
    REQUIRE(ucn_subscription_create(application[index], 1U, receive, receive_context, &subscription[index]) == UCN_OK);
    if (channel_count == 2U) {
        REQUIRE(ucn_publisher_create(application[index], 2U, &publisher_second[index]) == UCN_OK);
        REQUIRE(ucn_subscription_create(application[index], 2U, receive, receive_context, &subscription_second[index]) == UCN_OK);
    }
#ifdef UCN_MIXED_NATIVE_FIXTURE
    if (mixed_msg_small) {
        REQUIRE(ucn_native_start(application[index], now) == UCN_ERR_NO_SPACE);
        REQUIRE(backend[index].lifecycle == UCN_LIFECYCLE_INITIALIZED);
        return 0;
    }
#endif
    REQUIRE(ucn_native_start(application[index], now) == UCN_OK);
    return 0;
}

static inline int assemble_dynamic_root(unsigned index, native_join_fixture_t *fixture,
    const ucn_i_native_join_current_t *current, ucn_i_native_capability_t *capability,
    uint64_t now, ucn_native_receive_fn receive, void *receive_context)
{
    return assemble_dynamic_root_services(index, fixture, current, capability, now, receive, receive_context, 1U);
}

#endif
