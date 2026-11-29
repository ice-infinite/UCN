#include "internal/ucn_native_match.h"
#include "internal/ucn_checked.h"
#include "internal/ucn_stack.h"
#include "native/ucn_native_service.h"
#include <string.h>

static uint64_t load_be(const uint8_t *p,unsigned n)
{
    uint64_t v=0; while(n--) v=(v<<8)|*p++; return v;
}
static void store_be(uint8_t *p,unsigned n,uint64_t v)
{
    while(n) { p[--n]=(uint8_t)v; v>>=8; }
}
static bool legal(const ucn_i_match_body_t *b)
{
    return b->kind>=1 && b->kind<=3 && b->service && b->service!=UINT16_MAX && b->generation &&
        b->transaction && b->type.schema_id && b->type.revision && b->type.payload_bytes && b->type.payload_bytes<=64;
}
size_t ucn_i_match_frame_budget(uint8_t width,const ucn_i_match_type_t *t)
{
    /* Ordinary header + existing Origin and per-hop protection.
     * A 64-byte business sample needs 109 at A1 even though M6 fits in 101. */
    return 9U+2U*width+32U+(t->payload_bytes>UCN_I_MATCH_BYTES?t->payload_bytes:UCN_I_MATCH_BYTES);
}
bool ucn_i_match_decode(const uint8_t *p,size_t n,ucn_i_match_body_t *o)
{
    ucn_i_match_body_t b={0};
    if(!p || !o || n!=UCN_I_MATCH_BYTES || ucn_i_ranges_overlap(p,n,o,sizeof(*o)) || p[0]!=1) return false;
    b.kind=p[1]; b.service=(uint16_t)load_be(p+2,2); b.type.schema_id=(uint32_t)load_be(p+4,4);
    b.type.revision=(uint16_t)load_be(p+8,2); b.type.payload_bytes=(uint16_t)load_be(p+10,2);
    b.generation=(uint32_t)load_be(p+12,4); b.transaction=load_be(p+16,8);
    if(!legal(&b)) return false;
    memcpy(b.type.fingerprint,p+24,32); *o=b; return true;
}
bool ucn_i_match_encode(const ucn_i_match_body_t *b,uint8_t *o,size_t n)
{
    if(!b || !o || n!=UCN_I_MATCH_BYTES || ucn_i_ranges_overlap(b,sizeof(*b),o,n) || !legal(b)) return false;
    o[0]=1; o[1]=b->kind; store_be(o+2,2,b->service); store_be(o+4,4,b->type.schema_id);
    store_be(o+8,2,b->type.revision); store_be(o+10,2,b->type.payload_bytes);
    store_be(o+12,4,b->generation); store_be(o+16,8,b->transaction); memcpy(o+24,b->type.fingerprint,32);
    return true;
}
uint64_t ucn_i_match_deadline(uint64_t now,uint64_t window,uint64_t until)
{
    if(now>=until || window>UINT64_MAX-now) return now;
    return now+window<until ? now+window : until;
}
void ucn_i_match_accept(ucn_i_match_relation_t *r,const ucn_i_match_body_t *b,uint64_t now)
{
    bool same;
    if(now>=r->until || b->generation!=r->generation) return;
    same=!memcmp(&r->config.type,&b->type,sizeof(b->type));
    if(b->kind==1 && r->config.rx_enabled) {
        if(r->rx.phase==UCN_I_MATCH_IDLE) {
            r->rx.transaction=b->transaction; r->rx.deadline=ucn_i_match_deadline(now,r->config.window_us,r->until);
            if(now>=r->rx.deadline) { r->rx.phase=UCN_I_MATCH_CLOSED; return; }
            if(!same) { r->rejected=b->type; r->rx.phase=UCN_I_MATCH_CLOSED; r->reply=3; }
            else { r->rx.phase=UCN_I_MATCH_READY; r->reply=2; }
        } else if(r->rx.phase==UCN_I_MATCH_READY && same && b->transaction==r->rx.transaction && now<r->rx.deadline) {
            r->reply=2;
        }
    } else if((b->kind==2 || b->kind==3) && r->config.tx_enabled && r->tx.phase==UCN_I_MATCH_WAIT &&
        now<r->tx.deadline && r->tx.transaction==b->transaction && same) {
        r->tx.phase=b->kind==2 ? UCN_I_MATCH_READY : UCN_I_MATCH_CLOSED;
    }
}

static bool scope_current(const ucn_i_native_routed_t *b,const ucn_i_match_relation_t *r,uint64_t now)
{
    return r->generation && now<r->until && !b->endpoint_fenced[r->config.data_slot] &&
        !b->endpoint_fenced[r->config.control_slot] &&
        b->endpoint_generation[r->config.data_slot]==r->data_epoch &&
        b->endpoint_generation[r->config.control_slot]==r->control_epoch;
}
bool ucn_i_match_private(const ucn_i_native_routed_t *b,uint16_t service)
{ return b->match && service==b->endpoints[b->match->relations[0].config.control_slot].service; }
bool ucn_i_match_channel(const ucn_i_native_routed_t *b,const ucn_native_channel_t *c)
{
    bool typed=false;
    if(ucn_i_match_private(b,c->service_id)) return false;
    for(uint16_t i=0;i<b->match->count;i++) {
        const ucn_i_match_relation_t *r=&b->match->relations[i];
        if(b->endpoints[r->config.data_slot].service!=c->service_id) continue;
        typed=true;
        if(r->config.type.schema_id!=c->schema_id || r->config.type.revision!=c->schema_revision ||
            r->config.type.payload_bytes!=c->payload_bytes) return false;
    }
    if(!typed) return true;
    if(c->source_count>UCN_NATIVE_SOURCES || c->target_count>UCN_NATIVE_TARGETS) return false;
    for(uint16_t j=0;j<c->source_count;j++) {
        bool found=!memcmp(&c->sources[j],&b->local,sizeof(b->local));
        for(uint16_t i=0;!found && i<b->match->count;i++) {
            const ucn_i_native_endpoint_t *e=&b->endpoints[b->match->relations[i].config.data_slot];
            found=e->service==c->service_id && !memcmp(&e->source,&c->sources[j],sizeof(e->source));
        }
        if(!found) return false;
    }
    for(uint16_t j=0;j<c->target_count;j++) {
        bool found=false;
        for(uint16_t i=0;!found && i<b->match->count;i++) {
            const ucn_native_publish_gate_t *g=&b->match->gates[i];
            found=g->service==c->service_id && !memcmp(&g->target,&c->targets[j],sizeof(g->target));
        }
        if(!found) return false;
    }
    return true;
}
bool ucn_i_match_data_ok(const ucn_i_native_routed_t *b,uint16_t slot,bool tx,uint64_t now,size_t bytes)
{
    if(ucn_i_match_private(b,b->endpoints[slot].service)) return false;
    for(uint16_t i=0;i<b->match->count;i++) {
        const ucn_i_match_relation_t *r=&b->match->relations[i];
        if(slot==r->config.data_slot) return scope_current(b,r,now) &&
            (bytes==SIZE_MAX || bytes==r->config.type.payload_bytes) && (tx?r->tx.phase:r->rx.phase)==UCN_I_MATCH_READY;
    }
    return true;
}
bool ucn_i_match_holder_ok(const ucn_i_native_routed_t *b)
{
    const ucn_i_native_match_t *m=b->match;
    if(b->tx_endpoint==UINT16_MAX) return true; /* existing opaque relay */
    if(!ucn_i_match_private(b,b->tx_service)) return ucn_i_match_data_ok(b,b->tx_endpoint,true,b->now,b->tx_payload_bytes);
    if(!m->holder_kind || m->holder>=m->count) return false;
    const ucn_i_match_relation_t *r=&m->relations[m->holder];
    return r->config.control_slot==b->tx_endpoint && scope_current(b,r,b->now) &&
        (m->holder_kind==1 ? r->tx.phase==UCN_I_MATCH_WAIT :
        (m->holder_kind==2 ? r->rx.phase==UCN_I_MATCH_READY :
            r->rx.phase==UCN_I_MATCH_CLOSED && r->rx.transaction!=0 && r->rx_ok));
}
static void close_match(ucn_i_match_relation_t *r)
{
    r->rx.phase=r->tx.phase=UCN_I_MATCH_CLOSED; r->reply=0; r->rx_ok=0; r->rx.transaction=0;
}
static uint8_t endpoint_bit(uint16_t slot) { return (uint8_t)(1U<<slot); }
void ucn_i_match_fence_endpoints(ucn_i_native_routed_t *b,uint8_t endpoints)
{
    ucn_i_native_match_t *m=b->match;
    for(uint16_t i=0;i<m->count;i++) {
        ucn_i_match_relation_t *r=&m->relations[i];
        if(!(endpoints&(endpoint_bit(r->config.data_slot)|endpoint_bit(r->config.control_slot)))) continue;
        /* The Facade already retires these scopes under its lock. A
         * concurrent publisher may read the snapshot until the next step;
         * maintenance must not write it outside the step exclusion. */
        close_match(r);
        if(m->holder==i) m->holder_kind=0U;
    }
}
ucn_result_t ucn_i_match_command_current(const ucn_i_native_match_t *m,uint16_t slot,const uint8_t *payload)
{
    uint32_t order;
    ucn_result_t result;
    if(!m->origin_command_cutoff[slot]) return UCN_OK;
    result=ucn_native_backend_command_order(m->origin_native,payload,&order);
    if(result!=UCN_OK) return result;
    return order>m->origin_command_cutoff[slot]?UCN_OK:UCN_ERR_ACCESS;
}

static bool same_handle(ucn_i_security_handle_t a,ucn_i_security_handle_t b)
{ return memcmp(&a,&b,sizeof(a))==0; }

static ucn_result_t origin_requirements(const ucn_i_native_routed_t *b,uint8_t group)
{
    bool typed=false;
    for(uint16_t i=0;i<b->match->count;i++) {
        const ucn_i_native_match_config_t *m=&b->match->relations[i].config;
        const uint8_t slots=endpoint_bit(m->data_slot)|endpoint_bit(m->control_slot);
        if(!(group&slots)) continue;
        if((group&slots)!=slots) return UCN_ERR_CONFIG;
        typed=true;
        if(m->origin_payload_limit<UCN_I_MATCH_BYTES || m->origin_payload_limit<m->type.payload_bytes ||
            ucn_i_match_frame_budget(b->width,&m->type)>UCN_ADAPTER_FRAME_BYTES) return UCN_ERR_NO_SPACE;
    }
    return typed?UCN_OK:UCN_ERR_NOT_FOUND;
}

static UCN_I_STACK_PHASE ucn_result_t origin_service_requirements(ucn_i_native_routed_t *b,ucn_native_t *native,
    uint16_t slot,const ucn_i_security_candidate_t *next,ucn_native_backend_service_requirements_t *req)
{
    const ucn_i_native_endpoint_t *e=&b->endpoints[slot];
    const ucn_native_scope_t scope={b->instance,b->endpoint_generation[slot],(uint16_t)(slot+1U),0U};
    ucn_result_t result;
    if(!b->endpoint_fenced[slot] || !scope.generation) return UCN_ERR_STATE;
    if(scope.generation==UINT32_MAX) return UCN_ERR_EXHAUSTED;
    if(memcmp(&e->facts.local,&next->local,sizeof(next->local)) ||
        memcmp(&e->facts.peer,&next->peer,sizeof(next->peer)) ||
        e->facts.policy_generation!=next->policy_generation || e->facts.link_generation!=next->link_generation ||
        !memcmp(e->fingerprint,next->origin_fingerprint,sizeof(e->fingerprint)))
        return UCN_ERR_SECURITY;
    result=ucn_native_backend_retired_service_requirements(native,e->service,e->source,scope,req);
    if(result!=UCN_OK) return result;
    for(uint16_t i=0;i<b->match->count;i++) {
        const ucn_i_native_match_config_t *m=&b->match->relations[i].config;
        if(m->control_slot==slot) { req->inbound=req->outbound=1U; req->payload_bytes=UCN_I_MATCH_BYTES; break; }
        if(m->data_slot==slot) { req->inbound=m->rx_enabled; req->outbound=m->tx_enabled; req->payload_bytes=m->type.payload_bytes; break; }
    }
    if(next->origin_level+1U<e->minimum || next->origin_level+1U<req->minimum) return UCN_ERR_SECURITY;
    if(req->payload_bytes>UCN_NATIVE_PAYLOAD_BYTES ||
        (req->payload_bytes && 9U+2U*b->width+32U+req->payload_bytes>UCN_ADAPTER_FRAME_BYTES)) return UCN_ERR_NO_SPACE;
    return UCN_OK;
}

static UCN_I_STACK_PHASE ucn_result_t origin_service(ucn_i_native_routed_t *b,ucn_native_t *native,
    uint16_t slot,const ucn_i_security_candidate_t *next,ucn_i_security_handle_t successor,uint64_t now)
{
    const ucn_i_native_endpoint_t *e=&b->endpoints[slot];
    ucn_native_backend_service_requirements_t req;
    ucn_result_t result=origin_service_requirements(b,native,slot,next,&req);
    if(result!=UCN_OK) return result;
    b->current_facts=e->facts; b->current_facts.now_us=now;
    result=ucn_i_security_c1_context_check(e->security,&successor,&b->current_facts,next->origin_fingerprint,NULL);
    if(result!=UCN_OK) return result;
    memset(&b->access,0,sizeof(b->access));
    b->access.session=successor; b->access.service_id=e->service;
    memcpy(b->access.context_fingerprint,next->origin_fingerprint,sizeof(b->access.context_fingerprint));
    if(req.inbound || !req.outbound) {
        b->access.direction=UCN_I_SECURITY_ACCESS_INBOUND;
        result=ucn_i_security_authorize(e->security,&b->access,&b->current_facts);
        /* A raw Endpoint without a Native Channel still needs at least one
         * allowed direction; the match configuration is never overridden. */
        if(req.inbound && result!=UCN_OK) return result;
        if(!req.outbound && result!=UCN_ERR_ACCESS) return result;
    }
    b->access.direction=UCN_I_SECURITY_ACCESS_OUTBOUND;
    return ucn_i_security_authorize(e->security,&b->access,&b->current_facts);
}

static ucn_result_t origin_group(const ucn_i_native_routed_t *b,ucn_i_security_owner_t *owner,
    ucn_i_security_handle_t predecessor,ucn_i_security_handle_t successor,uint8_t *group)
{
    const ucn_i_security_binding_t *peer=NULL;
    for(uint16_t i=0;i<b->endpoint_count;i++) {
        const ucn_i_native_endpoint_t *e=&b->endpoints[i];
        if(e->security!=owner) continue;
        if(same_handle(e->session,successor)) return UCN_ERR_STATE;
        if(same_handle(e->session,predecessor)) {
            *group|=endpoint_bit(i); peer=&e->facts.peer;
        }
    }
    if(!peer) return UCN_ERR_NOT_FOUND;
    for(uint16_t i=0;i<b->endpoint_count;i++) {
        const ucn_i_native_endpoint_t *e=&b->endpoints[i];
        if(!(*group&endpoint_bit(i)) && (e->facts.peer.address==peer->address ||
            !memcmp(e->facts.peer.principal,peer->principal,sizeof(peer->principal)))) return UCN_ERR_STATE;
    }
    for(uint16_t i=0;i<b->neighbor_count;i++) {
        const ucn_i_native_neighbor_t *n=&b->neighbors[i];
        if((n->security==owner && (same_handle(n->session,predecessor) || same_handle(n->session,successor))) ||
            n->facts.peer.address==peer->address || !memcmp(n->facts.peer.principal,peer->principal,sizeof(peer->principal)))
            return UCN_ERR_STATE;
    }
    return origin_requirements(b,*group);
}

ucn_result_t ucn_i_match_origin_group_check(const ucn_i_native_routed_t *b,ucn_i_security_owner_t *owner,
    ucn_i_security_handle_t predecessor)
{
    const ucn_i_security_handle_t none={0}; uint8_t group=0U;
    if(!b || !b->match || !owner || !predecessor.session_generation) return UCN_ERR_STATE;
    return origin_group(b,owner,predecessor,none,&group);
}

ucn_result_t ucn_i_match_origin_policy_check(ucn_i_native_routed_t *b,ucn_native_t *native,
    ucn_i_security_owner_t *owner,ucn_i_security_handle_t predecessor,const ucn_i_security_candidate_t *next,
    const ucn_i_security_acl_rule_t *rules,uint16_t count)
{
    const ucn_i_security_handle_t none={0}; uint8_t group=0U;
    ucn_result_t result;
    if(!next || !rules || !count || count>UCN_I_SECURITY_SESSION_ACL_MAX) return UCN_ERR_CONFIG;
    result=origin_group(b,owner,predecessor,none,&group);
    if(result!=UCN_OK) return result;
    for(uint16_t i=0;i<b->endpoint_count;i++) if(group&endpoint_bit(i)) {
        ucn_native_backend_service_requirements_t req;
        bool inbound=false,outbound=false;
        result=origin_service_requirements(b,native,i,next,&req);
        if(result!=UCN_OK) return result;
        for(uint16_t j=0;j<count;j++) {
            const ucn_i_security_acl_rule_t *r=&rules[j];
            if(r->service_id!=b->endpoints[i].service || r->protocol_opcode ||
               r->peer_binding_generation!=next->peer.binding_generation ||
               memcmp(r->peer_principal,next->peer.principal,16U) ||
               memcmp(r->context_fingerprint,next->origin_fingerprint,16U)) continue;
            if(r->direction==UCN_I_SECURITY_ACCESS_INBOUND) inbound=true;
            if(r->direction==UCN_I_SECURITY_ACCESS_OUTBOUND) outbound=true;
        }
        if((req.inbound&&!inbound) || (req.outbound&&!outbound) || (!inbound&&!outbound)) return UCN_ERR_ACCESS;
    }
    return UCN_OK;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_native_routed_handoff_origin(ucn_i_native_routed_t *b,
    ucn_native_t *native,ucn_i_security_owner_t *owner,ucn_i_security_handle_t predecessor,
    ucn_i_security_handle_t successor,uint64_t now)
{
    const ucn_i_security_candidate_t *next;
    uint32_t cutoff;
    uint8_t group=0U;
    bool drained=false;
    ucn_result_t result;
    if(!b || b->port.context!=b || !native || !owner) return UCN_ERR_ARGUMENT;
    if(!b->match || b->lifecycle!=UCN_LIFECYCLE_RUNNING || now<b->now || now>=b->expires_at ||
        same_handle(predecessor,successor)) return UCN_ERR_STATE;
    result=origin_group(b,owner,predecessor,successor,&group);
    if(result!=UCN_OK) return result;
    result=ucn_i_native_routed_session_drained(b,native,owner,predecessor,&drained);
    if(result!=UCN_OK) return result;
    if(!drained) return UCN_ERR_STATE;
    result=ucn_i_security_session_get(owner,predecessor,&b->session_view);
    if(result!=UCN_OK) return result;
    if(b->session_view.phase!=UCN_I_SECURITY_SESSION_FENCED) return UCN_ERR_STATE;
    /* ACTIVE is reachable only after exact Security durability proof. The
     * caller supplies handles, never facts or an authentication boolean. */
    result=ucn_i_security_session_candidate_get(owner,successor,&b->match->origin_successor);
    if(result!=UCN_OK) return result;
    next=&b->match->origin_successor;
    /* O1 authenticates the selected key and the existing C1 header, which
     * does not include the Origin generation. A different session handle
     * alone cannot keep retained old envelopes from authenticating. */
    if(next->session_generation<=b->session_view.session_generation || now>=next->expires_at_us ||
        next->policy_generation!=b->session_view.policy_generation || next->link_generation!=b->session_view.link_generation ||
        next->origin_tx.key_generation<=b->session_view.origin_tx_key_generation ||
        next->origin_rx.key_generation<=b->session_view.origin_rx_key_generation ||
        next->origin_level!=b->session_view.origin_level || next->hop_profile!=b->session_view.hop_profile ||
        next->address_width!=b->width)
        return UCN_ERR_SECURITY;
    for(uint16_t i=0;i<b->endpoint_count;i++) if(group&endpoint_bit(i)) {
        result=origin_service(b,native,i,next,successor,now);
        if(result!=UCN_OK) return result;
    }
    result=ucn_native_backend_command_order(native,NULL,&cutoff);
    if(result!=UCN_OK) return result;
    result=ucn_i_security_retire_fenced(owner,predecessor);
    if(result!=UCN_OK) return result;

    /* All fallible checks are complete. The serialized Coordinator publishes
     * only the entire group. No old raw Native command or Match Holder can be
     * applied to the new scopes; the next tick starts a fresh match. */
    ucn_i_match_fence_endpoints(b,group);
    b->match->origin_native=native;
    for(uint16_t i=0;i<b->endpoint_count;i++) if(group&endpoint_bit(i)) {
        ucn_i_native_endpoint_t *e=&b->endpoints[i];
        b->match->origin_command_cutoff[i]=cutoff;
        e->session=successor; e->facts.now_us=now;
        memcpy(e->fingerprint,next->origin_fingerprint,sizeof(e->fingerprint));
        ++b->endpoint_generation[i]; b->endpoint_fenced[i]=0U;
    }
    b->now=now;
    return UCN_OK;
}

static UCN_I_STACK_PHASE ucn_result_t refresh_one(ucn_i_native_routed_t *b,uint16_t index,uint64_t now)
{
    ucn_i_match_relation_t *r=&b->match->relations[index];
    ucn_native_publish_gate_t *g=&b->match->gates[index];
    uint32_t generation=0; uint64_t until=0;
    bool tx=false,rx=false;
    ucn_result_t result=ucn_i_match_parent(b,r,now,&until,&generation,&tx,&rx);
    g->generation=0;
    if(result!=UCN_OK) { close_match(r); return result; }
    if(generation>r->generation) {
        memset(&r->rx,0,sizeof(r->rx)); memset(&r->tx,0,sizeof(r->tx)); r->reply=0;
        r->until=until; r->generation=generation;
        r->data_epoch=b->endpoint_generation[r->config.data_slot]; r->control_epoch=b->endpoint_generation[r->config.control_slot];
    } else if(generation!=r->generation || !scope_current(b,r,now)) {
        close_match(r); return UCN_ERR_ACCESS;
    }
    if(until<r->until) r->until=until;
    r->rx_ok=rx;
    if(!rx) { r->rx.phase=UCN_I_MATCH_CLOSED; r->reply=0; r->rx.transaction=0; }
    if(!tx) r->tx.phase=UCN_I_MATCH_CLOSED;
    if(r->tx.phase==UCN_I_MATCH_WAIT && now>=r->tx.deadline) r->tx.phase=UCN_I_MATCH_CLOSED;
    if(now>=r->rx.deadline) r->reply=0;
    if(r->tx.phase==UCN_I_MATCH_READY) { g->generation=r->data_epoch; g->until=r->until; }
    return UCN_OK;
}
ucn_result_t ucn_i_match_start(ucn_i_native_routed_t *b,uint64_t now)
{
    for(uint16_t i=0;i<b->match->count;i++) {
        const ucn_i_match_relation_t *relation=&b->match->relations[i];
        ucn_result_t r=refresh_one(b,i,now); if(r!=UCN_OK) return r;
        if((relation->config.tx_enabled && relation->tx.phase==UCN_I_MATCH_CLOSED) ||
            (relation->config.rx_enabled && relation->rx.phase==UCN_I_MATCH_CLOSED)) return UCN_ERR_ACCESS;
    }
    return UCN_OK;
}
void ucn_i_match_refresh(ucn_i_native_routed_t *b)
{
    for(uint16_t i=0;i<b->match->count;i++) (void)refresh_one(b,i,b->now);
}
bool ucn_i_match_receive(ucn_i_native_routed_t *b,uint16_t slot)
{
    ucn_i_native_match_t *m=b->match;
    if(!ucn_i_match_private(b,b->endpoints[slot].service)) return false;
    if(b->rx.frame[1]!=(UCN_TRAFFIC_Q2<<6) || !ucn_i_match_decode(b->plaintext,b->plaintext_bytes,&m->body)) return true;
    for(uint16_t i=0;i<m->count;i++) {
        ucn_i_match_relation_t *r=&m->relations[i];
        if(slot!=r->config.control_slot || m->body.service!=b->endpoints[r->config.data_slot].service ||
            !scope_current(b,r,b->now)) continue;
        if(m->body.kind!=1 && !r->tx.sent) break;
        ucn_i_match_accept(r,&m->body,b->now);
        if(r->tx.phase==UCN_I_MATCH_READY) { m->gates[i].generation=r->data_epoch; m->gates[i].until=r->until; }
        break;
    }
    return true;
}
void ucn_i_match_drive(ucn_i_native_routed_t *b)
{
    ucn_i_native_match_t *m=b->match;
    for(uint16_t j=0;j<m->count;j++) {
        uint16_t i=(uint16_t)((m->cursor+j)%m->count);
        ucn_i_match_relation_t *r=&m->relations[i];
        if(!scope_current(b,r,b->now)) continue;
        if(r->tx.phase==UCN_I_MATCH_IDLE && r->config.tx_enabled) {
            r->tx.deadline=ucn_i_match_deadline(b->now,r->config.window_us,r->until);
            r->tx.transaction=((uint64_t)r->generation<<32)|b->endpoints[r->config.data_slot].service;
            r->tx.phase=b->now<r->tx.deadline ? UCN_I_MATCH_WAIT : UCN_I_MATCH_CLOSED;
        }
        uint8_t kind=0; ucn_i_match_direction_t *d;
        if(r->reply && b->now>=r->rx.next && b->now<r->rx.deadline && r->rx.attempts<r->config.max_attempts) kind=r->reply;
        else if(r->tx.phase==UCN_I_MATCH_WAIT && r->tx.attempts<r->config.max_attempts &&
            b->now>=r->tx.next && b->now<r->tx.deadline) kind=1;
        if(!kind) continue;
        if(m->holder_kind==kind && m->holder==i && (b->tx_live || b->tx_pending || b->tx_prepared)) continue;
        d=kind==1?&r->tx:&r->rx;
        m->body.kind=kind; m->body.service=b->endpoints[r->config.data_slot].service;
        m->body.transaction=d->transaction; m->body.generation=r->generation; m->body.type=kind==3?r->rejected:r->config.type;
        if(!ucn_i_match_encode(&m->body,m->wire,sizeof(m->wire))) continue;
        ++d->attempts; d->next=r->config.retry_us>UINT64_MAX-b->now?UINT64_MAX:b->now+r->config.retry_us;
        if(kind!=1) r->reply=0;
        if(ucn_i_match_stage(b,r,d->deadline)==UCN_OK) { m->holder=i; m->holder_kind=kind; }
        m->cursor=(uint16_t)((i+1U)%m->count); break;
    }
}
