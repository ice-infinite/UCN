#include "internal/ucn_native_dynamic.h"
#include "internal/ucn_native_match.h"
#include "internal/ucn_native_route_control.h"
#include "native/ucn_native_service.h"
#include "internal/ucn_checked.h"
#include "internal/ucn_stack.h"
#include <string.h>

#define DYNAMIC_MAGIC UINT32_C(0x554e4459)
static bool same_handle(ucn_i_security_handle_t a, ucn_i_security_handle_t b)
{ return memcmp(&a, &b, sizeof(a)) == 0; }
static bool same_binding(const ucn_i_security_binding_t *a, const ucn_i_security_binding_t *b)
{ return memcmp(a, b, sizeof(*a)) == 0; }
static bool borrowed_safe(const ucn_i_native_capability_t *c,const void *out,size_t bytes)
{
    const ucn_i_native_join_t *j;
    const ucn_i_native_join_config_t *p;
    if(!c || !(j=c->config.join_parents) || !c->config.capability_owner) return false;
    p=&j->config;
    if(!p->identity || !p->security || !p->persistence || !p->callback_gate) return false;
    if(ucn_i_security_borrowed_output_check(p->security,out,bytes)!=UCN_OK) return false;
    return !ucn_i_ranges_overlap(c,sizeof(*c),out,bytes) &&
        !ucn_i_ranges_overlap(c->config.capability_owner,sizeof(*c->config.capability_owner),out,bytes) &&
        !ucn_i_ranges_overlap(j,sizeof(*j),out,bytes) &&
        !ucn_i_ranges_overlap(j->configuration_source,sizeof(*j->configuration_source),out,bytes) &&
        !ucn_i_ranges_overlap(p->identity,sizeof(*p->identity),out,bytes) &&
        !ucn_i_ranges_overlap(p->identity->domain_rules,p->identity->domain_rule_count*sizeof(*p->identity->domain_rules),out,bytes) &&
        !ucn_i_ranges_overlap(p->security,sizeof(*p->security),out,bytes) &&
        !ucn_i_ranges_overlap(p->persistence,sizeof(*p->persistence),out,bytes) &&
        !ucn_i_ranges_overlap(p->persistence->callback_gate,sizeof(*p->persistence->callback_gate),out,bytes) &&
        !ucn_i_ranges_overlap(p->callback_gate,sizeof(*p->callback_gate),out,bytes) &&
        (!p->admission || !ucn_i_ranges_overlap(p->admission,sizeof(*p->admission),out,bytes)) &&
        !ucn_i_ranges_overlap(p->security->acl_rules,p->security->acl_rule_count*sizeof(*p->security->acl_rules),out,bytes) &&
        !ucn_i_ranges_overlap(j->session_acl,j->session_acl_count*sizeof(*j->session_acl),out,bytes);
}
static bool actor_idle(ucn_i_native_dynamic_t *d, uint64_t now)
{
    bool active = true;
    return d && d->magic == DYNAMIC_MAGIC && d->root->lifecycle==UCN_LIFECYCLE_RUNNING &&
        now >= d->root->now && now < d->root->expires_at &&
        ucn_i_callback_gate_view(d->root->gate, &active, &d->claim) == UCN_OK && !active &&
        ucn_native_backend_running(d->native, &d->root->port) == UCN_OK;
}
bool ucn_i_native_dynamic_output_safe(const ucn_i_native_dynamic_t *d, const void *out, size_t bytes)
{
    uint16_t i;
    if (!d || !out || !bytes || ucn_i_ranges_overlap(d, sizeof(*d), out, bytes) ||
        (d->root->match && ucn_i_ranges_overlap(d->root->match,sizeof(*d->root->match),out,bytes)) ||
        ucn_i_ranges_overlap(d->facade_lifecycle.address,d->facade_lifecycle.bytes,out,bytes)) return false;
    for (i = 0U; i < d->root->neighbor_count; ++i) {
        const ucn_i_native_capability_t *c[2] = {d->current[i], d->pending[i]};
        unsigned j;
        if(d->reauth[i] && (ucn_i_ranges_overlap(d->reauth[i],sizeof(*d->reauth[i]),out,bytes) ||
            ucn_i_ranges_overlap(d->reauth[i]->configuration_source,sizeof(*d->reauth[i]->configuration_source),out,bytes) ||
            ucn_i_ranges_overlap(d->reauth[i]->session_acl,
                d->reauth[i]->session_acl_count*sizeof(*d->reauth[i]->session_acl),out,bytes))) return false;
        for (j = 0U; j < 2U; ++j) if (c[j]) {
            if(!borrowed_safe(c[j],out,bytes)) return false;
        }
    }
    return true;
}
static ucn_result_t selected(ucn_i_native_dynamic_t *d, uint16_t peer, uint64_t now)
{
    return ucn_i_native_capability_selected(d->current[peer], now,&d->reference,&d->cached,&d->profile);
}
static bool profile_supports(const ucn_i_native_dynamic_t *d,const ucn_i_security_candidate_t *c)
{
    /* Capability Hop bitmap bit1 denotes HMAC suite16; it is not bit16.
     * 能力位图使用Registry索引，不能把线上Suite ID直接作位移。 */
    return c->hop_profile==UCN_I_HOP_PROFILE_H1 && c->origin_tx.suite_id<32U && c->origin_rx.suite_id<32U &&
        c->hop_tx.suite_id==16U && c->hop_rx.suite_id==16U &&
        (d->profile.feature_bits&UCN_I_CAPABILITY_REQUIRED_BASE_FEATURES)==UCN_I_CAPABILITY_REQUIRED_BASE_FEATURES &&
        (d->profile.hop_suite_bits&UINT32_C(2)) &&
        (d->profile.e2e_suite_bits&(UINT32_C(1)<<c->origin_tx.suite_id)) &&
        (d->profile.e2e_suite_bits&(UINT32_C(1)<<c->origin_rx.suite_id));
}
static uint16_t frame_limit(uint16_t mtu,const ucn_i_link_capability_t *link)
{
    if(link->link_frame_mtu<mtu) mtu=(uint16_t)link->link_frame_mtu;
    if(link->processing_frame_mtu<mtu) mtu=(uint16_t)link->processing_frame_mtu;
    return mtu;
}
static ucn_result_t history(ucn_i_native_dynamic_t *d,uint16_t peer,const ucn_i_native_capability_t *leaf,
    ucn_i_route_link_ref_t *out,uint16_t *physical)
{
    const ucn_i_native_neighbor_t *n=&d->root->neighbors[peer];
    uint32_t generation; uint16_t mtu; bool ready; ucn_result_t r;
    r=ucn_i_adapter_link_snapshot(d->root->adapter,n->link_slot,&generation,&mtu,&ready);
    if(r!=UCN_OK || !ready || generation!=leaf->config.link_generation) return UCN_ERR_STATE;
    *physical=mtu;
    memset(out,0,sizeof(*out)); out->peer.address=n->facts.peer.address;
    out->peer.generation=n->facts.peer.binding_generation; memcpy(out->peer.principal,n->facts.peer.principal,16U);
    out->link_id=(uint16_t)(n->link_slot+1U); out->link_generation=generation;
    out->cost=1U; out->capability_bits=n->capability_bits;
    out->frame_mtu=frame_limit(frame_limit(mtu,&d->cached.record.link),&leaf->config.local_record.link);
    return d->root->control && out->frame_mtu<127U ? UCN_ERR_NO_SPACE : UCN_OK;
}
ucn_result_t ucn_i_native_dynamic_init(ucn_i_native_dynamic_t *d,
    ucn_i_native_routed_t *b, ucn_native_t *native,
    ucn_i_native_capability_t *const *peers, uint16_t count, uint64_t now)
{
    uint16_t i; const uint8_t *raw; size_t n; ucn_native_borrowed_range_t range;
    if (!d || !b || !native || !peers || count != b->neighbor_count || !count || count > UCN_I_NATIVE_NEIGHBORS ||
        ucn_i_ranges_overlap(d,sizeof(*d),b,sizeof(*b)) ||
        ucn_i_ranges_overlap(d,sizeof(*d),native,UCN_NATIVE_STORAGE_BYTES) ||
        ucn_i_ranges_overlap(d,sizeof(*d),b->adapter,sizeof(*b->adapter)) ||
        ucn_i_ranges_overlap(d,sizeof(*d),b->routes,sizeof(*b->routes)) ||
        ucn_i_ranges_overlap(d,sizeof(*d),b->gate,sizeof(*b->gate)) ||
        ucn_i_ranges_overlap(d,sizeof(*d),peers,count*sizeof(*peers)) ||
        (b->match && ucn_i_ranges_overlap(d,sizeof(*d),b->match,sizeof(*b->match)))) return UCN_ERR_ARGUMENT;
    raw = (const uint8_t *)d;
    for (n=0U;n<sizeof(*d);++n) if (raw[n]) return UCN_ERR_STATE;
    if (b->dynamic || b->lifecycle != UCN_LIFECYCLE_INITIALIZED || now != b->now ||
        ucn_native_backend_check_binding(native,&b->port) != UCN_OK) return UCN_ERR_STATE;
    if(ucn_native_backend_lifecycle_range(native,&range)!=UCN_OK) return UCN_ERR_STATE;
    if(ucn_i_ranges_overlap(d,sizeof(*d),range.address,range.bytes)) return UCN_ERR_ARGUMENT;
    for (i=0U;i<count;++i) {
        const ucn_i_native_neighbor_t *p=&b->neighbors[i];
        if (!peers[i] || !borrowed_safe(peers[i],d,sizeof(*d)) ||
            (b->match && !borrowed_safe(peers[i],b->match,sizeof(*b->match))) ||
            peers[i]->config.adapter != b->adapter || peers[i]->config.callback_gate != b->gate ||
            peers[i]->config.security != p->security || !same_handle(peers[i]->config.session,p->session) ||
            peers[i]->config.link_slot != p->link_slot || peers[i]->config.link_generation != p->facts.link_generation ||
            peers[i]->config.physical_peer != p->sender_discriminator) return UCN_ERR_ARGUMENT;
    }
    d->root=b; d->native=native; d->facade_lifecycle=range;
    for (i=0U;i<count;++i) {
        d->current[i]=peers[i];
        if (selected(d,i,now) != UCN_OK) { memset(d,0,sizeof(*d)); return UCN_ERR_STATE; }
        if(!profile_supports(d,&peers[i]->config.candidate) || b->neighbors[i].capability_bits!=3U) {
            memset(d,0,sizeof(*d)); return UCN_ERR_UNSUPPORTED;
        }
        d->predecessor[i]=d->reference;
        ucn_result_t r=history(d,i,peers[i],&d->peer_history[i],&d->physical_mtu[i]);
        if(r!=UCN_OK) { memset(d,0,sizeof(*d)); return r; }
    }
    d->magic=DYNAMIC_MAGIC; b->dynamic=d;
    return UCN_OK;
}
ucn_result_t ucn_i_native_dynamic_neighbor(ucn_i_native_dynamic_t *d,uint16_t peer,size_t bytes,uint64_t now)
{
    ucn_result_t r; uint32_t generation; uint16_t mtu; bool ready;
    if (!d || d->magic != DYNAMIC_MAGIC || peer>=d->root->neighbor_count) return UCN_ERR_STATE;
    r=selected(d,peer,now); if (r != UCN_OK) return r;
    r=ucn_i_adapter_link_snapshot(d->root->adapter,d->root->neighbors[peer].link_slot,&generation,&mtu,&ready);
    if(r!=UCN_OK || !ready || mtu!=d->physical_mtu[peer] || generation!=d->peer_history[peer].link_generation) return UCN_ERR_STATE;
    if(!profile_supports(d,&d->current[peer]->config.candidate)) return UCN_ERR_UNSUPPORTED;
    mtu=frame_limit(frame_limit(mtu,&d->cached.record.link),&d->current[peer]->config.local_record.link);
    return bytes<=mtu && (!d->root->control || mtu>=127U) ? UCN_OK : UCN_ERR_NO_SPACE;
}
ucn_result_t ucn_i_native_dynamic_endpoint(ucn_i_native_dynamic_t *d,uint16_t endpoint,uint64_t now)
{
    uint16_t i; const ucn_i_native_endpoint_t *e=&d->root->endpoints[endpoint];
    for (i=0U;i<d->root->neighbor_count;++i)
        if (d->root->neighbors[i].security==e->security &&
            !memcmp(&d->root->neighbors[i].session,&e->session,sizeof(e->session)))
            return ucn_i_native_dynamic_neighbor(d,i,0U,now);
    /* Independent multi-hop Origin Session remains owned by its own endpoint. */
    return UCN_OK;
}
ucn_result_t ucn_i_native_dynamic_message(ucn_i_native_dynamic_t *d,uint16_t endpoint,size_t bytes,uint64_t now,
    const uint8_t *tx_payload)
{
    uint16_t i; const ucn_i_native_endpoint_t *e=&d->root->endpoints[endpoint];
    if(tx_payload && d->retired_command_order[endpoint]) {
        uint32_t order;
        ucn_result_t r=ucn_native_backend_command_order(d->native,tx_payload,&order);
        if(r!=UCN_OK) return r;
        if(order<=d->retired_command_order[endpoint]) return UCN_ERR_ACCESS;
    }
    for(i=0U;i<d->root->neighbor_count;++i) if(d->root->neighbors[i].security==e->security &&
        same_handle(d->root->neighbors[i].session,e->session)) {
        ucn_result_t r=ucn_i_native_dynamic_neighbor(d,i,0U,now); if(r!=UCN_OK) return r;
        if(d->profile.max_message_class>UCN_I_MESSAGE_T8K || bytes>(32U<<d->profile.max_message_class)) return UCN_ERR_NO_SPACE;
    }
    return UCN_OK;
}
void ucn_i_native_dynamic_stop_session(ucn_i_native_dynamic_t *d,ucn_i_security_owner_t *owner,
    ucn_i_security_handle_t session,uint64_t now)
{
    uint16_t i;
    for (i=0U;i<d->root->neighbor_count;++i)
        if (d->current[i]->config.security==owner && same_handle(d->current[i]->config.session,session))
            (void)ucn_i_native_capability_stop(d->current[i],now);
}
ucn_result_t ucn_i_native_dynamic_step(ucn_i_native_dynamic_t *d)
{
    uint16_t slot; ucn_i_native_capability_t *c; ucn_result_t r;
    if (!d || d->magic!=DYNAMIC_MAGIC) return UCN_ERR_STATE;
    slot=(uint16_t)(d->cursor++ % (4U*d->root->neighbor_count));
    if ((slot%4U)>=2U) {
        ucn_i_native_reauth_t *reauth=d->reauth[slot/4U];
        if (!reauth) return UCN_OK;
        if (d->root->lifecycle!=UCN_LIFECYCLE_RUNNING) (void)ucn_i_native_reauth_stop(reauth,d->root->now);
        if ((slot%4U)==2U) {
            (void)ucn_i_native_reauth_retire_one(reauth,d->root->now);
            if (d->root->lifecycle==UCN_LIFECYCLE_RUNNING) (void)ucn_i_native_reauth_drive_one(reauth,d->root->now);
        } else (void)ucn_i_native_reauth_finish_durability(reauth,d->root->now);
        return UCN_OK;
    }
    c=(slot&1U)?d->pending[slot/4U]:d->current[slot/4U];
    if (!c) return UCN_OK;
    if (d->root->lifecycle!=UCN_LIFECYCLE_RUNNING) (void)ucn_i_native_capability_stop(c,d->root->now);
    r=ucn_i_native_capability_retire_one(c,d->root->now);
    if (r!=UCN_OK && r!=UCN_ERR_STATE && r!=UCN_ERR_NOT_FOUND) return r;
    if (d->root->lifecycle==UCN_LIFECYCLE_RUNNING) (void)ucn_i_native_capability_drive_one(c,d->root->now);
    return UCN_OK;
}
bool ucn_i_native_dynamic_quiet(ucn_i_native_dynamic_t *d)
{
    uint16_t i; bool q;
    for(i=0U;i<d->root->neighbor_count;++i) {
        if (ucn_i_native_capability_quiescent(d->current[i],&q)!=UCN_OK || !q) return false;
        if (d->pending[i] && (ucn_i_native_capability_quiescent(d->pending[i],&q)!=UCN_OK || !q)) return false;
        if (d->reauth[i] && (ucn_i_native_reauth_quiescent(d->reauth[i],&q)!=UCN_OK || !q)) return false;
    }
    return true;
}
ucn_result_t ucn_i_native_dynamic_receive(ucn_i_native_dynamic_t *d)
{
    uint16_t i; ucn_i_native_routed_t *b=d->root; ucn_i_native_capability_t *c;
    if (ucn_i_c0_decode(b->rx.frame,b->rx.frame_bytes,b->width,UCN_I_CONTROL_H1,&d->decoded)!=UCN_OK &&
        ucn_i_c0_decode(b->rx.frame,b->rx.frame_bytes,b->width,UCN_I_CONTROL_H0,&d->decoded)!=UCN_OK) return UCN_ERR_MALFORMED;
    for(i=0U;i<b->neighbor_count;++i)
        if(b->neighbors[i].link_slot==b->rx.link_slot && b->neighbors[i].sender_discriminator==b->rx.meta.sender_discriminator) break;
    if(i==b->neighbor_count) return UCN_ERR_ACCESS;
    if(d->decoded.opcode>=0x10U && d->decoded.opcode<=0x14U)
        return d->reauth[i]?ucn_i_native_reauth_receive_claimed(d->reauth[i],&b->rx,b->now):UCN_ERR_STATE;
    if (d->decoded.opcode<0x101U || d->decoded.opcode>0x108U) return UCN_ERR_NOT_FOUND;
    c=d->pending[i]?d->pending[i]:d->current[i];
    return ucn_i_native_capability_receive_claimed(c,&b->rx,b->now);
}
static UCN_I_STACK_PHASE bool reopened_attach_ready(const ucn_i_native_dynamic_t *d,uint16_t peer,
    const ucn_i_native_reauth_t *reauth)
{
    const ucn_i_native_neighbor_t *n=&d->root->neighbors[peer];
    uint32_t generation; uint16_t mtu,i; bool ready,drained;
    if(reauth->config.policy_generation!=n->facts.policy_generation) return false;
    /* This recovery lane never migrates a sibling peer on the same slot.
     * Require all physical holders gone again at the owning Root boundary. */
    for(i=0U;i<d->root->neighbor_count;++i)
        if(i!=peer && d->root->neighbors[i].link_slot==n->link_slot) return false;
    return ucn_i_adapter_link_snapshot(d->root->adapter,n->link_slot,&generation,&mtu,&ready)==UCN_OK &&
        ready && generation==reauth->config.link_generation && mtu==d->physical_mtu[peer] &&
        ucn_i_adapter_obligations_drained(d->root->adapter,&drained)==UCN_OK && drained;
}
ucn_result_t ucn_i_native_dynamic_attach_reauth(ucn_i_native_dynamic_t *d,uint16_t peer,
    ucn_i_native_reauth_t *reauth,uint64_t now)
{
    bool drained=false,quiet=false,reopened; ucn_i_native_neighbor_t *n; ucn_result_t r;
    if(!actor_idle(d,now) || peer>=d->root->neighbor_count || !reauth || d->reauth[peer]) return UCN_ERR_STATE;
    if(d->root->match && (ucn_i_ranges_overlap(d->root->match,sizeof(*d->root->match),reauth,sizeof(*reauth)) ||
        ucn_i_ranges_overlap(d->root->match,sizeof(*d->root->match),reauth->configuration_source,sizeof(*reauth->configuration_source)) ||
        ucn_i_ranges_overlap(d->root->match,sizeof(*d->root->match),reauth->session_acl,
            reauth->session_acl_count*sizeof(*reauth->session_acl)))) return UCN_ERR_ARGUMENT;
    n=&d->root->neighbors[peer];
    if(reauth->config.parents!=d->current[peer]->config.join_parents) return UCN_ERR_ARGUMENT;
    if(reauth->config.link_generation<n->facts.link_generation || !d->root->neighbor_fenced[peer])
        return UCN_ERR_STATE;
    reopened=reauth->config.link_generation!=n->facts.link_generation;
    r=ucn_i_native_routed_session_drained(d->root,d->native,n->security,n->session,&drained);
    if(r!=UCN_OK || !drained || ucn_i_native_capability_quiescent(d->current[peer],&quiet)!=UCN_OK || !quiet) return UCN_ERR_STATE;
    r=ucn_i_native_reauth_bindings_current(reauth,now,&d->established); if(r!=UCN_OK) return r;
    if(reopened && !reopened_attach_ready(d,peer,reauth)) return UCN_ERR_STATE;
    d->reauth[peer]=reauth; return UCN_OK;
}
static UCN_I_STACK_PHASE bool reopened_capability_same(ucn_i_native_dynamic_t *d,uint16_t peer,
    const ucn_i_native_capability_t *next)
{
    /* Canonical digest excludes C padding. A new Session and ingress Link
     * give the exchange fresh specificity without changing local policy. */
    d->cached.record=d->current[peer]->config.local_record;
    d->cached.record.link.link_instance_generation=next->config.link_generation;
    return ucn_i_capability_digest(&d->cached.record,d->cached.digest)==UCN_OK &&
        memcmp(d->cached.digest,next->local_digest,sizeof(d->cached.digest))==0;
}
ucn_result_t ucn_i_native_dynamic_stage(ucn_i_native_dynamic_t *d,uint16_t peer,
    ucn_i_native_capability_t *next,uint64_t now)
{
    ucn_i_native_neighbor_t *old; bool drained=false,q=false; ucn_result_t r;
    if (!actor_idle(d,now) || peer>=d->root->neighbor_count || !next || d->pending[peer]) return UCN_ERR_STATE;
    if(d->root->match && !borrowed_safe(next,d->root->match,sizeof(*d->root->match))) return UCN_ERR_ARGUMENT;
    old=&d->root->neighbors[peer];
    if (!d->reauth[peer] || ucn_i_native_reauth_session_current(d->reauth[peer],now,&d->established)!=UCN_OK ||
        !same_handle(d->established.session,next->config.session)) return UCN_ERR_STATE;
    if (!d->root->neighbor_fenced[peer] || next==d->current[peer] || next->stopped ||
        next->config.adapter!=d->root->adapter || next->config.callback_gate!=d->root->gate ||
        next->config.security!=old->security || next->config.join_parents!=d->current[peer]->config.join_parents ||
        next->config.capability_owner!=d->current[peer]->config.capability_owner ||
        next->config.link_slot!=old->link_slot || next->config.link_generation!=d->established.candidate.link_generation ||
        next->config.physical_peer!=old->sender_discriminator || !next->config.has_predecessor ||
        memcmp(&next->config.predecessor,&d->predecessor[peer],sizeof(d->predecessor[peer])) ||
        !same_binding(&next->config.candidate.local,&old->facts.local) ||
        !same_binding(&next->config.candidate.peer,&old->facts.peer)) return UCN_ERR_ARGUMENT;
    if(next->config.link_generation!=old->facts.link_generation && !reopened_capability_same(d,peer,next))
        return UCN_ERR_ARGUMENT;
    r=ucn_i_native_routed_session_drained(d->root,d->native,old->security,old->session,&drained);
    if(r!=UCN_OK || !drained || ucn_i_native_capability_quiescent(d->current[peer],&q)!=UCN_OK || !q) return UCN_ERR_STATE;
    r=ucn_i_security_session_candidate_get(old->security,next->config.session,&d->candidate);
    if(r!=UCN_OK || d->candidate.session_generation<=d->predecessor[peer].session_generation ||
        memcmp(&d->candidate,&next->config.candidate,sizeof(d->candidate))) return UCN_ERR_STATE;
    d->acl_blocked_service[peer]=0U;
    d->pending[peer]=next; return UCN_OK;
}
static ucn_result_t successor_direction(ucn_i_native_routed_t *b,
    ucn_i_security_owner_t *security,const ucn_i_security_candidate_t *c,uint8_t direction)
{
    ucn_result_t r;
    b->access.direction=direction;
    memcpy(b->access.context_fingerprint,c->origin_fingerprint,16U);
    r=ucn_i_security_authorize(security,&b->access,&b->current_facts);
    if(r!=UCN_OK) return r;
    memcpy(b->access.context_fingerprint,c->hop_fingerprint,16U);
    return ucn_i_security_authorize(security,&b->access,&b->current_facts);
}
static UCN_I_STACK_PHASE ucn_result_t successor_endpoint(ucn_i_native_dynamic_t *d,const ucn_i_native_capability_t *next,
    uint16_t slot,uint64_t now,uint16_t *acl_blocked_service)
{
    ucn_i_native_routed_t *b=d->root;
    const ucn_i_native_endpoint_t *e=&b->endpoints[slot];
    const ucn_i_security_candidate_t *c=&d->candidate;
    ucn_native_backend_service_requirements_t req;
    ucn_native_scope_t scope={0};
    ucn_result_t r;
    if(!b->endpoint_fenced[slot] || !b->endpoint_generation[slot]) return UCN_ERR_STATE;
    if(b->endpoint_generation[slot]==UINT32_MAX) return UCN_ERR_EXHAUSTED;
    scope.instance=b->instance; scope.slot=(uint16_t)(slot+1U); scope.generation=b->endpoint_generation[slot];
    r=ucn_native_backend_retired_service_requirements(d->native,e->service,e->source,scope,&req);
    if(r!=UCN_OK) return r;
    if(b->match) {
        for(uint16_t i=0;i<b->match->count;i++) {
            const ucn_i_native_match_config_t *m=&b->match->relations[i].config;
            if(m->control_slot==slot) { req.inbound=req.outbound=1; req.payload_bytes=UCN_I_MATCH_BYTES; break; }
            if(m->data_slot==slot) { req.inbound=m->rx_enabled; req.outbound=m->tx_enabled; req.payload_bytes=m->type.payload_bytes; break; }
        }
    }
    if(c->origin_level+1U<e->minimum || c->origin_level+1U<req.minimum) return UCN_ERR_SECURITY;
    if(req.payload_bytes) {
        size_t bytes=9U+2U*b->width+32U+req.payload_bytes;
        if(d->profile.max_message_class>UCN_I_MESSAGE_T8K || req.payload_bytes>(32U<<d->profile.max_message_class) ||
            bytes>d->retired_peer.frame_mtu) return UCN_ERR_NO_SPACE;
    }
    b->current_facts=e->facts; b->current_facts.now_us=now; b->current_facts.policy_generation=c->policy_generation;
    b->current_facts.link_generation=c->link_generation;
    r=ucn_i_security_c1_context_check(e->security,&next->config.session,&b->current_facts,c->origin_fingerprint,c->hop_fingerprint);
    if(r!=UCN_OK) return r;
    memset(&b->access,0,sizeof(b->access)); b->access.session=next->config.session; b->access.service_id=e->service;
    if(req.inbound || !req.outbound) {
        r=successor_direction(b,e->security,c,UCN_I_SECURITY_ACCESS_INBOUND);
        /* No associated channel: at least one complete direction is required. */
        if(!req.inbound && !req.outbound && r==UCN_ERR_ACCESS)
            r=successor_direction(b,e->security,c,UCN_I_SECURITY_ACCESS_OUTBOUND);
        if(r!=UCN_OK) {
            if(r==UCN_ERR_ACCESS) *acl_blocked_service=e->service;
            return r;
        }
    }
    if(!req.outbound) return UCN_OK;
    r=successor_direction(b,e->security,c,UCN_I_SECURITY_ACCESS_OUTBOUND);
    if(r==UCN_ERR_ACCESS) *acl_blocked_service=e->service;
    return r;
}
static UCN_I_STACK_PHASE ucn_result_t successor_ready(ucn_i_native_dynamic_t *d,uint16_t peer,uint64_t now)
{
    ucn_i_native_routed_t *b; ucn_i_native_neighbor_t *old; ucn_i_native_capability_t *next;
    uint16_t physical; bool drained=false; ucn_result_t r;
    if(peer>=d->root->neighbor_count || !d->root->neighbor_fenced[peer] ||
        !(next=d->pending[peer]) || !d->reauth[peer]) return UCN_ERR_STATE;
    b=d->root; old=&b->neighbors[peer];
    r=ucn_i_native_routed_session_drained(b,d->native,old->security,old->session,&drained);
    if(r!=UCN_OK || !drained) return UCN_ERR_STATE;
    r=ucn_i_native_capability_selected(next,now,&d->reference,&d->cached,&d->profile);
    if(r!=UCN_OK) return r;
    if(!profile_supports(d,&next->config.candidate)) return UCN_ERR_UNSUPPORTED;
    r=ucn_i_native_reauth_handoff_ready(d->reauth[peer],now,&d->established);
    if(r!=UCN_OK) return r;
    if(!same_handle(d->established.session,next->config.session) ||
        memcmp(&d->established.candidate,&next->config.candidate,sizeof(d->candidate))) return UCN_ERR_STATE;
    d->candidate=d->established.candidate;
    r=history(d,peer,next,&d->retired_peer,&physical); if(r!=UCN_OK) return r;
    return physical==d->physical_mtu[peer] ? UCN_OK : UCN_ERR_STATE;
}
ucn_result_t ucn_i_native_dynamic_repair_acl(ucn_i_native_dynamic_t *d,uint16_t peer,
    const ucn_i_security_acl_rule_t *rules,uint16_t count,uint64_t now)
{
    ucn_i_native_routed_t *b; const ucn_i_native_neighbor_t *old;
    ucn_result_t r;
    size_t bytes=count*sizeof(*rules);
    if(!actor_idle(d,now) || peer>=d->root->neighbor_count ||
        !d->acl_blocked_service[peer]) return UCN_ERR_STATE;
    b=d->root; old=&b->neighbors[peer];
    if(!rules || !count || count>UCN_I_SECURITY_SESSION_ACL_MAX ||
        ucn_i_ranges_overlap(b,sizeof(*b),rules,bytes) ||
        ucn_i_ranges_overlap(b->adapter,sizeof(*b->adapter),rules,bytes) ||
        ucn_i_ranges_overlap(b->routes,sizeof(*b->routes),rules,bytes) ||
        ucn_i_ranges_overlap(b->gate,sizeof(*b->gate),rules,bytes) ||
        ucn_i_ranges_overlap(b->control,sizeof(*b->control),rules,bytes) ||
        ucn_i_ranges_overlap(d->native,UCN_NATIVE_STORAGE_BYTES,rules,bytes) ||
        !ucn_i_native_dynamic_output_safe(d,rules,bytes)) return UCN_ERR_ARGUMENT;
    r=successor_ready(d,peer,now); if(r!=UCN_OK) return r;
    r=ucn_i_security_repair_staged_session_acl(old->security,&old->session,&d->established.session,
        rules,count,d->acl_blocked_service[peer],now);
    if(r==UCN_OK) {
        /* The serialized leaf's output-range checks must protect the same
         * snapshot now borrowed by Security, including after handoff. */
        d->reauth[peer]->session_acl=rules;
        d->reauth[peer]->session_acl_count=count;
        d->acl_blocked_service[peer]=0U;
    }
    return r;
}
ucn_result_t ucn_i_native_dynamic_commit(ucn_i_native_dynamic_t *d,uint16_t peer,uint64_t now)
{
    ucn_i_native_routed_t *b; ucn_i_native_neighbor_t *old; ucn_i_native_capability_t *next;
    uint16_t i,retired; uint32_t cutoff; ucn_result_t r;
    if(!actor_idle(d,now)) return UCN_ERR_STATE;
    r=successor_ready(d,peer,now); if(r!=UCN_OK) return r;
    b=d->root; old=&b->neighbors[peer]; next=d->pending[peer];
    d->acl_blocked_service[peer]=0U;
    for(i=0U;i<b->endpoint_count;++i) {
        if(b->endpoints[i].security!=old->security || !same_handle(b->endpoints[i].session,old->session)) continue;
        r=successor_endpoint(d,next,i,now,&d->acl_blocked_service[peer]); if(r!=UCN_OK) return r;
    }
    /* The idle facade snapshots all pre-handoff enqueues at one instant.
     * Publish this boundary only if route retirement also succeeds. This
     * excludes old commands without nesting the facade and route locks. */
    r=ucn_native_backend_command_order(d->native,NULL,&cutoff); if(r!=UCN_OK) return r;
    /* Route owner preflights its own pending reverse replies before erasing
     * any history. Nothing after this point takes a lock or can reject. */
    r=ucn_i_route_retire_peer_history(b->routes,&d->peer_history[peer],&retired); if(r!=UCN_OK) return r;
    ucn_i_native_reauth_publish_handoff(d->reauth[peer]);
    for(i=0U;i<b->endpoint_count;++i) {
        ucn_i_native_endpoint_t *e=&b->endpoints[i];
        if(e->security==old->security && same_handle(e->session,old->session)) {
            d->retired_command_order[i]=cutoff;
            e->session=next->config.session; e->facts.now_us=now; e->facts.policy_generation=d->candidate.policy_generation;
            e->facts.link_generation=d->candidate.link_generation;
            memcpy(e->fingerprint,d->candidate.origin_fingerprint,16U); ++b->endpoint_generation[i]; b->endpoint_fenced[i]=0U;
        }
    }
    old->session=next->config.session; old->facts.now_us=now; old->facts.policy_generation=d->candidate.policy_generation;
    old->facts.link_generation=d->candidate.link_generation;
    memcpy(old->fingerprint,d->candidate.hop_fingerprint,16U); memcpy(old->control_fingerprint,d->candidate.origin_fingerprint,16U);
    b->neighbor_fenced[peer]=0U; b->now=now;
    d->current[peer]=next; d->pending[peer]=NULL; d->predecessor[peer]=d->reference;
    d->peer_history[peer]=d->retired_peer;
    /* Peer authenticated traffic under the successor proves ACCEPT reception.
     * It is now safe to stop the cached reply, not to discard its real token. */
    return UCN_OK;
}
ucn_result_t ucn_i_native_dynamic_detach_reauth(ucn_i_native_dynamic_t *d,uint16_t peer,uint64_t now)
{
    bool quiet=false;
    if(!actor_idle(d,now) || peer>=d->root->neighbor_count || !d->reauth[peer] ||
        d->pending[peer] || d->root->neighbor_fenced[peer] || !d->reauth[peer]->handed_off) return UCN_ERR_STATE;
    if(ucn_i_native_reauth_quiescent(d->reauth[peer],&quiet)!=UCN_OK || !quiet) return UCN_ERR_STATE;
    d->reauth[peer]=NULL; return UCN_OK;
}
ucn_result_t ucn_i_native_dynamic_expire_pending(ucn_i_native_dynamic_t *d,uint16_t peer,uint64_t now)
{
    ucn_i_native_capability_t *next; ucn_i_native_reauth_t *reauth;
    const ucn_i_native_neighbor_t *old; ucn_i_capability_query_t exact;
    bool quiet=false; ucn_result_t r;
    if(!actor_idle(d,now) || peer>=d->root->neighbor_count || !d->root->neighbor_fenced[peer] ||
        !(next=d->pending[peer]) || !(reauth=d->reauth[peer]) || reauth->handed_off || !reauth->active ||
        !same_handle(reauth->session,next->config.session) ||
        next->reference.session_generation!=next->config.candidate.session_generation ||
        (!next->selected_ready && !d->pending_expiring[peer]) || now<next->now_us || now<reauth->now_us) return UCN_ERR_STATE;
    /* The received Discovery/Capability lease may end before the local
     * exchange deadline. Only a real exact-record timeout qualifies then. */
    if(!d->pending_expiring[peer] && now<next->config.deadline_us && now<next->config.candidate.expires_at_us) {
        r=ucn_i_capability_get(next->config.capability_owner,&next->reference,now,&d->cached);
        if(r!=UCN_ERR_TIMEOUT) return r==UCN_OK ? UCN_ERR_STATE : r;
    }
    old=&d->root->neighbors[peer];
    r=ucn_i_native_routed_session_drained(d->root,d->native,old->security,old->session,&quiet);
    if(r!=UCN_OK || !quiet) return UCN_ERR_STATE;
    /* Stop both leaves and fence the exact staged Security slot. The old
     * Native group and route history do not change. No TX retire/cancel here:
     * Native step owns the bounded, real physical terminal processing. */
    d->pending_expiring[peer]=1U;
    d->root->now=now;
    r=ucn_i_native_reauth_stop(reauth,now); if(r!=UCN_OK) return r;
    r=ucn_i_native_capability_stop(next,now); if(r!=UCN_OK) return r;
    /* The selected advertisement already replaced the prior Owner slot.
     * Revoke its exact record in place: never expose it again, but retain the
     * reference that the next authenticated replacement must prove. */
    exact.requested_generation=next->remote_record.capability_generation;
    memcpy(exact.known_digest,next->remote_digest,sizeof(exact.known_digest));
    r=ucn_i_capability_revoke(next->config.capability_owner,&next->reference,&exact); if(r!=UCN_OK) return r;
    if(ucn_i_native_capability_quiescent(next,&quiet)!=UCN_OK || !quiet ||
        ucn_i_native_reauth_quiescent(reauth,&quiet)!=UCN_OK || !quiet) return UCN_ERR_STATE;
    r=ucn_i_security_retire_fenced(old->security,next->config.session); if(r!=UCN_OK) return r;
    d->predecessor[peer]=next->reference;
    d->pending[peer]=NULL; d->reauth[peer]=NULL;
    d->acl_blocked_service[peer]=0U; d->pending_expiring[peer]=0U;
    return UCN_OK;
}
