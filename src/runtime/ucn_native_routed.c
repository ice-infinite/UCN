#include "internal/ucn_native_routed.h"
#include "native/ucn_native_service.h"
#include "internal/ucn_stack.h"
#include "internal/ucn_native_route_control.h"
#include "internal/ucn_checked.h"
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
#include "internal/ucn_native_dynamic.h"
#include "internal/ucn_native_match.h"
#include "internal/ucn_native_routed_reauth.h"
#endif
#include <string.h>
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
static ucn_result_t silent_stop_peer(ucn_i_native_routed_t *,uint16_t,uint64_t);
static bool silent_quiet(ucn_i_native_routed_t *);
static bool silent_drained(const ucn_i_native_routed_t *,uint16_t);
#endif

static uint32_t address_read(const uint8_t *p, uint8_t width)
{
    uint32_t v = 0U;
    while (width--) { v = (v << 8U) | *p++; }
    return v;
}
static bool binding_matches(const ucn_i_route_binding_t *r,
    const ucn_i_security_binding_t *s)
{
    return r->address == s->address && r->generation == s->binding_generation &&
        memcmp(r->principal, s->principal, 16U) == 0;
}
static void binding_copy(ucn_i_route_binding_t *r, const ucn_i_security_binding_t *s)
{
    r->address = s->address; r->generation = s->binding_generation;
    memcpy(r->principal, s->principal, 16U);
}
static bool live(const ucn_i_native_routed_t *b, uint64_t now)
{ return now >= b->now && now < b->expires_at; }
static UCN_I_STACK_PHASE bool gate_idle(const ucn_i_native_routed_t *b)
{
    bool active = true; ucn_i_callback_claim_t claim;
    return ucn_i_callback_gate_view(b->gate, &active, &claim) == UCN_OK && !active;
}
static bool output_safe(const ucn_i_native_routed_t *b, const void *out, size_t n)
{
    uint16_t i;
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if (b->match && ucn_i_ranges_overlap(b->match,sizeof(*b->match),out,n)) return false;
    if (b->dynamic && !ucn_i_native_dynamic_output_safe(b->dynamic,out,n)) return false;
    if (b->reauth && ucn_i_ranges_overlap(b->reauth,sizeof(*b->reauth),out,n)) return false;
#endif
    if (!out || !n || ucn_i_ranges_overlap(b, sizeof(*b), out, n) ||
        ucn_i_ranges_overlap(b->adapter, sizeof(*b->adapter), out, n) ||
        ucn_i_ranges_overlap(b->routes, sizeof(*b->routes), out, n) ||
        (b->control && ucn_i_ranges_overlap(b->control, sizeof(*b->control), out, n)) ||
        ucn_i_ranges_overlap(b->gate, sizeof(*b->gate), out, n)) { return false; }
    for (i = 0U; i < b->endpoint_count; ++i) {
        if (ucn_i_ranges_overlap(b->endpoints[i].security, sizeof(*b->endpoints[i].security), out, n)) { return false; }
    }
    for (i = 0U; i < b->neighbor_count; ++i) {
        if (ucn_i_ranges_overlap(b->neighbors[i].security, sizeof(*b->neighbors[i].security), out, n)) { return false; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
        if ((b->silent_reauth[i] && !ucn_i_native_reauth_output_safe(b->silent_reauth[i],out,n)) ||
            (b->silent_capability[i] && ucn_i_ranges_overlap(b->silent_capability[i],sizeof(*b->silent_capability[i]),out,n))) return false;
#endif
    }
    return true;
}

static UCN_I_STACK_PHASE ucn_result_t endpoint_current(ucn_i_native_routed_t *b, uint16_t slot,
    uint8_t direction, uint64_t now)
{
    const ucn_i_native_endpoint_t *e = &b->endpoints[slot];
    ucn_result_t r;
    if (!live(b, now) || b->endpoint_fenced[slot]) { return UCN_ERR_STATE; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if (b->dynamic) { r=ucn_i_native_dynamic_endpoint(b->dynamic,slot,now); if(r!=UCN_OK) return r; }
#endif
    b->current_facts = e->facts; b->current_facts.now_us = now;
    r = ucn_i_security_c1_context_check(e->security, &e->session, &b->current_facts, e->fingerprint, NULL);
    if (r != UCN_OK) { return r; }
    memset(&b->access, 0, sizeof(b->access));
    b->access.session = e->session; b->access.service_id = e->service;
    b->access.direction = direction; memcpy(b->access.context_fingerprint, e->fingerprint, 16U);
    r = ucn_i_security_authorize(e->security, &b->access, &b->current_facts);
    if (r != UCN_OK) { return r; }
    r = ucn_i_security_session_get(e->security, e->session, &b->session_view);
    if (r != UCN_OK || b->session_view.origin_level + 1U < e->minimum) { return UCN_ERR_SECURITY; }
    return UCN_OK;
}
static ucn_result_t neighbor_current(ucn_i_native_routed_t *b, uint16_t slot,
    uint16_t service, uint16_t opcode, uint8_t direction, size_t bytes)
{
    const ucn_i_native_neighbor_t *n = &b->neighbors[slot];
    uint32_t generation; uint16_t mtu; bool ready;
    ucn_result_t r;
    if (!live(b, b->now) || b->neighbor_fenced[slot]) { return UCN_ERR_STATE; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->silent_admitted_until[slot] && (b->now>=b->silent_admitted_until[slot] ||
       (b->silent_capability[slot] && !b->silent_capability[slot]->selected_ready))) return UCN_ERR_ACCESS;
    if (b->dynamic) { r=ucn_i_native_dynamic_neighbor(b->dynamic,slot,bytes,b->now); if(r!=UCN_OK) return r; }
#endif
    r = ucn_i_adapter_link_snapshot(b->adapter, n->link_slot, &generation, &mtu, &ready);
    if (r != UCN_OK || !ready || generation != n->facts.link_generation) { return UCN_ERR_STATE; }
    if (bytes > mtu) { return UCN_ERR_NO_SPACE; }
    b->current_facts = n->facts; b->current_facts.now_us = b->now;
    r = ucn_i_security_c1_context_check(n->security, &n->session, &b->current_facts, NULL, n->fingerprint);
    if (r != UCN_OK) { return r; }
    memset(&b->access, 0, sizeof(b->access));
    b->access.session = n->session; b->access.service_id = service; b->access.protocol_opcode = opcode;
    b->access.direction = direction;
    memcpy(b->access.context_fingerprint, n->fingerprint, 16U);
    r = ucn_i_security_authorize(n->security, &b->access, &b->current_facts);
    if (r != UCN_OK) { return r; }
    r = ucn_i_security_session_get(n->security, n->session, &b->session_view);
    if (r != UCN_OK || b->session_view.hop_profile != UCN_I_HOP_PROFILE_H1) { return UCN_ERR_SECURITY; }
    return UCN_OK;
}
static ucn_result_t route_next(ucn_i_native_routed_t *b,
    const ucn_i_route_domain_t *d, size_t bytes, uint16_t *neighbor)
{
    const ucn_i_route_link_ref_t *link;
    uint16_t i, mtu; ucn_result_t r;
    memset(&b->route_key, 0, sizeof(b->route_key));
    b->route_key.now_us = b->now; b->route_key.realm = d->realm;
    b->route_key.source_address = d->origin.address; b->route_key.source_binding_generation = d->origin.generation;
    b->route_key.destination_address = d->destination.address; b->route_key.destination_binding_generation = d->destination.generation;
    r = ucn_i_route_forward_resolve(b->routes, &b->route_key, &b->resolved);
    if (r != UCN_OK) { return r; }
    if (b->resolved.kind == UCN_I_ROUTE_RESOLVED_STATIC) {
        if (memcmp(&b->resolved.static_route.destination, &d->destination, sizeof(d->destination)) != 0) { return UCN_ERR_ACCESS; }
        link = &b->resolved.static_route.next_hop; mtu = b->resolved.static_route.path_frame_mtu;
    } else {
        if (memcmp(&b->resolved.dynamic.domain, d, sizeof(*d)) != 0) { return UCN_ERR_ACCESS; }
        link = &b->resolved.dynamic.next_hop; mtu = b->resolved.dynamic.path_frame_mtu;
    }
    if (bytes > mtu || bytes > link->frame_mtu) { return UCN_ERR_NO_SPACE; }
    for (i = 0U; i < b->neighbor_count; ++i) {
        const ucn_i_native_neighbor_t *n = &b->neighbors[i];
        /* Existing Route Owner uses positive logical Link IDs; this assembly
         * contract maps id = Adapter slot + 1, with a dedicated physical Link. */
        if (link->link_id == n->link_slot + 1U && link->link_generation == n->facts.link_generation &&
            binding_matches(&link->peer, &n->facts.peer) &&
            (link->capability_bits & n->capability_bits) == n->capability_bits) {
            *neighbor = i; return UCN_OK;
        }
    }
    return UCN_ERR_NOT_FOUND;
}
static ucn_result_t local_view(void *ctx, ucn_node_view_t *out)
{
    ucn_i_native_routed_t *b = ctx;
    if (!output_safe(b, out, sizeof(*out))) { return UCN_ERR_ARGUMENT; }
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
    memset(out, 0, sizeof(*out)); out->local_address = b->local.address;
    out->local_binding_generation = b->local.binding_generation; out->lifecycle = b->lifecycle;
    return UCN_OK;
}
static ucn_result_t binding(void *ctx, uint32_t address, ucn_native_source_t *out)
{
    ucn_i_native_routed_t *b = ctx; uint16_t i;
    if (!output_safe(b, out, sizeof(*out))) { return UCN_ERR_ARGUMENT; }
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
    if (address == b->local.address) { *out = b->local; return UCN_OK; }
    for (i = 0U; i < b->endpoint_count; ++i) {
        if (b->endpoints[i].source.address == address) { *out = b->endpoints[i].source; return UCN_OK; }
    }
    return UCN_ERR_NOT_FOUND;
}
static ucn_result_t preflight(void *ctx, const ucn_native_channel_t *c)
{
    const ucn_i_native_routed_t *b = ctx; uint16_t i; bool matched = false;
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
    if (!c || c->payload_bytes > UCN_NATIVE_PAYLOAD_BYTES ||
        (c->security_minimum != UCN_NATIVE_ORIGIN_AUTH && c->security_minimum != UCN_NATIVE_ENCRYPTED)) { return UCN_ERR_UNSUPPORTED; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->match_required && (!b->match || !ucn_i_match_channel(b,c))) return UCN_ERR_ACCESS;
#endif
    for (i = 0U; i < b->endpoint_count; ++i) {
        if (b->endpoints[i].service == c->service_id) {
            ucn_i_security_session_view_t view;
            if (ucn_i_security_session_get(b->endpoints[i].security, b->endpoints[i].session, &view) != UCN_OK ||
                view.origin_level + 1U < c->security_minimum) { return UCN_ERR_UNSUPPORTED; }
            matched = true;
        }
    }
    if (!matched) { return UCN_ERR_UNSUPPORTED; }
    if (9U + 2U * b->width + 32U + c->payload_bytes > UCN_ADAPTER_FRAME_BYTES) { return UCN_ERR_NO_SPACE; }
    return UCN_OK;
}
static ucn_result_t start(void *ctx, uint64_t now)
{
    ucn_i_native_routed_t *b = ctx; ucn_result_t r;
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
    if (b->lifecycle != UCN_LIFECYCLE_INITIALIZED || !live(b, now)) { return UCN_ERR_STATE; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->match_required) { if(!b->match) return UCN_ERR_STATE; r=ucn_i_match_start(b,now); if(r!=UCN_OK) return r; }
#endif
    r = ucn_i_adapter_set_rx_enabled(b->adapter, true);
    if (r == UCN_OK) { b->now = now; b->lifecycle = UCN_LIFECYCLE_RUNNING; }
    return r;
}
static ucn_result_t validate(void *ctx, const ucn_native_scope_t *scope,
    const ucn_native_source_t *source, uint16_t service, uint8_t minimum,
    uint64_t now, uint8_t principal[16])
{
    ucn_i_native_routed_t *b = ctx; uint16_t i; ucn_result_t r;
    if (!scope || !source || !output_safe(b, principal, 16U) ||
        ucn_i_ranges_overlap(scope, sizeof(*scope), principal, 16U) ||
        ucn_i_ranges_overlap(source, sizeof(*source), principal, 16U)) { return UCN_ERR_ARGUMENT; }
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
    if (b->lifecycle != UCN_LIFECYCLE_RUNNING || !live(b, now) || scope->reserved_zero ||
        (minimum != UCN_NATIVE_ORIGIN_AUTH && minimum != UCN_NATIVE_ENCRYPTED)) { return UCN_ERR_ACCESS; }
    if (!scope->instance && !scope->slot && !scope->generation) {
        if (memcmp(source, &b->local, sizeof(*source)) != 0) { return UCN_ERR_ACCESS; }
        for (i = 0U; i < b->endpoint_count; ++i) {
            if (b->endpoints[i].service == service && endpoint_current(b, i, UCN_I_SECURITY_ACCESS_OUTBOUND, now) == UCN_OK &&
                b->session_view.origin_level + 1U >= minimum) {
                memset(principal, 0, 16U); return UCN_OK;
            }
        }
        return UCN_ERR_ACCESS;
    }
    if (scope->instance != b->instance || !scope->slot || scope->slot > b->endpoint_count) { return UCN_ERR_ACCESS; }
    i = (uint16_t)(scope->slot - 1U);
    if (scope->generation != b->endpoint_generation[i]) { return UCN_ERR_ACCESS; }
    if (service != b->endpoints[i].service || memcmp(source, &b->endpoints[i].source, sizeof(*source)) != 0) { return UCN_ERR_ACCESS; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    /* Callback revalidation has a scope but no body. Real RX always supplies
     * its exact length, including zero; it must never act like this sentinel. */
    if(b->match && !ucn_i_match_data_ok(b,i,false,now,SIZE_MAX)) return UCN_ERR_ACCESS;
#endif
    r = endpoint_current(b, i, UCN_I_SECURITY_ACCESS_INBOUND, now);
    if (r != UCN_OK) { return r; }
    if (b->session_view.origin_level + 1U < minimum) { return UCN_ERR_SECURITY; }
    memcpy(principal, b->current_facts.peer.principal, 16U); return UCN_OK;
}
static ucn_result_t physical(ucn_i_native_routed_t *b, bool cancel)
{
    ucn_result_t r, end;
    b->open_work.callback.owner_instance = b->instance; b->open_work.callback.operation_id = b->tx.generation;
    b->open_work.callback.operation_generation = 1U; b->open_work.callback.operation_kind = cancel ? 0x0713U : 0x0712U;
    r = ucn_i_callback_gate_enter(b->gate, &b->open_work.callback);
    if (r != UCN_OK) { return r; }
    r = cancel ? ucn_i_adapter_tx_cancel(b->adapter, &b->tx) :
        ucn_i_adapter_tx_submit_ref(b->adapter, &b->tx, b->frame, b->frame_bytes, &b->tx_view);
    end = ucn_i_callback_gate_leave(b->gate, &b->open_work.callback);
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(!cancel && r==UCN_OK && b->match && b->match->holder_kind==1 && b->tx_endpoint!=UINT16_MAX &&
        (b->tx_view.state==UCN_I_ADAPTER_TX_SUBMITTED || b->tx_view.state==UCN_I_ADAPTER_TX_COMPLETED))
        b->match->relations[b->match->holder].tx.sent=1;
#endif
    if (end != UCN_OK) { b->lifecycle = UCN_LIFECYCLE_FAULT; return end; }
    return r;
}
static void retire(ucn_i_native_routed_t *b, bool preserve)
{
    if (ucn_i_adapter_tx_retire(b->adapter, &b->tx) == UCN_OK) {
        b->tx_live = 0U;
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
        if (b->reauth_tx) {
            b->reauth_tx_result = b->tx_view.state == UCN_I_ADAPTER_TX_COMPLETED &&
                b->tx_view.terminal_result == UCN_OK ? UCN_I_REAUTH_TX_SUCCESS : UCN_I_REAUTH_TX_FAILED;
            b->reauth_tx = 0U;
            preserve = false;
        }
#endif
        if (!preserve) { b->tx_prepared = 0U; b->frame_bytes = 0U; }
    }
}
static ucn_result_t stop(void *ctx)
{
    ucn_i_native_routed_t *b = ctx;
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if (b->reauth_tx && !b->tx_live) {
        b->reauth_tx = 0U; b->reauth_tx_result = UCN_I_REAUTH_TX_FAILED;
    }
#endif
    b->lifecycle = UCN_LIFECYCLE_STOPPING; b->tx_prepared = 0U; b->rx_ready = 0U; b->tx_pending = 0U;
    return ucn_i_adapter_set_rx_enabled(b->adapter, false);
}
static UCN_I_STACK_PHASE bool tx_current(ucn_i_native_routed_t *b)
{
    uint16_t next;
    if (b->lifecycle != UCN_LIFECYCLE_RUNNING || b->now >= b->tx_deadline || !live(b, b->now)) { return false; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if (b->reauth_tx && b->tx_opcode && ucn_i_routed_reauth_carrier_current(b->reauth,b->now)!=UCN_OK) return false;
    if(b->match && !ucn_i_match_holder_ok(b)) return false;
#endif
    if (b->tx_endpoint != UINT16_MAX && endpoint_current(b, b->tx_endpoint, UCN_I_SECURITY_ACCESS_OUTBOUND, b->now) != UCN_OK) { return false; }
    if (route_next(b, &b->tx_domain, b->frame_bytes, &next) != UCN_OK || next != b->tx_neighbor) { return false; }
    return neighbor_current(b, next, b->tx_service, b->tx_opcode, UCN_I_SECURITY_ACCESS_OUTBOUND, b->frame_bytes) == UCN_OK;
}
static UCN_I_STACK_PHASE ucn_result_t tx_progress(ucn_i_native_routed_t *b)
{
    ucn_result_t r;
    if (b->tx_live) {
        r = ucn_i_adapter_tx_view(b->adapter, &b->tx, &b->tx_view);
        if (r != UCN_OK) { return r; }
        if (b->tx_view.state == UCN_I_ADAPTER_TX_COMPLETED || b->tx_view.state == UCN_I_ADAPTER_TX_CANCELLED) { retire(b, false); }
        else if (!b->tx_prepared || !tx_current(b)) {
            b->tx_prepared = 0U;
            if (physical(b, true) == UCN_OK) { retire(b, false); }
        } else if (b->tx_view.state == UCN_I_ADAPTER_TX_NOT_SUBMITTED) { retire(b, true); }
        else if (b->tx_view.state == UCN_I_ADAPTER_TX_RESERVED) { (void)physical(b, false); }
    }
    if (!b->tx_live && b->tx_prepared) {
        const ucn_i_native_neighbor_t *n = &b->neighbors[b->tx_neighbor];
        if (!tx_current(b)) {
            b->tx_prepared = 0U;
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
            if (b->reauth_tx) { b->reauth_tx = 0U; b->reauth_tx_result = UCN_I_REAUTH_TX_FAILED; }
#endif
            return UCN_OK;
        }
        r = ucn_i_adapter_tx_reserve(b->adapter, n->link_slot, n->facts.link_generation, 0U, &b->tx);
        if (r == UCN_OK) { b->tx_live = 1U; (void)physical(b, false); }
        else if (r != UCN_ERR_NO_SPACE && r != UCN_ERR_STATE) { return r; }
    }
    return UCN_OK;
}
static UCN_I_STACK_PHASE ucn_result_t protect_business(ucn_i_native_routed_t *b);
static UCN_I_STACK_PHASE void protect_forward(ucn_i_native_routed_t *b);
static UCN_I_STACK_PHASE ucn_result_t drain(ucn_i_native_routed_t *b, uint16_t budget)
{
    ucn_result_t r; uint16_t i; bool quiet = false;
    r = ucn_i_adapter_set_rx_enabled(b->adapter, false);
    if (r != UCN_OK) { return r; }
    for (i = 0U; i < budget; ++i) {
        if (!b->rx_live) {
            r = ucn_i_adapter_rx_claim(b->adapter, &b->rx);
            if (r == UCN_ERR_NOT_FOUND) { break; }
            if (r != UCN_OK) { return r; }
            b->rx_live = 1U;
        }
        r = ucn_i_adapter_rx_retire(b->adapter, &b->rx.token);
        if (r != UCN_OK) { return r; }
        b->rx_live = 0U; b->rx_ready = 0U;
    }
    if (!b->tx_live && ucn_i_native_route_control_quiet(b) &&
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
        (!b->dynamic || ucn_i_native_dynamic_quiet(b->dynamic)) &&
        (!b->reauth || (!b->reauth->work && (!b->reauth->active || b->reauth->installed))) &&
        silent_quiet(b) &&
#endif
        ucn_i_adapter_quiescent(b->adapter, &quiet) == UCN_OK && quiet) { b->lifecycle = UCN_LIFECYCLE_QUIESCENT; }
    return UCN_OK;
}
static ucn_result_t step(void *ctx, uint64_t now, uint16_t budget)
{
    ucn_i_native_routed_t *b = ctx; ucn_result_t r;
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
    if (!budget || now < b->now) { return UCN_ERR_STATE; }
    b->now = now;
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->dynamic) { r=ucn_i_native_dynamic_step(b->dynamic); if(r!=UCN_OK) return r; }
    if(b->lifecycle==UCN_LIFECYCLE_STOPPING && b->neighbor_count) {
        uint16_t slot=b->silent_stop_cursor;
        b->silent_stop_cursor=(uint16_t)((slot+1U)%b->neighbor_count);
        r=silent_stop_peer(b,slot,now); if(r!=UCN_OK) return r;
    }
    if(b->match && b->lifecycle==UCN_LIFECYCLE_RUNNING) ucn_i_match_refresh(b);
    /* Stage outside the facade step, then authenticate/send in the normal
     * scheduler. The Origin coordinator and Hop security do not share a stack. */
    if (b->tx_pending == 3U) {
        b->tx_pending = 0U;
        if (tx_current(b)) protect_forward(b);
        if (!b->tx_prepared) { b->reauth_tx = 0U; b->reauth_tx_result = UCN_I_REAUTH_TX_FAILED; }
    } else
#endif
    if (b->tx_pending) {
        b->tx_pending = 0U;
        if (tx_current(b) && endpoint_current(b, b->tx_endpoint, UCN_I_SECURITY_ACCESS_OUTBOUND, now) == UCN_OK) {
            if (protect_business(b) == UCN_OK) { protect_forward(b); }
        }
    }
    r = tx_progress(b);
    if (r != UCN_OK) { return r; }
    if (b->control) {
        ucn_i_native_route_control_dispatch(b);
        ucn_i_native_route_control_prepare(b);
        ucn_i_native_route_control_drive(b);
        ucn_i_native_route_control_discovery_step(b);
        ucn_i_native_route_control_receipt_step(b);
        r = ucn_i_native_route_control_step(b); if (r != UCN_OK) { return r; }
    }
    if (b->lifecycle == UCN_LIFECYCLE_STOPPING) {
        r = drain(b, budget); if (r != UCN_OK) { return r; }
    }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->match && b->lifecycle==UCN_LIFECYCLE_RUNNING) ucn_i_match_drive(b);
#endif
    return b->lifecycle == UCN_LIFECYCLE_FAULT ? UCN_ERR_STATE : UCN_OK;
}
static UCN_I_STACK_PHASE ucn_result_t protect_business(ucn_i_native_routed_t *b)
{
    const ucn_i_native_endpoint_t *e = &b->endpoints[b->tx_endpoint];
    ucn_result_t r;
    r = ucn_i_security_tx_reserve(e->security, &b->access, &b->current_facts, &b->origin_tx);
    if (r != UCN_OK) { return r; }
    memset(&b->open_work.material, 0, sizeof(b->open_work.material)); b->open_work.material.session = e->session; b->open_work.material.facts = b->current_facts;
    b->open_work.material.payload_bytes = b->tx_payload_bytes; b->open_work.material.source_address = b->local.address;
    b->open_work.material.destination_address = b->tx_domain.destination.address; b->open_work.material.origin_sequence = b->origin_tx.origin_sequence;
    b->open_work.material.service_id = b->tx_service; b->open_work.material.direction = UCN_I_SECURITY_ACCESS_OUTBOUND;
    b->open_work.material.common_header[0] = 0x61U; b->open_work.material.common_header[1] = (uint8_t)(b->tx_traffic_class << 6U);
    b->open_work.material.common_header[2] = (uint8_t)((b->session_view.origin_level << 6U) | b->hop_limit);
    r = ucn_i_security_c1_seal_layer(true, e->security, b->origin_tx, &b->open_work.material, b->frame,
        &b->workspace, b->origin, sizeof(b->origin), &b->origin_bytes);
    if (r != UCN_OK) { (void)ucn_i_security_tx_abort(e->security, b->origin_tx); return r; }
    return UCN_OK;
}
static ucn_result_t send(void *ctx, const ucn_native_channel_t *c,
    ucn_native_target_t target, const uint8_t *payload, uint64_t now, uint64_t deadline)
{
    ucn_i_native_routed_t *b = ctx; uint16_t i, next; ucn_result_t r;
    const ucn_i_native_endpoint_t *e;
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
    if (!c || !payload || ucn_i_ranges_overlap(b, sizeof(*b), payload, c->payload_bytes) ||
        ucn_i_ranges_overlap(b, sizeof(*b), c, sizeof(*c)) ||
        (b->control && (ucn_i_ranges_overlap(b->control, sizeof(*b->control), payload, c->payload_bytes) ||
            ucn_i_ranges_overlap(b->control, sizeof(*b->control), c, sizeof(*c))))) { return UCN_ERR_ARGUMENT; }
    if (b->lifecycle != UCN_LIFECYCLE_RUNNING || !live(b, now) || now >= deadline) { return UCN_ERR_STATE; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->match && (ucn_i_ranges_overlap(b->match,sizeof(*b->match),c,sizeof(*c)) ||
        ucn_i_ranges_overlap(b->match,sizeof(*b->match),payload,c->payload_bytes))) return UCN_ERR_ARGUMENT;
#endif
    if (b->tx_live || b->tx_prepared || b->tx_pending) { return UCN_ERR_NO_SPACE; }
    r = preflight(b, c); if (r != UCN_OK) { return r; }
    for (i = 0U; i < b->endpoint_count; ++i) {
        if (b->endpoints[i].source.address == target.address && b->endpoints[i].source.binding_generation == target.binding_generation &&
            b->endpoints[i].service == c->service_id) { break; }
    }
    if (i == b->endpoint_count) { return UCN_ERR_ACCESS; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->match) {
        if(!ucn_i_match_data_ok(b,i,true,now,c->payload_bytes)) return UCN_ERR_ACCESS;
        r=ucn_i_match_command_current(b->match,i,payload); if(r!=UCN_OK) return r;
    }
#endif
    b->now = now; e = &b->endpoints[i];
    r = endpoint_current(b, i, UCN_I_SECURITY_ACCESS_OUTBOUND, now); if (r != UCN_OK) { return r; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->dynamic) { r=ucn_i_native_dynamic_message(b->dynamic,i,c->payload_bytes,now,payload); if(r!=UCN_OK) return r; }
#endif
    if (b->session_view.origin_level + 1U < c->security_minimum) { return UCN_ERR_SECURITY; }
    memset(&b->domain, 0, sizeof(b->domain)); binding_copy(&b->domain.origin, &e->facts.local);
    binding_copy(&b->domain.destination, &e->facts.peer); b->domain.realm = e->security->realm_id;
    /* Route scope belongs to Route Owner, not the final business Session. */
    b->domain.origin_session_generation = b->routes->local_session_generation;
    r = route_next(b, &b->domain, 9U + 2U * b->width + 32U + c->payload_bytes, &next);
    if (r == UCN_ERR_NOT_FOUND && b->control) {
        return ucn_i_native_route_control_discover(b, target.address,
            (uint16_t)(9U + 2U * b->width + 32U + c->payload_bytes), deadline);
    }
    if (r != UCN_OK) { return r; }
    r = neighbor_current(b, next, c->service_id, 0U, UCN_I_SECURITY_ACCESS_OUTBOUND, 9U + 2U * b->width + 32U + c->payload_bytes);
    if (r != UCN_OK) { return r; }
    r = endpoint_current(b, i, UCN_I_SECURITY_ACCESS_OUTBOUND, now); if (r != UCN_OK) { return r; }
    /* Stage selected metadata without admitting a physical obligation. The
     * prepared flag remains clear until Origin and Hop protection both pass. */
    b->tx_neighbor = next; b->tx_endpoint = i; b->tx_service = c->service_id; b->tx_opcode = 0U;
    b->tx_domain = b->domain; b->tx_deadline = deadline;
    b->tx_payload_bytes = c->payload_bytes; b->tx_traffic_class = c->traffic_class;
    b->frame_bytes = 9U + 2U * b->width + 32U + c->payload_bytes;
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->match) b->match->holder_kind=0;
#endif
    memcpy(b->frame, payload, c->payload_bytes); b->tx_pending = 1U;
    return UCN_OK;
}

static UCN_I_STACK_PHASE ucn_result_t receive_endpoint(ucn_i_native_routed_t *b, uint32_t source, uint16_t service)
{
    uint16_t i; const ucn_i_native_endpoint_t *e; ucn_result_t r;
    for (i = 0U; i < b->endpoint_count; ++i) {
        if (b->endpoints[i].source.address == source && b->endpoints[i].service == service) { break; }
    }
    if (i == b->endpoint_count) { return UCN_ERR_ACCESS; }
    e = &b->endpoints[i];
    r = endpoint_current(b, i, UCN_I_SECURITY_ACCESS_INBOUND, b->now); if (r != UCN_OK) { return r; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->dynamic) { r=ucn_i_native_dynamic_message(b->dynamic,i,b->rx.frame_bytes-9U-2U*b->width-32U,b->now,NULL); if(r!=UCN_OK) return r; }
#endif
    memset(&b->open_work.open, 0, sizeof(b->open_work.open));
    b->open_work.open.session = e->session; b->open_work.open.facts = &b->current_facts;
    b->open_work.open.access = &b->access; b->open_work.open.packet = b->rx.frame;
    b->open_work.open.packet_bytes = b->rx.frame_bytes - 16U;
    b->open_work.open.plaintext_output = b->plaintext; b->open_work.open.plaintext_capacity = sizeof(b->plaintext);
    b->open_work.open.plaintext_bytes = &b->plaintext_bytes; b->open_work.open.replay_out = &b->origin_replay;
    b->open_work.open.origin_only = 1U;
    r = ucn_i_security_c1_open_borrowed(e->security, &b->open_work.open, &b->workspace);
    if (r != UCN_OK) { return r; }
    r = ucn_i_security_replay_commit(e->security, &b->origin_replay, &b->current_facts);
    if (r != UCN_OK) { (void)ucn_i_security_replay_abort(e->security, &b->origin_replay); return r; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->match && (ucn_i_match_receive(b,i) || !ucn_i_match_data_ok(b,i,false,b->now,b->plaintext_bytes))) return UCN_ERR_ACCESS;
#endif
    memset(&b->received, 0, sizeof(b->received)); b->received.source = e->source;
    b->received.scope.instance = b->instance; b->received.scope.generation = b->endpoint_generation[i]; b->received.scope.slot = (uint16_t)(i + 1U);
    b->received.receive_time_us = b->rx.meta.timestamp_us;
    b->received.origin_sequence = address_read(b->rx.frame + 5U + 2U * b->width, 4U);
    b->received.service_id = service; b->received.payload_bytes = (uint16_t)b->plaintext_bytes;
    b->received.traffic_class = b->rx.frame[1] >> 6U; b->received.protection = (uint8_t)((b->rx.frame[2] >> 6U) + 1U);
    b->rx_ready = 1U; return UCN_OK;
}
static UCN_I_STACK_PHASE ucn_result_t receive_forward(ucn_i_native_routed_t *b, uint32_t source, uint32_t dest, uint16_t service)
{
    uint16_t i, next; ucn_result_t r;
    if ((b->rx.frame[2] & 0x3FU) <= 1U || b->tx_live || b->tx_prepared || b->tx_pending) { return UCN_ERR_STATE; }
    for (i = 0U; i < b->forward_count; ++i) {
        if (b->forward_domains[i].origin.address == source && b->forward_domains[i].destination.address == dest) { break; }
    }
    if (i == b->forward_count) { return UCN_ERR_NOT_FOUND; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if (b->rx_opcode) {
        const unsigned from=(b->rx_opcode-UCN_I_ROUTED_REAUTH_FIRST_OPCODE)&1U;
        if (!binding_matches(&b->forward_domains[i].origin,&b->reauth_pair[from]) ||
            !binding_matches(&b->forward_domains[i].destination,&b->reauth_pair[1U-from])) return UCN_ERR_ACCESS;
    }
#endif
    r = route_next(b, &b->forward_domains[i], b->rx.frame_bytes, &next); if (r != UCN_OK) { return r; }
    r = neighbor_current(b, next, service, b->rx_opcode, UCN_I_SECURITY_ACCESS_OUTBOUND, b->rx.frame_bytes); if (r != UCN_OK) { return r; }
    if (b->rx.meta.timestamp_us > UINT64_MAX - b->relay_lifetime || b->now >= b->rx.meta.timestamp_us + b->relay_lifetime) { return UCN_ERR_STATE; }
    b->origin_bytes = b->rx.frame_bytes - 16U; memcpy(b->origin, b->rx.frame, b->origin_bytes);
    b->origin[2] = (uint8_t)(b->origin[2] - 1U);
    b->tx_neighbor = next; b->tx_endpoint = UINT16_MAX; b->tx_service = service;
    b->tx_opcode = b->rx_opcode;
    b->tx_domain = b->forward_domains[i]; b->tx_deadline = b->rx.meta.timestamp_us + b->relay_lifetime;
    b->tx_pending = 2U; return UCN_OK;
}
static UCN_I_STACK_PHASE void protect_forward(ucn_i_native_routed_t *b)
{
    const ucn_i_native_neighbor_t *n = &b->neighbors[b->tx_neighbor];
    ucn_result_t result;
    b->tx_pending = 0U;
    if (neighbor_current(b, b->tx_neighbor, b->tx_service, b->tx_opcode, UCN_I_SECURITY_ACCESS_OUTBOUND,
        b->origin_bytes + 16U) != UCN_OK) { return; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if (b->tx_opcode) {
        result = ucn_i_security_c1_origin_control_wrap(n->security, n->session, &b->current_facts,
            b->reauth_service, b->origin, b->origin_bytes, &b->workspace, b->frame, sizeof(b->frame), &b->frame_bytes);
    } else
#endif
    result = ucn_i_security_c1_hop_wrap(n->security, n->session, &b->current_facts,
        b->origin, b->origin_bytes, &b->workspace, b->frame, sizeof(b->frame), &b->frame_bytes);
    if (result == UCN_OK) {
        b->tx_prepared = 1U;
    }
}
static UCN_I_STACK_PHASE ucn_result_t receive(ucn_i_native_routed_t *b)
{
    uint16_t i, service, opcode=0U; uint32_t source, dest; ucn_result_t r; const ucn_i_native_neighbor_t *n;
    if (!live(b, b->now) || b->rx.meta.timestamp_us > b->now ||
        b->rx.frame_bytes < 9U + 2U * b->width + 32U || b->rx.frame[0] != 0x61U) { return UCN_ERR_MALFORMED; }
    for (i = 0U; i < b->neighbor_count; ++i) {
        if (b->neighbors[i].link_slot == b->rx.link_slot && b->neighbors[i].facts.link_generation == b->rx.link_instance_generation &&
            b->neighbors[i].sender_discriminator == b->rx.meta.sender_discriminator) { break; }
    }
    if (i == b->neighbor_count) { return UCN_ERR_ACCESS; }
    service = (uint16_t)address_read(b->rx.frame + 3U + 2U * b->width, 2U);
    source = address_read(b->rx.frame + 3U, b->width); dest = address_read(b->rx.frame + 3U + b->width, b->width);
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if (b->reauth_service && service==b->reauth_service) {
        unsigned from;
        if (b->rx.frame[1]!=0x85U && b->rx.frame[1]!=0x89U) return UCN_ERR_MALFORMED;
        opcode=(uint16_t)address_read(b->rx.frame + 9U + 2U*b->width,2U);
        if (opcode<UCN_I_ROUTED_REAUTH_FIRST_OPCODE || opcode>UCN_I_ROUTED_REAUTH_FIRST_OPCODE+3U)
            return UCN_ERR_MALFORMED;
        from=(opcode-UCN_I_ROUTED_REAUTH_FIRST_OPCODE)&1U;
        if(source!=b->reauth_pair[from].address || dest!=b->reauth_pair[1U-from].address) return UCN_ERR_ACCESS;
    } else
#endif
    if ((b->rx.frame[1] & 0x3FU) != 0U) return UCN_ERR_MALFORMED;
    r = neighbor_current(b, i, service, opcode, UCN_I_SECURITY_ACCESS_INBOUND, b->rx.frame_bytes);
    if (r != UCN_OK) { return r; }
    n = &b->neighbors[i];
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if (opcode) {
        r=ucn_i_security_c1_origin_control_open(n->security, n->session, &b->current_facts,
            b->reauth_service,b->rx.frame,b->rx.frame_bytes,&b->workspace,&b->hop_replay);
    } else
#endif
    r = ucn_i_security_c1_hop_open(n->security, n->session, &b->current_facts,
        b->rx.frame, b->rx.frame_bytes, &b->workspace, &b->hop_replay);
    if (r != UCN_OK) { return r; }
    r = ucn_i_security_hop_replay_commit(n->security, &b->hop_replay, &b->current_facts);
    if (r != UCN_OK) { (void)ucn_i_security_hop_replay_abort(n->security, &b->hop_replay); return r; }
    b->rx_source = source; b->rx_service = service; b->rx_opcode = opcode;
    b->rx_endpoint_pending = dest == b->local.address ? (opcode ? 3U : 1U) : 2U;
    return UCN_OK;
}
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
static UCN_I_STACK_PHASE ucn_result_t silent_receive(ucn_i_native_routed_t *b)
{
    ucn_i_c0_frame_t f;
    for(uint16_t i=0;i<b->neighbor_count;i++) {
        const ucn_i_native_neighbor_t *n=&b->neighbors[i];
        if(!b->silent_reauth[i] || n->link_slot!=b->rx.link_slot || n->sender_discriminator!=b->rx.meta.sender_discriminator) continue;
        if(ucn_i_c0_decode(b->rx.frame,b->rx.frame_bytes,b->width,UCN_I_CONTROL_H0,&f)==UCN_OK &&
           ((f.opcode>=0x10U && f.opcode<=0x14U) || f.opcode==UCN_I_OPCODE_PEER_RESTART_WAKE))
            return ucn_i_native_reauth_receive_claimed(b->silent_reauth[i],&b->rx,b->now);
        if(b->silent_capability[i] && ucn_i_c0_decode(b->rx.frame,b->rx.frame_bytes,b->width,UCN_I_CONTROL_H1,&f)==UCN_OK &&
           f.opcode>=0x101U && f.opcode<=0x108U) return ucn_i_native_capability_receive_claimed(b->silent_capability[i],&b->rx,b->now);
        return UCN_ERR_NOT_FOUND;
    }
    return UCN_ERR_NOT_FOUND;
}
#endif
static ucn_result_t poll(void *ctx, ucn_native_backend_message_t *out, uint8_t *payload, size_t cap)
{
    ucn_i_native_routed_t *b = ctx; ucn_result_t r;
    if (!output_safe(b, out, sizeof(*out)) || !output_safe(b, payload, cap) || cap < UCN_NATIVE_PAYLOAD_BYTES ||
        ucn_i_ranges_overlap(out, sizeof(*out), payload, cap)) { return UCN_ERR_ARGUMENT; }
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
    if (b->lifecycle != UCN_LIFECYCLE_RUNNING) { return UCN_ERR_STATE; }
    if (!b->rx_live) {
        r = ucn_i_adapter_rx_claim(b->adapter, &b->rx); if (r != UCN_OK) { return r; }
        b->rx_live = 1U; b->rx_ready = 0U; b->rx_endpoint_pending = 0U;
        if (b->rx.frame_bytes && b->rx.frame[0] == 0x60U) {
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
            r=b->dynamic?ucn_i_native_dynamic_receive(b->dynamic):silent_receive(b);
            if(r==UCN_ERR_NOT_FOUND && b->control)
#else
            if(b->control)
#endif
            {
            if (ucn_i_native_route_control_receive_context(b) == UCN_OK) {
                if (ucn_i_native_route_control_receive(b) == UCN_OK) {
                    (void)ucn_i_native_route_control_receive_finish(b);
                }
            }
            }
        } else { (void)receive(b); }
        if (b->rx_endpoint_pending) {
            if (b->rx_endpoint_pending == 1U) { (void)receive_endpoint(b, b->rx_source, b->rx_service); }
            else if (b->rx_endpoint_pending == 2U) { (void)receive_forward(b, b->rx_source, address_read(b->rx.frame + 3U + b->width, b->width), b->rx_service); }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
            else if (b->reauth) {
                const size_t header=9U+2U*b->width;
                ucn_i_routed_reauth_take_carrier(b->reauth,b->rx_source,b->rx.frame+header,b->rx.frame_bytes-header-16U);
            }
#endif
            b->rx_endpoint_pending = 0U;
        }
        if (b->tx_pending == 2U) { protect_forward(b); }
        if (b->tx_prepared && !b->tx_live) { (void)tx_progress(b); }
    }
    r = ucn_i_adapter_rx_retire(b->adapter, &b->rx.token); if (r != UCN_OK) { return r; }
    b->rx_live = 0U;
    if (!b->rx_ready) { return UCN_ERR_SECURITY; }
    b->rx_ready = 0U; *out = b->received; memcpy(payload, b->plaintext, b->plaintext_bytes);
    memset(b->plaintext, 0, sizeof(b->plaintext)); return UCN_OK;
}

static bool config_ranges(ucn_i_native_routed_t *b, const ucn_i_native_routed_config_t *c)
{
    uint16_t i;
    if (!b || !c || !c->adapter || !c->routes || !c->gate ||
        c->endpoint_count > UCN_I_NATIVE_ENDPOINTS || !c->neighbor_count || c->neighbor_count > UCN_I_NATIVE_NEIGHBORS ||
        c->forward_count > UCN_I_NATIVE_FORWARD_DOMAINS ||
        (c->endpoint_count && !c->endpoints) || !c->neighbors || (c->forward_count && !c->forward_domains) ||
        !c->now_us || c->expires_at_us <= c->now_us || !c->relay_lifetime_us ||
        !c->local.address || !c->local.binding_generation || !c->local.principal_digest ||
        !c->hop_limit || c->hop_limit > 63U || c->reserved_zero ||
        ucn_i_ranges_overlap(b, sizeof(*b), c, sizeof(*c)) ||
        ucn_i_ranges_overlap(b, sizeof(*b), c->adapter, sizeof(*c->adapter)) ||
        ucn_i_ranges_overlap(b, sizeof(*b), c->routes, sizeof(*c->routes)) ||
        ucn_i_ranges_overlap(b, sizeof(*b), c->gate, sizeof(*c->gate)) ||
        ucn_i_ranges_overlap(b, sizeof(*b), c->endpoints, c->endpoint_count * sizeof(*c->endpoints)) ||
        ucn_i_ranges_overlap(b, sizeof(*b), c->neighbors, c->neighbor_count * sizeof(*c->neighbors)) ||
        ucn_i_ranges_overlap(b, sizeof(*b), c->forward_domains, c->forward_count * sizeof(*c->forward_domains))) { return false; }
    for (i = 0U; i < c->endpoint_count; ++i) {
        if (!c->endpoints[i].security || ucn_i_ranges_overlap(b, sizeof(*b), c->endpoints[i].security, sizeof(*c->endpoints[i].security))) { return false; }
        if (c->control && ucn_i_ranges_overlap(c->control, sizeof(*c->control), c->endpoints[i].security, sizeof(*c->endpoints[i].security))) { return false; }
    }
    if (c->control && (ucn_i_ranges_overlap(b, sizeof(*b), c->control, sizeof(*c->control)) ||
        ucn_i_ranges_overlap(c, sizeof(*c), c->control, sizeof(*c->control)) ||
        ucn_i_ranges_overlap(c->adapter, sizeof(*c->adapter), c->control, sizeof(*c->control)) ||
        ucn_i_ranges_overlap(c->routes, sizeof(*c->routes), c->control, sizeof(*c->control)) ||
        ucn_i_ranges_overlap(c->gate, sizeof(*c->gate), c->control, sizeof(*c->control)) ||
        ucn_i_ranges_overlap(c->endpoints, c->endpoint_count * sizeof(*c->endpoints), c->control, sizeof(*c->control)) ||
        ucn_i_ranges_overlap(c->neighbors, c->neighbor_count * sizeof(*c->neighbors), c->control, sizeof(*c->control)) ||
        ucn_i_ranges_overlap(c->forward_domains, c->forward_count * sizeof(*c->forward_domains), c->control, sizeof(*c->control)))) { return false; }
    for (i = 0U; i < c->neighbor_count; ++i) {
        if (!c->neighbors[i].security || ucn_i_ranges_overlap(b, sizeof(*b), c->neighbors[i].security, sizeof(*c->neighbors[i].security))) { return false; }
        if (c->control && ucn_i_ranges_overlap(c->control, sizeof(*c->control), c->neighbors[i].security, sizeof(*c->neighbors[i].security))) { return false; }
    }
    return true;
}
static bool compact_binding_consistent(const ucn_i_route_binding_t *a,
    const ucn_i_route_binding_t *b)
{ return a->address != b->address || memcmp(a, b, sizeof(*a)) == 0; }
static bool domain_binding_valid(const ucn_i_native_routed_t *b,
    const ucn_i_route_binding_t *r)
{
    uint16_t i; uint8_t nonzero = 0U;
    const uint32_t limit = b->width == 4U ? UINT32_MAX : (UINT32_C(1) << (8U * b->width)) - 1U;
    if (!r->address || r->address >= limit || !r->generation ||
        !compact_binding_consistent(r, &b->routes->local)) { return false; }
    for (i = 0U; i < 16U; ++i) { nonzero |= r->principal[i]; }
    if (!nonzero) { return false; }
    for (i = 0U; i < b->endpoint_count; ++i) {
        if (r->address == b->endpoints[i].facts.peer.address && !binding_matches(r, &b->endpoints[i].facts.peer)) { return false; }
    }
    for (i = 0U; i < b->neighbor_count; ++i) {
        if (r->address == b->neighbors[i].facts.peer.address && !binding_matches(r, &b->neighbors[i].facts.peer)) { return false; }
    }
    return true;
}
static bool assembly_valid(ucn_i_native_routed_t *b)
{
    uint16_t i, j;
    if (b->routes->local.address != b->local.address || b->routes->local.generation != b->local.binding_generation) { return false; }
    for (i = 0U; i < b->endpoint_count; ++i) {
        const ucn_i_native_endpoint_t *e = &b->endpoints[i];
        if (e->security->provider_gate != b->gate || e->security->realm_id != b->routes->realm || e->security->address_width != b->width ||
            !binding_matches(&b->routes->local, &e->facts.local) || e->source.address == b->local.address || e->source.address != e->facts.peer.address ||
            e->source.binding_generation != e->facts.peer.binding_generation || !e->source.principal_digest ||
            e->reserved_zero || (e->minimum != UCN_NATIVE_ORIGIN_AUTH && e->minimum != UCN_NATIVE_ENCRYPTED) ||
            (endpoint_current(b, i, UCN_I_SECURITY_ACCESS_INBOUND, b->now) != UCN_OK &&
             endpoint_current(b, i, UCN_I_SECURITY_ACCESS_OUTBOUND, b->now) != UCN_OK)) { return false; }
        for (j = 0U; j < i; ++j) {
            const ucn_i_native_endpoint_t *p = &b->endpoints[j];
            if (e->source.address == p->source.address &&
                (e->service == p->service || memcmp(&e->source,&p->source,sizeof(e->source)) ||
                 memcmp(&e->facts.peer,&p->facts.peer,sizeof(e->facts.peer)))) { return false; }
        }
    }
    for (i = 0U; i < b->neighbor_count; ++i) {
        const ucn_i_native_neighbor_t *n = &b->neighbors[i];
        uint32_t generation; uint16_t mtu; bool ready;
        if (n->security->provider_gate != b->gate || n->security->realm_id != b->routes->realm || n->security->address_width != b->width ||
            !binding_matches(&b->routes->local, &n->facts.local) || n->facts.peer.address == b->local.address || !n->capability_bits ||
            ucn_i_adapter_link_snapshot(b->adapter, n->link_slot, &generation, &mtu, &ready) != UCN_OK ||
            !ready || generation != n->facts.link_generation ||
            ucn_i_security_session_get(n->security, n->session, &b->session_view) != UCN_OK ||
            b->session_view.phase != UCN_I_SECURITY_SESSION_ACTIVE || b->session_view.hop_profile != UCN_I_HOP_PROFILE_H1 ||
            memcmp(&b->session_view.peer, &n->facts.peer, sizeof(n->facts.peer)) != 0) { return false; }
        b->current_facts = n->facts; b->current_facts.now_us = b->now;
        if (ucn_i_security_c1_context_check(n->security, &n->session, &b->current_facts, NULL, n->fingerprint) != UCN_OK) { return false; }
        for (j = 0U; j < i; ++j) {
            if (n->link_slot == b->neighbors[j].link_slot || n->facts.peer.address == b->neighbors[j].facts.peer.address) { return false; }
        }
        for (j = 0U; j < b->endpoint_count; ++j) {
            if (n->facts.peer.address == b->endpoints[j].facts.peer.address &&
                memcmp(&n->facts.peer, &b->endpoints[j].facts.peer, sizeof(n->facts.peer)) != 0) { return false; }
        }
    }
    for (i = 0U; i < b->forward_count; ++i) {
        const ucn_i_route_domain_t *d = &b->forward_domains[i];
        if (d->realm != b->routes->realm || !domain_binding_valid(b, &d->origin) || !domain_binding_valid(b, &d->destination) ||
            !d->origin_session_generation || d->destination.address == b->local.address || d->origin.address == d->destination.address) { return false; }
        for (j = 0U; j < i; ++j) {
            if (d->origin.address == b->forward_domains[j].origin.address &&
                d->destination.address == b->forward_domains[j].destination.address) { return false; }
            if (!compact_binding_consistent(&d->origin, &b->forward_domains[j].origin) ||
                !compact_binding_consistent(&d->origin, &b->forward_domains[j].destination) ||
                !compact_binding_consistent(&d->destination, &b->forward_domains[j].origin) ||
                !compact_binding_consistent(&d->destination, &b->forward_domains[j].destination)) { return false; }
        }
    }
    return true;
}
ucn_result_t ucn_i_native_routed_init(ucn_i_native_routed_t *b, const ucn_i_native_routed_config_t *c)
{
    size_t i; bool quiet = false;
    if (!config_ranges(b, c)) { return UCN_ERR_ARGUMENT; }
    for (i = 0U; i < sizeof(*b); ++i) { if (((const uint8_t *)b)[i]) { return UCN_ERR_STATE; } }
    if (ucn_i_adapter_quiescent(c->adapter, &quiet) != UCN_OK || !quiet || !c->routes->address_width || c->routes->address_width > 4U) { return UCN_ERR_STATE; }
    b->adapter = c->adapter; b->routes = c->routes; b->gate = c->gate; b->local = c->local;
    b->now = c->now_us; b->expires_at = c->expires_at_us; b->relay_lifetime = c->relay_lifetime_us;
    b->width = c->routes->address_width; b->instance = c->adapter->runtime_instance;
    b->hop_limit = c->hop_limit; b->endpoint_count = c->endpoint_count; b->neighbor_count = c->neighbor_count; b->forward_count = c->forward_count;
    if (c->endpoint_count) { memcpy(b->endpoints, c->endpoints, c->endpoint_count * sizeof(*c->endpoints)); }
    for (i = 0U; i < c->endpoint_count; ++i) { b->endpoint_generation[i] = 1U; }
    memcpy(b->neighbors, c->neighbors, c->neighbor_count * sizeof(*c->neighbors));
    if (c->forward_count) { memcpy(b->forward_domains, c->forward_domains, c->forward_count * sizeof(*c->forward_domains)); }
    if (!gate_idle(b) || !assembly_valid(b)) { memset(b, 0, sizeof(*b)); return UCN_ERR_STATE; }
    if (ucn_i_native_route_control_init(b, c) != UCN_OK) { memset(b, 0, sizeof(*b)); return UCN_ERR_STATE; }
    b->lifecycle = UCN_LIFECYCLE_INITIALIZED;
    b->port.struct_size = sizeof(b->port); b->port.api_version = UCN_NATIVE_API_VERSION;
    b->port.context = b; b->port.context_bytes = sizeof(*b); b->port.preflight = preflight;
    b->port.local_view = local_view; b->port.binding = binding; b->port.start = start; b->port.stop = stop;
    b->port.step = step; b->port.send = send; b->port.poll = poll; b->port.validate = validate;
    return UCN_OK;
}

static bool session_is(ucn_i_security_owner_t *a, ucn_i_security_handle_t ah,
    ucn_i_security_owner_t *b, ucn_i_security_handle_t bh)
{ return a == b && memcmp(&ah, &bh, sizeof(ah)) == 0; }

#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
static bool silent_idle(const ucn_i_native_routed_t *b,uint16_t peer,uint64_t now)
{ return b && b->port.context==b && !b->dynamic && peer<b->neighbor_count &&
    b->lifecycle==UCN_LIFECYCLE_RUNNING && live(b,now) && gate_idle(b) && !b->rx_live; }

static UCN_I_STACK_PHASE ucn_result_t silent_stop_peer(ucn_i_native_routed_t *b,uint16_t p,uint64_t now)
{
    ucn_i_native_reauth_t *r=b->silent_reauth[p]; ucn_i_native_capability_t *c=b->silent_capability[p];
    ucn_result_t status;
    if(c) {
        if(!c->stopped) { status=ucn_i_native_capability_stop(c,now); if(status!=UCN_OK) return status; }
        status=ucn_i_native_capability_retire_one(c,now); if(status!=UCN_OK) return status;
    }
    if(!r) return UCN_OK;
    if(!r->stopped&&!r->handed_off) { status=ucn_i_native_reauth_stop(r,now); if(status!=UCN_OK) return status; }
    status=ucn_i_native_reauth_retire_one(r,now); if(status!=UCN_OK) return status;
    if(r->work) {
        ucn_persistence_step_result_t step;
        status=ucn_i_persistence_step(r->ports.persistence,now,1U,&step); if(status!=UCN_OK) return status;
        status=ucn_i_native_reauth_finish_durability(r,now); if(status!=UCN_OK && r->work) return status;
    }
    if(r->stopped && !r->handed_off && !r->work && !r->tx_live && (!c || !c->tx_live)) {
        if(r->session.session_generation) {
            status=ucn_i_security_retire_fenced(r->ports.security,r->session); if(status!=UCN_OK) return status;
            memset(&r->session,0,sizeof(r->session)); r->active=0U;
        }
        if(b->neighbor_fenced[p] && !r->predecessor_retired && silent_drained(b,p)) {
            status=ucn_i_security_retire_fenced(r->ports.security,r->config.silent->predecessor);
            if(status!=UCN_OK) return status;
            r->predecessor_retired=1U;
        }
    }
    return UCN_OK;
}

static bool silent_peer_quiet(ucn_i_native_routed_t *b,uint16_t p)
{
    bool quiet;
    const ucn_i_native_reauth_t *r=b->silent_reauth[p];
    return (!r || ((!b->neighbor_fenced[p] || r->predecessor_retired) &&
        (r->handed_off || !r->session.session_generation) && ucn_i_native_reauth_quiescent(b->silent_reauth[p],&quiet)==UCN_OK && quiet)) &&
        (!b->silent_capability[p] || (ucn_i_native_capability_quiescent(b->silent_capability[p],&quiet)==UCN_OK && quiet));
}
static bool silent_quiet(ucn_i_native_routed_t *b)
{
    for(uint16_t p=0U;p<b->neighbor_count;p++) if(!silent_peer_quiet(b,p)) return false;
    return true;
}

ucn_result_t ucn_i_native_routed_silent_detach(ucn_i_native_routed_t *b,uint16_t p,uint64_t now)
{
    ucn_i_native_reauth_t *r; ucn_result_t status;
    if(!b || b->port.context!=b || p>=b->neighbor_count || !gate_idle(b) || !(r=b->silent_reauth[p]) ||
       now<b->now || now<r->now_us || b->rx_live) return UCN_ERR_STATE;
    if(b->lifecycle==UCN_LIFECYCLE_RUNNING) {
        /* Never discard an in-flight authenticated handoff or let an expired
         * lane automatically unfence a Session. Operator may stop/drain it. */
        if(!r->handed_off && now<r->deadline_us && !r->failed) return UCN_ERR_STATE;
        status=silent_stop_peer(b,p,now); if(status!=UCN_OK) return status;
    } else if(b->lifecycle!=UCN_LIFECYCLE_QUIESCENT) return UCN_ERR_STATE;
    if(!silent_peer_quiet(b,p)) return UCN_ERR_STATE;
    b->silent_reauth[p]=NULL; b->silent_capability[p]=NULL;
    return UCN_OK;
}

ucn_result_t ucn_i_native_routed_silent_attach(ucn_i_native_routed_t *b,uint16_t peer,ucn_i_native_reauth_t *r,uint64_t now)
{
    ucn_i_native_neighbor_t *n;
    if(!silent_idle(b,peer,now) || b->silent_reauth[peer] || !r || !r->config.silent ||
       r->config.silent->restarted || !output_safe(b,r,sizeof(*r)) || !ucn_i_native_reauth_output_safe(r,b,sizeof(*b))) return UCN_ERR_STATE;
    n=&b->neighbors[peer];
    if(b->neighbor_fenced[peer] || r->ports.adapter!=b->adapter || r->ports.security!=n->security || r->ports.callback_gate!=b->gate ||
       r->ports.physical_peer!=n->sender_discriminator || r->ports.link_index!=n->link_slot ||
       r->config.link_generation!=n->facts.link_generation || r->config.policy_generation!=n->facts.policy_generation ||
       memcmp(&r->config.silent->predecessor,&n->session,sizeof(n->session))) return UCN_ERR_SECURITY;
    /* This lane owns only a pure Hop context. A combined app/Hop Session
     * must use the full facade retirement path, never an implicit bypass. */
    for(uint16_t i=0U;i<b->endpoint_count;i++)
        if(session_is(n->security,n->session,b->endpoints[i].security,b->endpoints[i].session)) return UCN_ERR_CONFIG;
    for(uint16_t i=0U;i<b->forward_count;i++)
        if(binding_matches(&b->forward_domains[i].origin,&n->facts.peer) &&
           b->forward_domains[i].origin_session_generation!=n->session.session_generation) return UCN_ERR_CONFIG;
    b->silent_reauth[peer]=r; return UCN_OK;
}

static bool silent_drained(const ucn_i_native_routed_t *b,uint16_t p)
{
    return !((b->tx_live || b->tx_pending || b->tx_prepared) && b->tx_neighbor==p) &&
        (!b->control || (!b->control->jobs[p].occupied && !b->control->input[p].length && !b->control->rx[p].mask));
}

ucn_result_t ucn_i_native_routed_silent_fence(ucn_i_native_routed_t *b,uint16_t p,uint64_t now)
{
    ucn_i_native_neighbor_t *n; ucn_i_native_reauth_t *r; ucn_result_t status;
    if(!silent_idle(b,p,now) || !(r=b->silent_reauth[p]) || r->fence_confirmed) return UCN_ERR_STATE;
    n=&b->neighbors[p]; status=ucn_i_native_reauth_silent_fence_ready(r,n->session,now);
    if(status!=UCN_OK) return status;
    if(!b->neighbor_fenced[p]) {
        status=ucn_i_security_fence(n->security,n->session); if(status!=UCN_OK) return status;
        b->neighbor_fenced[p]=1U;
        if(b->tx_neighbor==p) { b->tx_pending=0U; b->tx_prepared=0U; }
        if(b->control) {
            b->control->jobs[p].deadline=now;
            memset(&b->control->input[p],0,sizeof(b->control->input[p]));
            memset(&b->control->rx[p],0,sizeof(b->control->rx[p]));
        }
    }
    if(!silent_drained(b,p)) return UCN_ERR_STATE;
    return ucn_i_native_reauth_silent_fence_confirm(r,n->session,now);
}

ucn_result_t ucn_i_native_routed_silent_stage(ucn_i_native_routed_t *b,uint16_t p,ucn_i_native_capability_t *c,uint64_t now)
{
    ucn_i_native_reauth_t *r;
    if(!silent_idle(b,p,now) || !c || !(r=b->silent_reauth[p]) || b->silent_capability[p] ||
       !b->neighbor_fenced[p] || !silent_drained(b,p) || !r->fence_confirmed || !output_safe(b,c,sizeof(*c)) ||
       c->config.restart_parents!=r || memcmp(&r->session,&c->config.session,sizeof(r->session))) return UCN_ERR_STATE;
    if(!b->control || b->control->reserve!=c->config.reserve_c0 || b->control->counter_context!=c->config.counter_context)
        return UCN_ERR_CONFIG;
    b->silent_capability[p]=c; return UCN_OK;
}

static bool silent_route_scope(const ucn_i_route_domain_t *d,const ucn_i_native_neighbor_t *n)
{ return d->origin_session_generation==n->session.session_generation && binding_matches(&d->origin,&n->facts.peer); }

static UCN_I_STACK_PHASE ucn_result_t silent_profile_check(ucn_i_native_routed_t *b,uint16_t p,const ucn_i_native_capability_t *c)
{
    const ucn_i_native_neighbor_t *n=&b->neighbors[p];
    const ucn_i_link_capability_t *local=&c->config.local_record.link,*remote=&c->cached.record.link;
    const ucn_i_security_candidate_t *s=&c->config.candidate;
    uint16_t mtu; uint32_t generation; bool ready;
    ucn_result_t result=ucn_i_adapter_link_snapshot(b->adapter,n->link_slot,&generation,&mtu,&ready);
    if(result!=UCN_OK || !ready || generation!=n->facts.link_generation) return UCN_ERR_STATE;
    if(n->capability_bits!=3U || s->hop_profile!=UCN_I_HOP_PROFILE_H1 || s->origin_level!=UCN_I_ORIGIN_O1 ||
       s->origin_tx.suite_id>=32U || s->origin_rx.suite_id>=32U || (c->profile.hop_suite_bits&2U)==0U ||
       !(c->profile.e2e_suite_bits&(UINT32_C(1)<<s->origin_tx.suite_id)) ||
       !(c->profile.e2e_suite_bits&(UINT32_C(1)<<s->origin_rx.suite_id)) ||
       (c->profile.feature_bits&UCN_I_CAPABILITY_REQUIRED_BASE_FEATURES)!=UCN_I_CAPABILITY_REQUIRED_BASE_FEATURES)
        return UCN_ERR_UNSUPPORTED;
    /* Fixed routed profiles keep their already configured MTU. A smaller
     * authenticated limit must not be hidden behind the physical snapshot. */
    if(mtu<127U || mtu>local->link_frame_mtu || mtu>local->processing_frame_mtu ||
       mtu>remote->link_frame_mtu || mtu>remote->processing_frame_mtu) return UCN_ERR_NO_SPACE;
    return UCN_OK;
}

static void silent_admit(ucn_i_native_routed_t *b,uint16_t p,const ucn_i_native_capability_t *c)
{
    uint64_t deadline=c->cached.capability_deadline_us<c->cached.discovery_deadline_us?
        c->cached.capability_deadline_us:c->cached.discovery_deadline_us;
    if(deadline>c->config.candidate.expires_at_us) deadline=c->config.candidate.expires_at_us;
    b->silent_admitted_until[p]=deadline;
}

ucn_result_t ucn_i_native_routed_silent_publish(ucn_i_native_routed_t *b,uint16_t p,uint64_t now)
{
    ucn_i_native_reauth_t *r; ucn_i_native_capability_t *c; ucn_i_native_neighbor_t *n;
    ucn_i_route_link_ref_t link={0}; uint16_t retired; ucn_result_t status;
    if(!silent_idle(b,p,now) || !(r=b->silent_reauth[p]) || !(c=b->silent_capability[p]) ||
       !b->neighbor_fenced[p] || !silent_drained(b,p) || !r->fence_confirmed) return UCN_ERR_STATE;
    if(!b->control || b->control->reserve!=c->config.reserve_c0 || b->control->counter_context!=c->config.counter_context)
        return UCN_ERR_CONFIG;
    n=&b->neighbors[p];
    status=ucn_i_native_capability_validate_selected(c,now); if(status!=UCN_OK) return status;
    status=silent_profile_check(b,p,c); if(status!=UCN_OK) return status;
    if(!ucn_i_native_capability_handoff_idle(c)) return UCN_ERR_STATE;
    status=ucn_i_native_reauth_handoff_ready(r,now,&c->parents); if(status!=UCN_OK) return status;
    if(c->parents.session.session_generation<=n->session.session_generation || c->parents.candidate.link_generation!=n->facts.link_generation ||
       memcmp(&c->parents.session,&c->config.session,sizeof(c->config.session)) ||
       memcmp(&c->parents.candidate.peer,&n->facts.peer,sizeof(n->facts.peer)) ||
       memcmp(&c->parents.candidate.local,&n->facts.local,sizeof(n->facts.local))) return UCN_ERR_SECURITY;
    binding_copy(&link.peer,&n->facts.peer); link.link_generation=n->facts.link_generation; link.link_id=(uint16_t)(n->link_slot+1U);
    link.cost=1U; link.frame_mtu=(uint16_t)c->config.local_record.link.link_frame_mtu; link.capability_bits=n->capability_bits;
    status=ucn_i_route_retire_restart_history(b->routes,&link,n->session.session_generation,&retired); if(status!=UCN_OK) return status;
    /* All old work is drained. If Security is temporarily unavailable, keep
     * the route fenced and retry; no new credentials have been published. */
    status=ucn_i_security_retire_fenced(n->security,n->session); if(status!=UCN_OK) return status;
    r->predecessor_retired=1U;
    if(b->control) {
        for(uint16_t i=0U;i<UCN_I_ROUTE_DYNAMIC_COUNT;i++) if(b->control->receipts[i].occupied &&
            (b->control->receipts[i].upstream==p || silent_route_scope(&b->control->receipts[i].route.domain,n)))
            memset(&b->control->receipts[i],0,sizeof(b->control->receipts[i]));
    }
    for(uint16_t i=0U;i<b->forward_count;i++) if(silent_route_scope(&b->forward_domains[i],n))
        b->forward_domains[i].origin_session_generation=c->parents.session.session_generation;
    n->session=c->parents.session; n->facts.now_us=now; n->facts.policy_generation=c->parents.candidate.policy_generation;
    memcpy(n->fingerprint,c->parents.candidate.hop_fingerprint,16U); memcpy(n->control_fingerprint,c->parents.candidate.origin_fingerprint,16U);
    silent_admit(b,p,c);
    b->neighbor_fenced[p]=0U; b->now=now; ucn_i_native_reauth_publish_handoff(r);
    return UCN_OK;
}

ucn_result_t ucn_i_native_routed_silent_current(ucn_i_native_routed_t *b,uint16_t p,ucn_i_native_capability_t *c,uint64_t now)
{
    const ucn_i_native_neighbor_t *n;
    ucn_result_t status;
    if(!silent_idle(b,p,now) || !c || b->neighbor_fenced[p] || !c->config.restart_parents ||
       !c->config.restart_parents->handed_off) return UCN_ERR_STATE;
    if(!b->control || b->control->reserve!=c->config.reserve_c0 || b->control->counter_context!=c->config.counter_context)
        return UCN_ERR_CONFIG;
    n=&b->neighbors[p];
    if(c->config.adapter!=b->adapter || c->config.security!=n->security || c->config.link_slot!=n->link_slot ||
       c->config.physical_peer!=n->sender_discriminator || c->config.link_generation!=n->facts.link_generation ||
       memcmp(&c->config.session,&n->session,sizeof(n->session)) ||
       memcmp(c->config.candidate.hop_fingerprint,n->fingerprint,16U)) return UCN_ERR_SECURITY;
    status=ucn_i_native_capability_validate_selected(c,now); if(status!=UCN_OK) return status;
    status=silent_profile_check(b,p,c); if(status!=UCN_OK) return status;
    silent_admit(b,p,c); return UCN_OK;
}

/* Exact durable Origin owner/handle, not merely equal generation numbers. */
ucn_result_t ucn_i_native_match_attach(ucn_i_native_routed_t *b,ucn_i_native_match_t *m,
    const ucn_i_native_match_config_t *cfg,uint16_t count)
{
    uint16_t service=0;
    if(!b || b->port.context!=b || b->lifecycle!=UCN_LIFECYCLE_INITIALIZED || b->match || !gate_idle(b))
        return UCN_ERR_STATE;
    b->match_required=1;
    if(!m || !cfg || !count || count>=UCN_I_NATIVE_ENDPOINTS || !output_safe(b,m,sizeof(*m)) ||
        ucn_i_ranges_overlap(m,sizeof(*m),cfg,count*sizeof(*cfg))) return UCN_ERR_ARGUMENT;
    for(size_t k=0;k<sizeof(*m);k++) if(((const uint8_t *)m)[k]) return UCN_ERR_STATE;
    for(uint16_t i=0;i<count;i++) {
        const ucn_i_native_match_config_t *c=&cfg[i];
        if(c->control_slot>=b->endpoint_count || c->data_slot>=b->endpoint_count || c->data_slot==c->control_slot ||
            c->tx_enabled>1 || c->rx_enabled>1 || !(c->tx_enabled|c->rx_enabled) || !c->max_attempts ||
            !c->retry_us || !c->window_us || !c->type.schema_id || !c->type.revision || !c->type.payload_bytes ||
            c->type.payload_bytes>UCN_NATIVE_PAYLOAD_BYTES ||
            c->origin_payload_limit>UCN_NATIVE_PAYLOAD_BYTES) return UCN_ERR_CONFIG;
        const ucn_i_native_endpoint_t *d=&b->endpoints[c->data_slot],*p=&b->endpoints[c->control_slot];
        if((service && p->service!=service) || p->service==d->service ||
            !session_is(d->security,d->session,p->security,p->session) ||
            memcmp(&d->source,&p->source,sizeof(d->source)) || memcmp(d->fingerprint,p->fingerprint,16))
            return UCN_ERR_CONFIG;
        service=p->service;
        for(uint16_t j=0;j<i;j++) {
            if(cfg[j].data_slot==c->data_slot) return UCN_ERR_CONFIG;
            if(b->endpoints[cfg[j].data_slot].service==d->service &&
                memcmp(&cfg[j].type,&c->type,sizeof(c->type))) return UCN_ERR_CONFIG;
        }
        if(ucn_i_security_borrowed_output_check(d->security,m,sizeof(*m))!=UCN_OK) return UCN_ERR_ARGUMENT;
    }
    for(uint16_t slot=0;slot<b->endpoint_count;slot++) {
        bool reserved=b->endpoints[slot].service==service, registered=false;
        for(uint16_t i=0;i<count;i++) {
            if(b->endpoints[slot].service==b->endpoints[cfg[i].data_slot].service) reserved=true;
            if(slot==cfg[i].data_slot || slot==cfg[i].control_slot) registered=true;
        }
        if(reserved && !registered) return UCN_ERR_CONFIG;
    }
    for(uint16_t i=0;i<count;i++) {
        const ucn_i_native_endpoint_t *e=&b->endpoints[cfg[i].data_slot];
        m->relations[i].config=cfg[i];
        m->gates[i].service=e->service; m->gates[i].target.address=e->source.address;
        m->gates[i].target.binding_generation=e->source.binding_generation;
    }
    m->count=count; b->match=m; b->port.publish_gates=m->gates; b->port.publish_gate_count=count;
    b->port.gate_owner.address=m; b->port.gate_owner.bytes=sizeof(*m); return UCN_OK;
}

static UCN_I_STACK_PHASE bool match_acl(ucn_i_native_routed_t *b,uint16_t slot,uint16_t direct,uint8_t dir,uint64_t now)
{
    const ucn_i_native_endpoint_t *e=&b->endpoints[slot];
    if(b->endpoint_fenced[slot]) return false;
    b->current_facts=e->facts; b->current_facts.now_us=now;
    if(ucn_i_security_c1_context_check(e->security,&e->session,&b->current_facts,e->fingerprint,NULL)!=UCN_OK) return false;
    memset(&b->access,0,sizeof(b->access)); b->access.session=e->session; b->access.direction=dir;
    b->access.service_id=e->service; memcpy(b->access.context_fingerprint,e->fingerprint,16);
    if(ucn_i_security_authorize(e->security,&b->access,&b->current_facts)!=UCN_OK) return false;
    if(direct<b->neighbor_count) {
        const ucn_i_native_neighbor_t *n=&b->neighbors[direct];
        memcpy(b->access.context_fingerprint,n->fingerprint,16);
        return !b->neighbor_fenced[direct] && ucn_i_security_authorize(e->security,&b->access,&b->current_facts)==UCN_OK;
    }
    return true;
}
static uint64_t earlier(uint64_t a,uint64_t b) { return a<b?a:b; }
ucn_result_t ucn_i_match_parent(ucn_i_native_routed_t *b,ucn_i_match_relation_t *r,uint64_t now,
    uint64_t *until,uint32_t *generation,bool *tx,bool *rx)
{
    const ucn_i_native_endpoint_t *d=&b->endpoints[r->config.data_slot],*p=&b->endpoints[r->config.control_slot];
    size_t bytes=ucn_i_match_frame_budget(b->width,&r->config.type);
    uint16_t i; ucn_result_t result;
    if(!live(b,now) || !session_is(d->security,d->session,p->security,p->session) ||
        memcmp(d->fingerprint,p->fingerprint,16) || b->endpoint_fenced[r->config.data_slot] ||
        b->endpoint_fenced[r->config.control_slot]) return UCN_ERR_STATE;
    result=ucn_i_security_session_get(d->security,d->session,&b->session_view);
    if(result!=UCN_OK || b->session_view.phase!=UCN_I_SECURITY_SESSION_ACTIVE ||
        !b->session_view.origin_level || b->session_view.origin_level+1U<d->minimum ||
        b->session_view.origin_level+1U<p->minimum) return UCN_ERR_SECURITY;
    *until=earlier(b->expires_at,b->session_view.expires_at_us);
    *generation=b->session_view.session_generation;
    if(bytes>UCN_ADAPTER_FRAME_BYTES) return UCN_ERR_NO_SPACE;
    for(i=0;i<b->neighbor_count;i++)
        if(session_is(d->security,d->session,b->neighbors[i].security,b->neighbors[i].session)) break;
    if(i<b->neighbor_count) {
        if(!b->dynamic || b->neighbor_fenced[i] || b->session_view.hop_profile!=UCN_I_HOP_PROFILE_H1) return UCN_ERR_STATE;
        const ucn_i_native_capability_t *cap=b->dynamic->current[i];
        if(!cap || !session_is(d->security,d->session,cap->config.security,cap->config.session)) return UCN_ERR_STATE;
        result=ucn_i_native_dynamic_neighbor(b->dynamic,i,bytes,now); if(result!=UCN_OK) return result;
        if(b->dynamic->profile.max_message_class==UCN_I_MESSAGE_T32 ||
            b->dynamic->profile.max_message_class>UCN_I_MESSAGE_T8K) return UCN_ERR_NO_SPACE;
        *until=earlier(*until,cap->config.deadline_us);
        *until=earlier(*until,earlier(b->dynamic->cached.discovery_deadline_us,b->dynamic->cached.capability_deadline_us));
        *until=earlier(*until,earlier(cap->parents.local.local_deadline_us,cap->parents.peer.local_deadline_us));
        *until=earlier(*until,cap->parents.authority.local_deadline_us);
    } else if(r->config.origin_payload_limit<UCN_I_MATCH_BYTES ||
        r->config.origin_payload_limit<r->config.type.payload_bytes) return UCN_ERR_NO_SPACE;
    if(!match_acl(b,r->config.control_slot,i,UCN_I_SECURITY_ACCESS_INBOUND,now) ||
       !match_acl(b,r->config.control_slot,i,UCN_I_SECURITY_ACCESS_OUTBOUND,now)) return UCN_ERR_ACCESS;
    *tx=r->config.tx_enabled && match_acl(b,r->config.data_slot,i,UCN_I_SECURITY_ACCESS_OUTBOUND,now);
    *rx=r->config.rx_enabled && match_acl(b,r->config.data_slot,i,UCN_I_SECURITY_ACCESS_INBOUND,now);
    if(*until<=now || !*generation || !(*tx||*rx)) return UCN_ERR_ACCESS;
    return UCN_OK;
}
ucn_result_t ucn_i_match_stage(ucn_i_native_routed_t *b,const ucn_i_match_relation_t *r,uint64_t deadline)
{
    const ucn_i_native_endpoint_t *e=&b->endpoints[r->config.control_slot];
    size_t budget=ucn_i_match_frame_budget(b->width,&r->config.type);
    uint16_t next;
    ucn_result_t result;
    if(b->tx_live || b->tx_pending || b->tx_prepared) return UCN_ERR_NO_SPACE;
    memset(&b->domain,0,sizeof(b->domain)); binding_copy(&b->domain.origin,&e->facts.local);
    binding_copy(&b->domain.destination,&e->facts.peer); b->domain.realm=e->security->realm_id;
    b->domain.origin_session_generation=b->routes->local_session_generation;
    result=route_next(b,&b->domain,budget,&next);
    if(result!=UCN_OK) {
        if((result==UCN_ERR_NOT_FOUND || result==UCN_ERR_NO_SPACE) && b->control)
            (void)ucn_i_native_route_control_discover(b,e->source.address,(uint16_t)budget,deadline);
        return result;
    }
    result=neighbor_current(b,next,e->service,0U,UCN_I_SECURITY_ACCESS_OUTBOUND,budget);
    if(result!=UCN_OK) return result;
    b->tx_domain=b->domain; b->tx_neighbor=next; b->tx_endpoint=r->config.control_slot; b->tx_service=e->service;
    b->tx_opcode=0U;
    b->tx_deadline=deadline; b->tx_payload_bytes=UCN_I_MATCH_BYTES; b->tx_traffic_class=UCN_TRAFFIC_Q2;
    b->frame_bytes=9U+2U*b->width+32U+UCN_I_MATCH_BYTES;
    memcpy(b->frame,b->match->wire,UCN_I_MATCH_BYTES); b->tx_pending=1; return UCN_OK;
}

ucn_result_t ucn_i_routed_reauth_carrier_enable(ucn_i_native_routed_t *b, uint16_t service,
    const ucn_i_security_binding_t pair[2], bool allow_plaintext, bool require_confidential)
{
    ucn_i_route_binding_t staged;
    if(!b || b->port.context!=b || b->reauth_service || b->lifecycle!=UCN_LIFECYCLE_INITIALIZED || !gate_idle(b))
        return UCN_ERR_STATE;
    if(!pair || ucn_i_ranges_overlap(b,sizeof(*b),pair,2U*sizeof(*pair))) return UCN_ERR_ARGUMENT;
    if(!allow_plaintext || require_confidential || !service || service==UINT16_MAX ||
       pair[0].address==pair[1].address || memcmp(pair[0].principal,pair[1].principal,16U)==0) return UCN_ERR_CONFIG;
    for(uint16_t slot=0;slot<b->endpoint_count;++slot) if(b->endpoints[slot].service==service) return UCN_ERR_CONFIG;
    for(unsigned p=0U;p<2U;++p) {
        uint8_t bytes=255U;
        for(unsigned i=0U;i<16U;++i) bytes&=pair[p].principal[i];
        binding_copy(&staged,&pair[p]);
        if(bytes==255U || !domain_binding_valid(b,&staged)) return UCN_ERR_SECURITY;
    }
    if(b->local.address!=pair[0].address && b->local.address!=pair[1].address) {
        unsigned matched=0U;
        for(uint16_t i=0U;i<b->forward_count;++i) for(unsigned from=0U;from<2U;++from) {
            if(binding_matches(&b->forward_domains[i].origin,&pair[from]) &&
               binding_matches(&b->forward_domains[i].destination,&pair[1U-from])) matched|=1U<<from;
        }
        if(matched!=3U) return UCN_ERR_CONFIG;
    }
    memcpy(b->reauth_pair,pair,sizeof(b->reauth_pair));
    b->reauth_service=service;
    return UCN_OK;
}

static void write_address(uint8_t *b,uint8_t width,uint32_t value)
{ while(width) { b[--width]=(uint8_t)value; value>>=8U; } }

ucn_result_t ucn_i_routed_reauth_carrier_send(ucn_i_native_routed_t *b,
    const ucn_i_security_current_facts_t *binding,uint32_t sequence,uint64_t deadline,
    const uint8_t *payload,size_t bytes)
{
    uint16_t next, opcode;
    size_t header, budget;
    ucn_result_t result;
    if(!b || !binding || !payload || bytes<=UCN_I_ROUTED_REAUTH_PREFIX_BYTES ||
       bytes>UCN_I_ROUTED_REAUTH_MAX_PAYLOAD_BYTES || !sequence) return UCN_ERR_ARGUMENT;
    if(b->port.context!=b || !b->reauth_service || !gate_idle(b) || b->lifecycle!=UCN_LIFECYCLE_RUNNING ||
       !live(b,b->now) || deadline<=b->now || !binding_matches(&b->routes->local,&binding->local)) return UCN_ERR_STATE;
    if(b->tx_live || b->tx_pending || b->tx_prepared || b->reauth_tx_result!=UCN_I_REAUTH_TX_IDLE) return UCN_ERR_NO_SPACE;
    opcode=(uint16_t)address_read(payload,2U);
    if(opcode<UCN_I_ROUTED_REAUTH_FIRST_OPCODE || opcode>UCN_I_ROUTED_REAUTH_FIRST_OPCODE+3U) return UCN_ERR_ARGUMENT;
    const unsigned from=(opcode-UCN_I_ROUTED_REAUTH_FIRST_OPCODE)&1U;
    if(memcmp(&binding->local,&b->reauth_pair[from],sizeof(binding->local)) ||
       memcmp(&binding->peer,&b->reauth_pair[1U-from],sizeof(binding->peer))) return UCN_ERR_ACCESS;
    header=9U+2U*b->width; budget=header+UCN_I_ROUTED_REAUTH_MAX_PAYLOAD_BYTES+16U;
    memset(&b->domain,0,sizeof(b->domain));
    binding_copy(&b->domain.origin,&binding->local); binding_copy(&b->domain.destination,&binding->peer);
    b->domain.realm=b->routes->realm; b->domain.origin_session_generation=b->routes->local_session_generation;
    result=route_next(b,&b->domain,budget,&next);
    if(result!=UCN_OK) {
        if((result==UCN_ERR_NOT_FOUND || result==UCN_ERR_NO_SPACE) && b->control)
            (void)ucn_i_native_route_control_discover(b,binding->peer.address,(uint16_t)budget,deadline);
        return result;
    }
    b->origin[0]=0x61U; b->origin[1]=((opcode-UCN_I_ROUTED_REAUTH_FIRST_OPCODE)&1U)?0x89U:0x85U;
    b->origin[2]=b->hop_limit;
    write_address(b->origin+3U,b->width,binding->local.address);
    write_address(b->origin+3U+b->width,b->width,binding->peer.address);
    write_address(b->origin+3U+2U*b->width,2U,b->reauth_service);
    write_address(b->origin+5U+2U*b->width,4U,sequence);
    memcpy(b->origin+header,payload,bytes);
    b->origin_bytes=header+bytes; b->tx_domain=b->domain; b->tx_neighbor=next;
    b->tx_endpoint=UINT16_MAX; b->tx_service=b->reauth_service; b->tx_opcode=opcode; b->tx_deadline=deadline;
    b->frame_bytes=b->origin_bytes+16U;
    b->tx_pending=3U;
    b->reauth_tx=1U; b->reauth_tx_result=UCN_I_REAUTH_TX_WAIT;
    return UCN_OK;
}
#endif

static UCN_I_STACK_PHASE ucn_result_t fence_facade_endpoint(const ucn_i_native_routed_t *b,
    ucn_native_t *native,uint16_t i,bool retire)
{
    const ucn_i_native_endpoint_t *e=&b->endpoints[i];
    ucn_native_scope_t scope={b->instance,b->endpoint_generation[i],(uint16_t)(i+1U),0U};
    bool quiet;
    return retire ? ucn_native_backend_retire_service(native,e->service,e->source,scope) :
        ucn_native_backend_service_quiescent(native,e->service,e->source,scope,&quiet);
}
ucn_result_t ucn_i_native_routed_fence_session(ucn_i_native_routed_t *b,
    ucn_native_t *native, ucn_i_security_owner_t *owner,
    ucn_i_security_handle_t session, uint64_t now)
{
    uint16_t i, invalidated;
    bool found = false;
    ucn_result_t r;
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    uint8_t endpoint_group=0U;
#endif
    if (!b || b->port.context != b || !native || !owner) { return UCN_ERR_ARGUMENT; }
    if (!gate_idle(b) || b->lifecycle != UCN_LIFECYCLE_RUNNING || now < b->now) { return UCN_ERR_STATE; }
    r = ucn_native_backend_check_binding(native, &b->port);
    if (r != UCN_OK) { return r; }
    /* Preflight Native's actor gate before irreversible Security revocation.
     * 先预检Facade调用域，再不可逆撤权；回调/step内零写拒绝。 */
    for (i = 0U; i < b->endpoint_count; ++i) {
        if (!session_is(b->endpoints[i].security, b->endpoints[i].session, owner, session)) { continue; }
        r = fence_facade_endpoint(b,native,i,false);
        if (r != UCN_OK && r != UCN_ERR_NOT_FOUND) { return r; }
        found = true;
    }
    for (i = 0U; i < b->neighbor_count; ++i) {
        if (session_is(b->neighbors[i].security, b->neighbors[i].session, owner, session)) { found = true; }
    }
    if (!found) { return UCN_ERR_NOT_FOUND; }
    r = ucn_i_security_fence(owner, session);
    if (r != UCN_OK) { return r; }
    b->now = now;
    for (i = 0U; i < b->endpoint_count; ++i) {
        if (!session_is(b->endpoints[i].security, b->endpoints[i].session, owner, session)) { continue; }
        b->endpoint_fenced[i] = 1U;
        r = fence_facade_endpoint(b,native,i,true);
        if (r != UCN_OK && r != UCN_ERR_NOT_FOUND) { b->lifecycle = UCN_LIFECYCLE_FAULT; return r; }
        if (b->tx_endpoint == i) { b->tx_pending = 0U; b->tx_prepared = 0U; }
        if (b->rx_ready && b->received.scope.slot == i + 1U) { b->rx_ready = 0U; }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
        endpoint_group|=(uint8_t)(1U<<i);
#endif
    }
#if UCN_FEATURE_NATIVE_DYNAMIC_ENABLED
    if(b->match && endpoint_group) ucn_i_match_fence_endpoints(b,endpoint_group);
    if(b->dynamic) ucn_i_native_dynamic_stop_session(b->dynamic,owner,session,now);
#endif
    for (i = 0U; i < b->neighbor_count; ++i) {
        const ucn_i_native_neighbor_t *peer = &b->neighbors[i];
        if (!session_is(peer->security, peer->session, owner, session)) { continue; }
        b->neighbor_fenced[i] = 1U;
        if (b->tx_neighbor == i) { b->tx_pending = 0U; b->tx_prepared = 0U; }
        if (b->control) {
            b->control->jobs[i].deadline = now;
            memset(&b->control->rx[i], 0, sizeof(b->control->rx[i]));
            memset(&b->control->input[i], 0, sizeof(b->control->input[i]));
        }
        r = ucn_i_route_invalidate_link(b->routes, (uint16_t)(peer->link_slot + 1U),
            peer->facts.link_generation, &invalidated);
        if (r != UCN_OK) { b->lifecycle = UCN_LIFECYCLE_FAULT; return r; }
    }
    return UCN_OK;
}

ucn_result_t ucn_i_native_routed_session_drained(ucn_i_native_routed_t *b,
    ucn_native_t *native, ucn_i_security_owner_t *owner,
    ucn_i_security_handle_t session, bool *out)
{
    uint16_t i;
    bool found = false, drained = true, app;
    ucn_native_scope_t scope = {0};
    ucn_result_t r;
    if (!b || b->port.context != b || !native || !owner || !output_safe(b, out, sizeof(*out)) ||
        ucn_i_ranges_overlap(native, UCN_NATIVE_STORAGE_BYTES, out, sizeof(*out))) { return UCN_ERR_ARGUMENT; }
    if (!gate_idle(b)) { return UCN_ERR_STATE; }
    r = ucn_native_backend_check_binding(native, &b->port);
    if (r != UCN_OK) { return r; }
    for (i = 0U; i < b->endpoint_count; ++i) {
        if (!session_is(b->endpoints[i].security, b->endpoints[i].session, owner, session)) { continue; }
        found = true;
        if (!b->endpoint_fenced[i] || b->rx_live ||
            ((b->tx_live || b->tx_pending || b->tx_prepared) && b->tx_endpoint == i)) { drained = false; }
        scope.instance = b->instance; scope.slot = (uint16_t)(i + 1U);
        scope.generation = b->endpoint_generation[i];
        r = ucn_native_backend_service_quiescent(native, b->endpoints[i].service, b->endpoints[i].source, scope, &app);
        if (r != UCN_OK && r != UCN_ERR_NOT_FOUND) { return r; }
        if (r == UCN_OK && !app) { drained = false; }
    }
    for (i = 0U; i < b->neighbor_count; ++i) {
        if (!session_is(b->neighbors[i].security, b->neighbors[i].session, owner, session)) { continue; }
        found = true;
        if (!b->neighbor_fenced[i] || ((b->tx_live || b->tx_pending || b->tx_prepared) && b->tx_neighbor == i) ||
            (b->rx_live && b->rx.link_slot == b->neighbors[i].link_slot)) { drained = false; }
        if (b->control && (b->control->jobs[i].occupied || b->control->input[i].length || b->control->rx[i].mask)) { drained = false; }
    }
    if (!found) { return UCN_ERR_NOT_FOUND; }
    *out = drained;
    return UCN_OK;
}
