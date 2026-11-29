/* Included only by the Host capability executable with Native Dynamic linked.
 * The cable can offer frames, advance time and publish. Recovery modes also
 * invoke fixed local policy/expiry actions; no cable bytes are used as rules. */
#ifndef UCN_TEST_MIXED_NATIVE_PEER_H
#define UCN_TEST_MIXED_NATIVE_PEER_H
#include "native_dynamic_fixture.h"

/* The Security owner borrows ACLs. Keep the bound prefix's storage immutable,
 * even while copying it to a new table for the lifetime of the successor. */
static ucn_i_security_acl_rule_t mixed_repaired_rules[sizeof(successor_device_rules) / sizeof(successor_device_rules[0])];
static ucn_i_native_reauth_t mixed_fresh_reauth;
static native_reauth_fixture_t mixed_fresh_product;

typedef struct mixed_native_delivery {
    const ucn_i_security_binding_t *peer;
    uint8_t payload[2][4];
    size_t bytes[2];
    uint16_t services;
} mixed_native_delivery_t;

static void mixed_native_receive(void *context, const ucn_native_sample_t *sample)
{
    mixed_native_delivery_t *delivery = context;
    size_t slot;
    /* A Native publication can also create a local loopback. It is never
     * evidence that the other endpoint delivered anything. */
    if (sample->provenance == UCN_NATIVE_LOCAL) return;
    if (sample->provenance != UCN_NATIVE_ORIGIN_AUTH || !sample->channel_id || sample->channel_id > delivery->services ||
        sample->source.address != delivery->peer->address ||
        sample->source.binding_generation != delivery->peer->binding_generation ||
        memcmp(sample->principal, delivery->peer->principal, 16U) != 0) abort();
    slot = sample->channel_id - 1U;
    if (delivery->bytes[slot] || sample->payload_bytes != sizeof(delivery->payload[slot])) abort();
    memcpy(delivery->payload[slot], sample->payload, sizeof(delivery->payload[slot]));
    delivery->bytes[slot] = sizeof(delivery->payload[slot]);
}

static bool mixed_native_same_session(ucn_i_security_handle_t a, ucn_i_security_handle_t b)
{
    return a.session_generation == b.session_generation && a.runtime_instance == b.runtime_instance &&
        a.owner_instance == b.owner_instance && a.slot == b.slot && a.slot_generation == b.slot_generation;
}

/* Exercise the receiving type gate with a valid current O1/H1 envelope whose
 * body this test deliberately supplies. Production sends have no such bypass. */
static int mixed_msg_authenticated_test_packet(native_join_fixture_t *node,
    ucn_i_native_routed_t *root, uint16_t endpoint, const uint8_t *payload, uint16_t length, uint64_t now)
{
    const ucn_i_native_endpoint_t *e = &root->endpoints[endpoint];
    ucn_i_security_c1_origin_material_t material = {0};
    ucn_i_security_access_request_t access = {0};
    ucn_i_security_tx_handle_t tx;
    ucn_i_adapter_tx_view_t view;
    ucn_driver_token_t token;
    uint8_t packet[UCN_ADAPTER_FRAME_BYTES];
    size_t bytes;
    REQUIRE(mixed_msg_m6 && node->captured_bytes == 0U && !root->endpoint_fenced[endpoint]);
    access.session = e->session; access.service_id = e->service; access.direction = UCN_I_SECURITY_ACCESS_OUTBOUND;
    memcpy(access.context_fingerprint, e->fingerprint, 16U);
    material.session = e->session; material.facts = e->facts; material.facts.now_us = now;
    material.source_address = e->facts.local.address; material.destination_address = e->facts.peer.address;
    material.service_id = e->service; material.direction = access.direction; material.payload_bytes = length;
    material.common_header[0] = 0x61U; material.common_header[1] = endpoint ? 0x80U : 0x40U;
    material.common_header[2] = 0x41U;
    REQUIRE(ucn_i_security_tx_reserve(&node->security, &access, &material.facts, &tx) == UCN_OK);
    material.origin_sequence = tx.origin_sequence;
    REQUIRE(ucn_i_security_c1_protect(&node->security, tx, &material, payload, &root->workspace,
        packet, sizeof(packet), &bytes) == UCN_OK);
    REQUIRE(bytes == (size_t)length + 45U);
    REQUIRE(ucn_i_adapter_tx_reserve(&node->adapter, 0U, e->facts.link_generation, 0U, &token) == UCN_OK);
    REQUIRE(ucn_i_adapter_tx_submit_ref(&node->adapter, &token, packet, bytes, &view) == UCN_OK);
    REQUIRE(view.state == UCN_I_ADAPTER_TX_COMPLETED && view.terminal_result == UCN_OK);
    REQUIRE(ucn_i_adapter_tx_retire(&node->adapter, &token) == UCN_OK);
    return 0;
}

static int mixed_native_still_fenced(ucn_i_native_dynamic_t *coordinator,
    ucn_i_native_capability_t *first, ucn_i_security_handle_t previous)
{
    const ucn_i_native_routed_t *root = coordinator->root;
    REQUIRE(coordinator->current[0] == first && coordinator->pending[0] == &successor_cap &&
        coordinator->reauth[0] && !coordinator->reauth[0]->handed_off && root->neighbor_fenced[0] &&
        mixed_native_same_session(root->neighbors[0].session, previous));
    REQUIRE(root->endpoint_generation[0] == 1U && root->endpoint_generation[1] == 1U &&
        root->endpoint_fenced[0] && root->endpoint_fenced[1] &&
        mixed_native_same_session(root->endpoints[0].session, previous) &&
        mixed_native_same_session(root->endpoints[1].session, previous));
    return 0;
}

static int mixed_native_repair_rules(const ucn_i_native_reauth_t *reauth,
    const ucn_i_native_join_current_t *renewed, uint16_t *out)
{
    uint16_t count = reauth->session_acl_count, layer, direction;
    REQUIRE(reauth->session_acl && count > 0U && count + 4U <= sizeof(mixed_repaired_rules) / sizeof(mixed_repaired_rules[0]));
    memcpy(mixed_repaired_rules, reauth->session_acl, count * sizeof(mixed_repaired_rules[0]));
    for (layer = 0U; layer < 2U; ++layer) for (direction = UCN_I_SECURITY_ACCESS_INBOUND;
        direction <= UCN_I_SECURITY_ACCESS_OUTBOUND; ++direction) {
        ucn_i_security_acl_rule_t *rule = &mixed_repaired_rules[count++];
        memset(rule, 0, sizeof(*rule));
        memcpy(rule->peer_principal, renewed->candidate.peer.principal, 16U);
        rule->peer_binding_generation = renewed->candidate.peer.binding_generation;
        memcpy(rule->context_fingerprint, layer ? renewed->candidate.hop_fingerprint : renewed->candidate.origin_fingerprint, 16U);
        rule->service_id = 2U;
        rule->direction = (uint8_t)direction;
    }
    *out = count;
    return 0;
}

static int mixed_native_repair(ucn_i_native_dynamic_t *coordinator, ucn_i_native_capability_t *first,
    native_join_fixture_t *node, ucn_i_security_handle_t previous, const ucn_i_native_join_current_t *renewed,
    uint64_t now)
{
    ucn_i_native_routed_t *root = coordinator->root;
    ucn_i_native_reauth_t *reauth = coordinator->reauth[0];
    ucn_persistence_domain_view_t before, after;
    ucn_i_security_session_view_t session;
    ucn_result_t result;
    uint16_t count;
    REQUIRE(mixed_native_still_fenced(coordinator, first, previous) == 0);
    /* The cable's synchronous driver can have a real terminal ACCEPT retry
     * left for the next actor tick. Retire it without starting another send. */
    if (reauth->tx_live) REQUIRE(ucn_i_native_reauth_retire_one(reauth, now) == UCN_OK && !reauth->tx_live);
    REQUIRE(ucn_i_security_session_get(&node->security, previous, &session) == UCN_OK &&
        session.phase == UCN_I_SECURITY_SESSION_FENCED);
    REQUIRE(ucn_i_security_session_get(&node->security, renewed->session, &session) == UCN_OK &&
        session.phase == UCN_I_SECURITY_SESSION_ACTIVE);
    REQUIRE(ucn_i_persistence_domain_get(node->persistence, node->entries[2].domain, &before) == UCN_OK);
    REQUIRE(!before.pending && before.record_generation == 2U && node->fake.domains[2].witness_generation == 2U);
    REQUIRE(mixed_native_repair_rules(reauth, renewed, &count) == 0);
    result = ucn_i_native_dynamic_repair_acl(coordinator, 0U, mixed_repaired_rules, count, now);
    if (result != UCN_OK) fprintf(stderr,
        "exact staged ACL repair at %" PRIu64 ": %d (blocked S%u, Reauth tx=%u work=%u, RX=%u, root time=%" PRIu64 ")\n",
        now, (int)result, (unsigned)coordinator->acl_blocked_service[0], (unsigned)reauth->tx_live,
        (unsigned)reauth->work, (unsigned)root->rx_live, root->now);
    REQUIRE(result == UCN_OK);
    REQUIRE(mixed_native_still_fenced(coordinator, first, previous) == 0);
    REQUIRE(ucn_i_native_dynamic_commit(coordinator, 0U, now) == UCN_OK);
    REQUIRE(coordinator->current[0] == &successor_cap && !coordinator->pending[0] &&
        coordinator->reauth[0] == reauth && reauth->handed_off &&
        !root->neighbor_fenced[0] && mixed_native_same_session(root->neighbors[0].session, renewed->session));
    REQUIRE(root->endpoint_generation[0] == 2U && root->endpoint_generation[1] == 2U &&
        !root->endpoint_fenced[0] && !root->endpoint_fenced[1] &&
        mixed_native_same_session(root->endpoints[0].session, renewed->session) &&
        mixed_native_same_session(root->endpoints[1].session, renewed->session));
    REQUIRE(ucn_i_security_retire_fenced(&node->security, previous) == UCN_OK);
    REQUIRE(ucn_i_security_session_get(&node->security, previous, &session) != UCN_OK);
    REQUIRE(ucn_i_persistence_domain_get(node->persistence, node->entries[2].domain, &after) == UCN_OK);
    REQUIRE(!after.pending && after.record_generation == 2U && node->fake.domains[2].witness_generation == 2U &&
        after.current_transaction_id == before.current_transaction_id &&
        memcmp(after.body_digest, before.body_digest, sizeof(after.body_digest)) == 0);
    return 0;
}

static int mixed_native_restart(ucn_i_native_dynamic_t *coordinator, ucn_i_native_capability_t *first,
    native_join_fixture_t *node, ucn_i_security_handle_t joined, const ucn_i_native_join_current_t *renewed,
    uint64_t now, ucn_persistence_domain_view_t *base)
{
    ucn_i_native_routed_t *root = coordinator->root;
    ucn_i_native_reauth_t *reauth = coordinator->reauth[0];
    ucn_i_security_session_view_t session;
    ucn_i_cached_capability_t cached;
    REQUIRE(reauth && now >= renewed->candidate.expires_at_us && now < root->expires_at);
    REQUIRE(ucn_i_persistence_domain_get(node->persistence, node->entries[2].domain, base) == UCN_OK);
    REQUIRE(!base->pending && base->record_generation == 2U && node->fake.domains[2].witness_generation == 2U &&
        renewed->candidate.session_generation == 2U);
    REQUIRE(successor_cap.reference.session_generation == 2U &&
        ucn_i_capability_get(successor_cap.config.capability_owner, &successor_cap.reference, now, &cached) == UCN_ERR_TIMEOUT);
    /* If the normal actor still owns the last submitted Reauth frame, collect
     * its actual driver completion before checking the transition. */
    if (reauth->tx_live) REQUIRE(ucn_i_native_reauth_retire_one(reauth, now) == UCN_OK && !reauth->tx_live);
    if (mixed_deny_second) {
        uint16_t count;
        REQUIRE(mixed_native_still_fenced(coordinator, first, joined) == 0);
        REQUIRE(coordinator->acl_blocked_service[0] == 2U);
        REQUIRE(mixed_native_repair_rules(reauth, renewed, &count) == 0);
        REQUIRE(ucn_i_native_dynamic_repair_acl(coordinator, 0U, mixed_repaired_rules, count, now) == UCN_ERR_TIMEOUT);
        REQUIRE(ucn_i_native_dynamic_commit(coordinator, 0U, now) == UCN_ERR_TIMEOUT);
        REQUIRE(mixed_native_still_fenced(coordinator, first, joined) == 0);
    } else {
        REQUIRE(coordinator->current[0] == &successor_cap && !coordinator->pending[0] &&
            reauth->handed_off && !root->neighbor_fenced[0] &&
            mixed_native_same_session(root->neighbors[0].session, renewed->session));
        REQUIRE(ucn_i_native_dynamic_detach_reauth(coordinator, 0U, now) == UCN_OK);
        REQUIRE(ucn_i_native_routed_fence_session(root, coordinator->native, &node->security, renewed->session, now) == UCN_OK);
        REQUIRE(root->neighbor_fenced[0] && root->endpoint_fenced[0] && root->endpoint_fenced[1] &&
            root->endpoint_generation[0] == 2U && root->endpoint_generation[1] == 2U);
        REQUIRE(ucn_i_security_session_get(&node->security, renewed->session, &session) == UCN_OK &&
            session.phase == UCN_I_SECURITY_SESSION_FENCED);
    }
    return 0;
}

static int mixed_native_peer(bool c_device, native_join_fixture_t *node,
    const ucn_i_native_join_current_t *joined, ucn_i_native_capability_t *first,
    uint64_t now, ucn_link_handle_t link)
{
    const unsigned side = c_device ? 0U : 1U;
    const uint8_t sample[4] = { 'c', '-', '>', 'r' };
    const uint8_t temperature[4] = { 0x09U, 0xe6U, 0x01U, 0xa5U };
    const uint8_t second_sample[4] = { 'c', '=', '>', 'r' };
    mixed_native_delivery_t delivery = {0};
    ucn_i_native_reauth_t *reauth = c_device ? &reauth_device : &reauth_authority;
    native_reauth_fixture_t *product = c_device ? &reauth_device_product : &reauth_authority_product;
    ucn_i_native_dynamic_t *coordinator = &dynamic[side];
    ucn_i_native_routed_t *root = &backend[side];
    ucn_i_native_capability_t *next = &successor_cap;
    ucn_i_native_join_current_t renewed = {0};
    ucn_persistence_domain_view_t fresh_base = {0};
    ucn_i_security_handle_t generation_two = {0};
    ucn_i_native_capability_config_t config;
    uint8_t frame[UCN_ADAPTER_FRAME_BYTES];
    uint8_t old_confirmation[56] = {0};
    /* Cable backlog only: the root drains its old token before the first
     * Reauth RX. Preserve actual ingress order/timestamps across those ticks. */
    struct { uint8_t frame[UCN_ADAPTER_FRAME_BYTES]; size_t size; uint64_t stamp; } inbox[UCN_ADAPTER_RX_SLOT_COUNT];
    size_t inbox_head = 0U, inbox_count = 0U;
    char line[32U + 2U * UCN_PRODUCT_UART_CARRIER_MAX];
    bool renewing = false, staged = false, commit_attempted = false, repaired = false;
    bool fresh_restart = false, abandoning = false;
    uint32_t reopened_native_link = 0U;
    delivery.peer = &joined->candidate.peer;
    delivery.services = mixed_multiple_services && !mixed_msg_m6 ? 2U : 1U;
    REQUIRE(ucn_i_native_capability_retire_one(first, now) == UCN_OK);
    REQUIRE(assemble_dynamic_root_services(side, node, joined, first, now, mixed_native_receive, &delivery,
        mixed_msg_m6 ? 2U : delivery.services) == 0);
    if (mixed_msg_small) { puts("M6_TOO_SMALL"); fflush(stdout); return 0; }
    puts("NATIVE"); fflush(stdout);
    while (fgets(line, (int)sizeof(line), stdin)) {
        uint64_t previous = now;
        size_t size = 0U;
        uint16_t delivered;
        ucn_result_t commit_result = UCN_OK;
        bool quiet;
        if (line[0] == 'B' || line[0] == 'P' || line[0] == 'D' || line[0] == 'F' || line[0] == 'G' ||
            line[0] == 'M' || line[0] == 'X' || line[0] == 'Y') {
            char *cursor;
            REQUIRE(line[1] == ' ');
            now = (uint64_t)strtoull(line + 2U, &cursor, 10);
            REQUIRE(now >= previous && cursor != line + 2U && *cursor == '\n');
            if (line[0] == 'G') {
                REQUIRE(mixed_fresh && commit_attempted && !fresh_restart && inbox_count == 0U);
                REQUIRE(mixed_native_restart(coordinator, first, node, joined->session, &renewed, now, &fresh_base) == 0);
                generation_two = renewed.session;
                next = &successor_peer;
                reauth = &mixed_fresh_reauth;
                product = &mixed_fresh_product;
                fresh_restart = true;
                abandoning = mixed_deny_second;
                staged = false;
                commit_attempted = false;
                puts("RESTARTING");
            } else if (line[0] == 'F') {
                REQUIRE(mixed_recover_second && commit_attempted && !repaired && inbox_count == 0U);
                REQUIRE(mixed_native_repair(coordinator, first, node, joined->session, &renewed, now) == 0);
                repaired = true;
                puts("REPAIRED");
            } else if (line[0] == 'D') {
                REQUIRE(!root->endpoint_fenced[0]);
                REQUIRE(ucn_i_native_route_control_discover(root, joined->candidate.peer.address,
                    49U, now + 10000U) == UCN_ERR_NO_SPACE);
                puts("DISCOVERING");
            } else if (line[0] == 'X' || line[0] == 'Y') {
                bool stale = line[0] == 'X';
                REQUIRE(mixed_msg_m6 && (!stale || (old_confirmation[0] == 1U &&
                    root->endpoints[1].session.session_generation == 2U)));
                REQUIRE(mixed_msg_authenticated_test_packet(node, root, stale ? 1U : 0U,
                    stale ? old_confirmation : temperature,
                    (uint16_t)(stale ? sizeof(old_confirmation) : sizeof(temperature)), now) == 0);
                printf("TESTPACKET ");
                REQUIRE(print_wire(node->captured, node->captured_bytes) == 0);
                node->captured_bytes = 0U;
                puts("");
            } else if (line[0] == 'M') {
                ucn_native_status_t before, after;
                REQUIRE(mixed_msg_m6);
                REQUIRE(ucn_native_status(application[side], &before) == UCN_OK);
                REQUIRE(ucn_publish(application[side], publisher[side], temperature, sizeof(temperature)) == UCN_ERR_ACCESS);
                REQUIRE(ucn_native_status(application[side], &after) == UCN_OK &&
                    before.pending_commands == after.pending_commands && before.pending_events == after.pending_events &&
                    before.accepted == after.accepted);
                puts("UNMATCHED");
            } else if (line[0] == 'P') {
                REQUIRE(!root->endpoint_fenced[0]);
                REQUIRE(ucn_publish(application[side], publisher[side], mixed_msg_m6 ? temperature : sample, sizeof(sample)) == UCN_OK);
                if (mixed_multiple_services && !mixed_msg_m6) {
                    REQUIRE(!root->endpoint_fenced[1]);
                    REQUIRE(ucn_publish(application[side], publisher_second[side], second_sample, sizeof(second_sample)) == UCN_OK);
                }
                puts("PUBLISHED");
            } else {
                REQUIRE(!renewing);
                REQUIRE(ucn_i_native_routed_fence_session(root, application[side], &node->security, joined->session, now) == UCN_OK);
                renewing = true;
                puts("REAUTH");
            }
            fflush(stdout);
            continue;
        }
        REQUIRE(mixed_parse_step(line, &now, frame, sizeof(frame), &size) == 0 && now >= previous);
        if (renewing) {
            ucn_persistence_step_result_t progress;
            REQUIRE(ucn_i_persistence_step(node->persistence, now, 1U, &progress) == UCN_OK);
            if (abandoning) {
                ucn_result_t result = ucn_i_native_dynamic_expire_pending(coordinator, 0U, now);
                REQUIRE(result == UCN_OK || result == UCN_ERR_STATE);
                if (result == UCN_OK) {
                    ucn_i_security_session_view_t retired;
                    REQUIRE(coordinator->current[0] == first && !coordinator->pending[0] && !coordinator->reauth[0]);
                    REQUIRE(ucn_i_security_session_get(&node->security, generation_two, &retired) != UCN_OK);
                    abandoning = false;
                }
            }
            if (!coordinator->reauth[0]) {
                bool drained, adapter_drained;
                REQUIRE(ucn_i_native_routed_session_drained(root, application[side], &node->security,
                    root->neighbors[0].session, &drained) == UCN_OK);
                REQUIRE(ucn_i_native_capability_quiescent(coordinator->current[0], &quiet) == UCN_OK);
                REQUIRE(ucn_i_adapter_obligations_drained(&node->adapter, &adapter_drained) == UCN_OK);
                if (drained && quiet && adapter_drained) {
                    if (mixed_reopen && fresh_restart && reopened_native_link == 0U) {
                        const ucn_link_handle_t old_link = link;
                        ucn_link_event_meta_t event = {0};
                        ucn_rx_meta_t invalidated = {0};
                        const uint8_t unused = 0x61U;
                        event.struct_size = sizeof(event); event.api_version = UCN_API_VERSION;
                        event.new_link_instance = root->neighbors[0].facts.link_generation + 1U;
                        REQUIRE(ucn_i_adapter_link_event(&node->adapter, old_link, UCN_DRIVER_LINK_DOWN, NULL) == UCN_OK);
                        REQUIRE(ucn_i_adapter_link_event(&node->adapter, old_link, UCN_DRIVER_LINK_REOPENED, &event) == UCN_OK);
                        REQUIRE(ucn_i_adapter_link_handle(&node->adapter, node->config.link_index, &link) == UCN_OK);
                        invalidated.struct_size = sizeof(invalidated); invalidated.api_version = UCN_API_VERSION;
                        invalidated.timestamp_us = now; invalidated.sender_discriminator = node->config.physical_peer;
                        REQUIRE(ucn_i_adapter_rx_publish(&node->adapter, old_link, &unused, 1U, &invalidated) == UCN_ERR_STATE);
                        reopened_native_link = event.new_link_instance;
                        REQUIRE(root->neighbor_fenced[0] && root->endpoint_fenced[0] && root->endpoint_fenced[1]);
                    }
                    REQUIRE(mixed_reauth_start(node, reauth, product, c_device, fresh_restart ? 102U : 101U,
                        now, reopened_native_link) == 0);
                    if (fresh_restart) {
                        REQUIRE(reauth->previous.session_generation == 2U &&
                            reauth->base.prior_session_generation == 2U &&
                            reauth->base.expected_record_generation == fresh_base.record_generation &&
                            reauth->base.domain_generation == fresh_base.domain_generation &&
                            reauth->base.next_transaction_id == fresh_base.current_transaction_id + 1U &&
                            memcmp(reauth->base.expected_body_digest, fresh_base.body_digest, sizeof(fresh_base.body_digest)) == 0 &&
                            node->fake.domains[2].witness_generation == 2U);
                    }
                    REQUIRE(ucn_i_native_dynamic_attach_reauth(coordinator, 0U, reauth, now) == UCN_OK);
                }
            }
        }
        if (size) {
            size_t tail = (inbox_head + inbox_count) % UCN_ADAPTER_RX_SLOT_COUNT;
            REQUIRE(inbox_count < UCN_ADAPTER_RX_SLOT_COUNT);
            memcpy(inbox[tail].frame, frame, size);
            inbox[tail].size = size; inbox[tail].stamp = now; ++inbox_count;
        }
        if (inbox_count && (!renewing || (!abandoning && coordinator->reauth[0]))) {
            ucn_rx_meta_t meta = {0};
            meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
            meta.timestamp_us = inbox[inbox_head].stamp; meta.sender_discriminator = node->config.physical_peer;
            REQUIRE(ucn_i_adapter_rx_publish(&node->adapter, link, inbox[inbox_head].frame, inbox[inbox_head].size, &meta) == UCN_OK);
            inbox_head = (inbox_head + 1U) % UCN_ADAPTER_RX_SLOT_COUNT; --inbox_count;
        }
        REQUIRE(ucn_native_step(application[side], now, 4U) == UCN_OK);
        if (coordinator->reauth[0] && !abandoning && !staged &&
            ucn_i_native_reauth_session_current(reauth, now, &renewed) == UCN_OK) {
            ucn_persistence_domain_view_t view;
            uint32_t generation = fresh_restart ? 3U : 2U;
            REQUIRE(ucn_i_persistence_domain_get(node->persistence, node->entries[2].domain, &view) == UCN_OK);
            REQUIRE(!view.pending && view.record_generation == generation &&
                node->fake.domains[2].witness_generation == generation && renewed.candidate.session_generation == generation);
            if (fresh_restart) REQUIRE(view.current_transaction_id == fresh_base.current_transaction_id + 1U &&
                memcmp(view.body_digest, fresh_base.body_digest, sizeof(view.body_digest)) != 0);
            config = coordinator->current[0]->config;
            config.session = renewed.session; config.candidate = renewed.candidate;
            config.link_generation = renewed.candidate.link_generation;
            config.local_record.link.link_instance_generation = config.link_generation;
            config.has_predecessor = 1U; config.predecessor = coordinator->predecessor[0];
            if (config.link_generation == coordinator->current[0]->config.link_generation)
                config.local_record.capability_generation = generation;
            /* The active Root's Route Control and Capability share the same
             * outbound C0 reservation stream, also after a successor handoff. */
            config.counter_context = first->config.counter_context;
            config.deadline_us = now + (mixed_fresh ? 100000U : 500000U);
            if (config.deadline_us > renewed.candidate.expires_at_us) config.deadline_us = renewed.candidate.expires_at_us;
            REQUIRE(ucn_i_native_capability_init(next, &config, now) == UCN_OK);
            REQUIRE(ucn_i_native_dynamic_stage(coordinator, 0U, next, now) == UCN_OK);
            REQUIRE(ucn_i_native_dynamic_commit(coordinator, 0U, now) != UCN_OK);
            staged = true;
        }
        if (staged && !commit_attempted && next->selected_ready && !reauth->tx_live && !root->rx_live) {
            ucn_i_security_session_view_t old;
            ucn_i_security_handle_t previous_session = root->neighbors[0].session;
            uint32_t patch_generation = fresh_restart && !mixed_deny_second ? 3U : 2U;
            commit_result = ucn_i_native_dynamic_commit(coordinator, 0U, now);
            if (mixed_deny_second && !fresh_restart) {
                REQUIRE(commit_result == UCN_ERR_ACCESS);
                REQUIRE(mixed_native_still_fenced(coordinator, first, joined->session) == 0);
            } else {
                REQUIRE(commit_result == UCN_OK && coordinator->current[0] == next &&
                    root->endpoint_generation[0] == patch_generation && !root->endpoint_fenced[0] && !root->neighbor_fenced[0] &&
                    mixed_native_same_session(root->neighbors[0].session, renewed.session) &&
                    mixed_native_same_session(root->endpoints[0].session, renewed.session));
                if (mixed_multiple_services) REQUIRE(root->endpoint_generation[1] == patch_generation && !root->endpoint_fenced[1] &&
                    mixed_native_same_session(root->endpoints[1].session, renewed.session));
                REQUIRE(ucn_i_security_retire_fenced(&node->security, previous_session) == UCN_OK);
                REQUIRE(ucn_i_security_session_get(&node->security, previous_session, &old) != UCN_OK);
                if (fresh_restart) {
                    REQUIRE(ucn_i_security_session_get(&node->security, joined->session, &old) != UCN_OK);
                    REQUIRE(ucn_i_security_session_get(&node->security, generation_two, &old) != UCN_OK);
                    if (mixed_reopen) REQUIRE(reopened_native_link != 0U &&
                        root->neighbors[0].facts.link_generation == reopened_native_link &&
                        root->endpoints[0].facts.link_generation == reopened_native_link &&
                        root->endpoints[1].facts.link_generation == reopened_native_link);
                }
            }
            commit_attempted = true;
        }
        REQUIRE(ucn_subscription_quiescent(application[side], subscription[side], &quiet) == UCN_OK && !quiet);
        if (mixed_multiple_services && !mixed_msg_m6)
            REQUIRE(ucn_subscription_quiescent(application[side], subscription_second[side], &quiet) == UCN_OK && !quiet);
        REQUIRE(ucn_native_dispatch(application[side], now, 4U, &delivered) == UCN_OK);
        if ((mixed_recover_second || (mixed_fresh && mixed_deny_second && !fresh_restart)) && commit_attempted && !repaired) {
            REQUIRE(mixed_native_still_fenced(coordinator, first, joined->session) == 0);
            REQUIRE(delivery.bytes[0] == 0U && delivery.bytes[1] == 0U);
            REQUIRE(node->captured_bytes == 0U || node->captured[0] != 0x61U); /* No C1 TX while fenced. */
        }
        if (fresh_restart && !commit_attempted) {
            REQUIRE(root->neighbor_fenced[0] && root->endpoint_fenced[0] && root->endpoint_fenced[1]);
            REQUIRE(delivery.bytes[0] == 0U && delivery.bytes[1] == 0U);
            REQUIRE(node->captured_bytes == 0U || node->captured[0] != 0x61U);
        }
        if (mixed_multiple_services)
            printf("NSTEP %" PRIu32 " %" PRIu32 " %u ", root->endpoint_generation[0], root->endpoint_generation[1],
                (unsigned)(root->endpoint_fenced[0] | (root->endpoint_fenced[1] << 1U)));
        else printf("NSTEP %" PRIu32 " %u ", root->endpoint_generation[0], (unsigned)root->endpoint_fenced[0]);
        if (mixed_msg_m6 && old_confirmation[0] == 0U && node->captured_bytes == 101U &&
            node->captured[0] == 0x61U && node->captured[7] == 0U && node->captured[8] == 2U &&
            node->captured[13] == 1U && node->captured[14] == 2U)
            memcpy(old_confirmation, node->captured + 13U, sizeof(old_confirmation));
        print_hex(delivery.payload[0], delivery.bytes[0]); putchar(' ');
        if (mixed_multiple_services) { print_hex(delivery.payload[1], delivery.bytes[1]); putchar(' '); }
        REQUIRE(print_wire(node->captured, node->captured_bytes) == 0);
        if (mixed_multiple_services) printf(" %d", (int)commit_result);
        if (mixed_fresh) {
            ucn_persistence_domain_view_t view;
            REQUIRE(ucn_i_persistence_domain_get(node->persistence, node->entries[2].domain, &view) == UCN_OK);
            printf(" %" PRIu64 " %" PRIu64, view.record_generation, node->fake.domains[2].witness_generation);
        }
        if (mixed_reopen) {
            uint32_t generation;
            uint16_t mtu;
            bool ready;
            REQUIRE(ucn_i_adapter_link_snapshot(&node->adapter, node->config.link_index,
                &generation, &mtu, &ready) == UCN_OK && ready);
            printf(" %" PRIu32, generation);
        }
        puts(""); fflush(stdout);
        memset(delivery.bytes, 0, sizeof(delivery.bytes)); node->captured_bytes = 0U;
    }
    return ferror(stdin) ? 1 : 0;
}
#endif
