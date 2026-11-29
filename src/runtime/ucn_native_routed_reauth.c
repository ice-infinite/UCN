#include "internal/ucn_native_routed_reauth.h"
#include "internal/ucn_native_match.h"
#include "internal/ucn_native_route_control.h"
#include "internal/ucn_native_dynamic.h"
#include "internal/ucn_checked.h"
#include "internal/ucn_stack.h"
#include <string.h>

#define MAGIC UINT32_C(0x55434F52)
#define TRY(x) do { ucn_result_t result_=(x); if(result_!=UCN_OK) return result_; } while(0)
enum { DORMANT, LISTEN, CHALLENGE, RESPONSE, COMMIT_I, COMMIT_R, ACCEPT, ACKING, FINISHED, COLD_STAGED };
static const uint8_t domain[]=UCN_I_ROUTED_REAUTH_SIGN_DOMAIN;
static const uint8_t domain2[]=UCN_I_ROUTED_REAUTH_V2_SIGN_DOMAIN;
static uint32_t get32(const uint8_t *p)
{ return (uint32_t)p[0]<<24U|(uint32_t)p[1]<<16U|(uint32_t)p[2]<<8U|p[3]; }
static uint64_t get64(const uint8_t *p) { return (uint64_t)get32(p)<<32U|get32(p+4U); }
static void put16(uint8_t *p,uint16_t v) { p[0]=(uint8_t)(v>>8U); p[1]=(uint8_t)v; }
static void put64(uint8_t *p,uint64_t v) { for(size_t i=0;i<8U;++i) { p[7U-i]=(uint8_t)v; v>>=8U; } }
static void put32(uint8_t *p,uint32_t v)
{ p[0]=(uint8_t)(v>>24U); p[1]=(uint8_t)(v>>16U); p[2]=(uint8_t)(v>>8U); p[3]=(uint8_t)v; }
static bool zeros(const uint8_t *p,size_t n) { while(n) if(p[--n]) return false; return true; }
static uint64_t earlier(uint64_t a,uint64_t b) { return a<b?a:b; }
static uint64_t retry_deadline(const ucn_i_routed_reauth_t *r,uint64_t now)
{ return now>=r->deadline || r->deadline-now<=r->config.retry_us?r->deadline:now+r->config.retry_us; }
static void encode_binding(uint8_t *p,const ucn_i_security_binding_t *b)
{ put32(p,b->address); put32(p+4U,b->binding_generation); memcpy(p+8U,b->principal,16U); }
static bool equal_binding(const ucn_i_identity_binding_view_t *p,const ucn_i_security_binding_t *b)
{ return p->address==b->address && p->binding_generation==b->binding_generation && !memcmp(p->principal,b->principal,16U); }
static size_t record_bytes(const ucn_i_routed_reauth_t *r)
{ return r->recovery?UCN_I_ROUTED_REAUTH_V2_RECORD_BYTES:UCN_I_ROUTED_REAUTH_RECORD_BYTES; }
static size_t signed_bytes(const ucn_i_routed_reauth_t *r) { return sizeof(domain)-1U+record_bytes(r); }
static ucn_result_t validate_cold_evidence(ucn_i_routed_reauth_t *r);

static bool match_budget_valid(const ucn_i_routed_reauth_config_t *c,uint64_t remaining)
{
    const ucn_i_native_match_t *m=c->root->match;
    if(!m) return c->cold_match_retry_us && remaining>c->timeout_us &&
        remaining-c->timeout_us>c->cold_match_retry_us;
    for(uint16_t i=0U;i<m->count;++i) {
        const ucn_i_native_match_config_t *mc=&m->relations[i].config;
        const ucn_i_native_endpoint_t *e=&c->root->endpoints[mc->data_slot];
        if(e->security!=c->security || memcmp(&e->session,&c->predecessor,sizeof(e->session))) continue;
        if(mc->window_us<=c->timeout_us || !mc->retry_us || remaining<=c->timeout_us ||
           remaining-c->timeout_us<=mc->retry_us ||
           c->timeout_us/mc->retry_us>=(uint64_t)(mc->max_attempts-1U)) return false;
    }
    return true;
}

ucn_result_t ucn_i_routed_reauth_gate_enter(ucn_i_routed_reauth_t *r,bool limited)
{
    ucn_result_t result;
    if(r->operation==UINT32_MAX || (limited && !r->callbacks)) return UCN_ERR_EXHAUSTED;
    r->claim.owner_instance=r->config.owner_instance; r->claim.operation_generation=1U;
    r->claim.operation_kind=0x0717U; r->claim.operation_id=++r->operation;
    result=ucn_i_callback_gate_enter(r->config.root->gate,&r->claim);
    if(result==UCN_OK && limited) --r->callbacks;
    return result;
}
ucn_result_t ucn_i_routed_reauth_gate_leave(ucn_i_routed_reauth_t *r,ucn_result_t result)
{ return ucn_i_callback_gate_leave(r->config.root->gate,&r->claim)==UCN_OK?result:UCN_ERR_STATE; }

static UCN_I_STACK_PHASE ucn_result_t check_parents(ucn_i_routed_reauth_t *r,uint64_t now)
{
    ucn_i_identity_authority_view_t *a=&r->scratch.parents.authority;
    ucn_i_identity_binding_view_t *l=&r->scratch.parents.local,*p=&r->scratch.parents.peer;
    ucn_i_identity_owner_t *id=r->config.identity;
    const uint16_t auth_owner=r->cold?r->config.cold_authority_owner:id->authority_owner_instance;
    const uint16_t persist_owner=r->cold?r->config.cold_identity_persistence_owner:id->persistence_owner_instance;
    ucn_result_t result;
    memset(a,0,sizeof(*a));
    TRY(ucn_i_routed_reauth_gate_enter(r,false));
    result=r->config.authority(r->config.product_context,now,a);
    TRY(ucn_i_routed_reauth_gate_leave(r,result));
    if(a->realm_id!=r->config.security->realm_id || a->runtime_instance!=r->config.security->runtime_instance || a->local_deadline_us<=now ||
       a->authority_owner_instance!=auth_owner || a->persistence_owner_instance!=persist_owner ||
       a->schema_id!=UCN_I_IDENTITY_AUTHORITY_SCHEMA_ID || a->schema_version!=1U ||
       !a->record_generation || a->witness_generation!=a->record_generation || !a->foundation_transaction_id ||
       !a->authority_generation || !a->lease_sequence || zeros(a->body_digest,16U) || zeros(a->principal,16U)) return UCN_ERR_SECURITY;
    if(r->cold) {
        memset(l,0,sizeof(*l)); memset(p,0,sizeof(*p));
        TRY(ucn_i_routed_reauth_gate_enter(r,false));
        result=r->config.current_binding(r->config.product_context,&r->old.local,now,l);
        if(result==UCN_OK) result=r->config.current_binding(r->config.product_context,&r->old.peer,now,p);
        TRY(ucn_i_routed_reauth_gate_leave(r,result));
        if(l->runtime_instance!=a->runtime_instance || p->runtime_instance!=a->runtime_instance ||
           l->schema_id!=UCN_I_IDENTITY_BINDING_SCHEMA_ID || p->schema_id!=UCN_I_IDENTITY_BINDING_SCHEMA_ID ||
           l->schema_version!=1U || p->schema_version!=1U || l->persistence_owner_instance!=persist_owner ||
           p->persistence_owner_instance!=persist_owner || !l->record_generation || !p->record_generation ||
           !l->foundation_transaction_id || !p->foundation_transaction_id ||
           l->witness_generation!=l->record_generation || p->witness_generation!=p->record_generation ||
           zeros(l->body_digest,16U) || zeros(p->body_digest,16U)) return UCN_ERR_SECURITY;
    } else {
        TRY(ucn_i_identity_binding_get(id,r->config.local,now,l));
        TRY(ucn_i_identity_binding_get(id,r->config.peer,now,p));
    }
    if(l->realm_id!=a->realm_id || p->realm_id!=a->realm_id || l->local_deadline_us<=now || p->local_deadline_us<=now ||
       l->authority_generation!=a->authority_generation || p->authority_generation!=a->authority_generation ||
       !equal_binding(l,&r->old.local) || !equal_binding(p,&r->old.peer)) return UCN_ERR_SECURITY;
    if(r->frozen_authority.record_generation &&
       (memcmp(a,&r->frozen_authority,sizeof(*a)) || memcmp(l,&r->frozen_local,sizeof(*l)) ||
        memcmp(p,&r->frozen_peer,sizeof(*p)))) return UCN_ERR_SECURITY;
    r->frozen_authority=*a; r->frozen_local=*l; r->frozen_peer=*p;
    r->authority_deadline=earlier(a->local_deadline_us,earlier(l->local_deadline_us,p->local_deadline_us));
    return UCN_OK;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_carrier_current(ucn_i_routed_reauth_t *r,uint64_t now)
{
    if(!r || r->magic!=MAGIC || r->failed || !r->started || now<r->started || now>=r->deadline ||
       r->config.root->lifecycle!=UCN_LIFECYCLE_RUNNING || (r->active && now>=r->next.expires_at_us)) return UCN_ERR_STATE;
    return check_parents(r,now);
}

static bool capsule_storage_safe(const ucn_i_routed_reauth_config_t *c,const ucn_i_routed_reauth_t *r)
{
    const ucn_i_routed_reauth_capsule_lane_t *lane=c->capsule;
    const ucn_i_native_routed_t *root=c->root;
    const size_t sz=sizeof(*lane);
    if(ucn_i_ranges_overlap(lane,sz,c,sizeof(*c)) || ucn_i_ranges_overlap(lane,sz,r,sizeof(*r)) ||
       ucn_i_ranges_overlap(lane,sz,root,sizeof(*root)) || ucn_i_ranges_overlap(lane,sz,root->adapter,sizeof(*root->adapter)) ||
       ucn_i_ranges_overlap(lane,sz,root->routes,sizeof(*root->routes)) || ucn_i_ranges_overlap(lane,sz,root->gate,sizeof(*root->gate)) ||
       ucn_i_ranges_overlap(lane,sz,c->security,sizeof(*c->security)) || ucn_i_ranges_overlap(lane,sz,c->persistence,sizeof(*c->persistence)) ||
       (c->identity && ucn_i_ranges_overlap(lane,sz,c->identity,sizeof(*c->identity))) ||
       (root->match && ucn_i_ranges_overlap(lane,sz,root->match,sizeof(*root->match))) ||
       (root->control && ucn_i_ranges_overlap(lane,sz,root->control,sizeof(*root->control))) ||
       (root->dynamic && !ucn_i_native_dynamic_output_safe(root->dynamic,lane,sz))) return false;
    for(uint16_t i=0U;i<root->neighbor_count;i++)
        if(ucn_i_security_borrowed_output_check(root->neighbors[i].security,lane,sz)!=UCN_OK) return false;
    for(uint16_t i=0U;i<root->endpoint_count;i++)
        if(ucn_i_security_borrowed_output_check(root->endpoints[i].security,lane,sz)!=UCN_OK) return false;
    return ucn_i_security_borrowed_output_check(c->security,lane,sz)==UCN_OK;
}

static ucn_result_t attach(ucn_i_routed_reauth_t *r,
    const ucn_i_routed_reauth_config_t *c,uint64_t now,bool cold)
{
    ucn_result_t result;
    if(!r || !c || !c->root || !c->security || !c->persistence || (!cold && !c->identity) ||
       ucn_i_ranges_overlap(r,sizeof(*r),c,sizeof(*c)) || ucn_i_ranges_overlap(r,sizeof(*r),c->root,sizeof(*c->root)) ||
       ucn_i_ranges_overlap(r,sizeof(*r),c->security,sizeof(*c->security)) ||
       ucn_i_ranges_overlap(r,sizeof(*r),c->persistence,sizeof(*c->persistence)) ||
       (c->identity && ucn_i_ranges_overlap(r,sizeof(*r),c->identity,sizeof(*c->identity)))) return UCN_ERR_ARGUMENT;
    if(c->root->port.context!=c->root || (!cold && !c->root->match) || !c->root->adapter || !c->root->routes || !c->root->gate)
        return UCN_ERR_STATE;
    if(ucn_i_ranges_overlap(r,sizeof(*r),c->root->adapter,sizeof(*c->root->adapter)) ||
       ucn_i_ranges_overlap(r,sizeof(*r),c->root->routes,sizeof(*c->root->routes)) ||
       ucn_i_ranges_overlap(r,sizeof(*r),c->root->gate,sizeof(*c->root->gate)) ||
       (c->root->match && ucn_i_ranges_overlap(r,sizeof(*r),c->root->match,sizeof(*c->root->match))) ||
       (c->root->control && ucn_i_ranges_overlap(r,sizeof(*r),c->root->control,sizeof(*c->root->control))) ||
       (c->root->dynamic && !ucn_i_native_dynamic_output_safe(c->root->dynamic,r,sizeof(*r))))
        return UCN_ERR_ARGUMENT;
    for(uint16_t i=0U;i<c->root->endpoint_count;++i)
        if(ucn_i_ranges_overlap(r,sizeof(*r),c->root->endpoints[i].security,sizeof(*c->security))) return UCN_ERR_ARGUMENT;
    for(uint16_t i=0U;i<c->root->neighbor_count;++i)
        if(ucn_i_ranges_overlap(r,sizeof(*r),c->root->neighbors[i].security,sizeof(*c->security))) return UCN_ERR_ARGUMENT;
    if(!zeros((const uint8_t *)r,sizeof(*r)) || c->root->reauth ||
       c->root->lifecycle!=UCN_LIFECYCLE_INITIALIZED || now!=c->root->now) return UCN_ERR_STATE;
    if(!c->root->reauth_service || c->root->gate!=c->security->provider_gate || !c->authority ||
       !c->sign || !c->verify || !c->fresh || !c->configure_session_policy || !c->owner_instance || !c->domain_id ||
       c->root->routes->realm!=c->security->realm_id ||
       (!cold && (c->security->realm_id!=c->identity->realm_id || c->security->runtime_instance!=c->identity->runtime_instance)) ||
       c->initiator>1U || c->proof_bytes<16U || c->proof_bytes>64U || c->attempt_cap<16U || c->attempt_cap>16383U ||
       !c->retry_us || c->timeout_us<=c->retry_us || c->session_lifetime_us<=c->timeout_us || c->session_lifetime_us>INT64_MAX ||
       now>UINT64_MAX-c->timeout_us || now>UINT64_MAX-c->session_lifetime_us) return UCN_ERR_CONFIG;
    if(c->capsule) {
        if(UCN_PERSIST_BODY_BYTES<UCN_I_ROUTED_REAUTH_CAPSULE_BYTES) return UCN_ERR_UNSUPPORTED;
        if(!c->initiator || !c->capsule_owner || !c->capsule_domain || c->capsule_domain==c->domain_id ||
           !capsule_storage_safe(c,r) || !zeros((const uint8_t *)c->capsule,sizeof(*c->capsule))) return UCN_ERR_CONFIG;
    } else if(c->capsule_owner || c->capsule_domain) return UCN_ERR_CONFIG;
    if(cold) {
        if(!c->capsule || c->identity || !c->current_binding || !c->cold_authority_owner ||
           !c->cold_identity_persistence_owner || !c->cold_services || !c->cold_service_count ||
           c->cold_service_count>UCN_I_SECURITY_SESSION_ACL_MAX || !c->initiator || c->root->match ||
           c->root->endpoint_count || c->root->forward_count || c->root->dynamic ||
           !zeros((const uint8_t *)&c->predecessor,sizeof(c->predecessor))) return UCN_ERR_CONFIG;
        if(ucn_i_ranges_overlap(r,sizeof(*r),c->cold_services,c->cold_service_count*sizeof(*c->cold_services)) ||
           ucn_i_ranges_overlap(c->capsule,sizeof(*c->capsule),c->cold_services,c->cold_service_count*sizeof(*c->cold_services)))
            return UCN_ERR_ARGUMENT;
        for(uint16_t i=0U;i<c->cold_service_count;i++) {
            const ucn_i_routed_reauth_service_template_t *s=&c->cold_services[i];
            if(!s->service || s->service==c->root->reauth_service || !s->payload_bytes || s->payload_bytes>UCN_NATIVE_PAYLOAD_BYTES ||
               (s->minimum!=UCN_NATIVE_ORIGIN_AUTH && s->minimum!=UCN_NATIVE_ENCRYPTED) ||
               s->inbound>1U || s->outbound>1U || (!s->inbound&&!s->outbound)) return UCN_ERR_CONFIG;
            for(uint16_t j=0U;j<i;j++) if(c->cold_services[j].service==s->service) return UCN_ERR_CONFIG;
        }
    } else {
        TRY(ucn_i_match_origin_group_check(c->root,c->security,c->predecessor));
    }
    if(!match_budget_valid(c,c->session_lifetime_us)) return UCN_ERR_CONFIG;
    TRY(ucn_i_security_borrowed_output_check(c->security,r,sizeof(*r)));
    r->config=*c; r->cold=cold; r->callbacks=(uint16_t)(4U*c->attempt_cap); r->tx_stage=UINT8_MAX;
    if(cold) {
        result=ucn_i_routed_reauth_capsule_load(r);
        if(result==UCN_OK) result=ucn_i_routed_reauth_load_cold_session(r);
    } else result=ucn_i_security_session_candidate_get(c->security,c->predecessor,&r->old);
    if(result==UCN_OK && (r->old.hop_profile!=UCN_I_HOP_PROFILE_H0 || (!cold && r->old.expires_at_us<=now) ||
       r->old.origin_tx.suite_id!=r->old.origin_rx.suite_id || r->old.origin_tx.key_id==r->old.origin_rx.key_id ||
       !r->old.origin_tx.key_generation || r->old.origin_tx.key_generation!=r->old.origin_rx.key_generation ||
       r->old.origin_tx.key_generation==UINT32_MAX || r->old.session_generation==UINT32_MAX)) result=UCN_ERR_SECURITY;
    if(result==UCN_OK && (memcmp(&r->old.local,&c->root->reauth_pair[c->initiator?0U:1U],sizeof(r->old.local)) ||
       memcmp(&r->old.peer,&c->root->reauth_pair[c->initiator?1U:0U],sizeof(r->old.peer)))) result=UCN_ERR_CONFIG;
    if(result==UCN_OK) result=check_parents(r,now);
    if(result==UCN_OK) {
        if(cold) result=validate_cold_evidence(r);
        else { r->actual=r->old; result=ucn_i_routed_reauth_load_base(r); }
    }
    if(result!=UCN_OK) { memset(r,0,sizeof(*r)); return result; }
    /* No pre-start transaction may freeze the authority deadline; the active
     * exchange captures it at the first signed Hello or explicit start. */
    if(!cold) memset(&r->frozen_authority,0,sizeof(r->frozen_authority));
    r->current.local=r->old.local; r->current.peer=r->old.peer; r->current.now_us=now;
    r->current.link_generation=r->old.link_generation; r->current.policy_generation=r->old.policy_generation;
    r->phase=c->initiator?DORMANT:LISTEN; r->magic=MAGIC; c->root->reauth=r;
    return UCN_OK;
}

ucn_result_t ucn_i_routed_reauth_attach(ucn_i_routed_reauth_t *r,const ucn_i_routed_reauth_config_t *c,uint64_t now)
{ return attach(r,c,now,false); }

ucn_result_t ucn_i_routed_reauth_cold_attach(ucn_i_routed_reauth_t *r,const ucn_i_routed_reauth_config_t *c,uint64_t now)
{ return !c || c->cold_h1?UCN_ERR_ARGUMENT:attach(r,c,now,true); }

ucn_result_t ucn_i_routed_reauth_cold_attach_silent(ucn_i_routed_reauth_t *r,const ucn_i_routed_reauth_config_t *c,uint64_t now)
{ return !c || !c->cold_h1?UCN_ERR_ARGUMENT:attach(r,c,now,true); }

static void make_record(ucn_i_routed_reauth_t *r)
{
    uint8_t *b=r->record.canonical;
    const bool init=r->config.initiator!=0U;
    uint32_t high_session=r->actual.session_generation,high_key=r->actual.origin_tx.key_generation;
    const uint8_t *high_digest=r->actual.transcript_digest;
    memset(b,0,sizeof(r->record));
    b[0]=r->recovery?2U:1U; b[2]=r->old.address_width; b[3]=r->old.origin_tx.suite_id;
    put32(b+4U,r->config.security->realm_id); put16(b+8U,r->config.root->reauth_service);
    put16(b+10U,init?r->old.origin_tx.key_id:r->old.origin_rx.key_id);
    put16(b+12U,init?r->old.origin_rx.key_id:r->old.origin_tx.key_id);
    encode_binding(b+16U,init?&r->old.local:&r->old.peer); encode_binding(b+40U,init?&r->old.peer:&r->old.local);
    if(r->recovery && !init) {
        ++high_session; ++high_key; high_digest=r->v1_expected_digest;
    }
    put32(b+64U,high_session); put32(b+68U,high_key);
    memcpy(b+72U,high_digest,32U);
    put32(b+104U,high_session+1U); put32(b+108U,high_key+1U);
    put64(b+136U,r->config.session_lifetime_us);
}

static ucn_result_t fresh(ucn_i_routed_reauth_t *r,uint64_t *nonce)
{
    ucn_result_t result;
    *nonce=0;
    TRY(ucn_i_routed_reauth_gate_enter(r,true));
    result=r->config.fresh(r->config.product_context,nonce);
    TRY(ucn_i_routed_reauth_gate_leave(r,result));
    return *nonce?UCN_OK:UCN_ERR_SECURITY;
}

static ucn_result_t signed_message(ucn_i_routed_reauth_t *r,const ucn_i_routed_reauth_round_record_t *record)
{
    if(record->canonical[0]==2U) {
        memcpy(r->message,domain2,sizeof(domain2)-1U);
        return ucn_i_routed_reauth_v2_record_encode(&record->v2,r->message+sizeof(domain2)-1U,UCN_I_ROUTED_REAUTH_V2_RECORD_BYTES);
    }
    memcpy(r->message,domain,sizeof(domain)-1U);
    return ucn_i_routed_reauth_record_encode(&record->v1,r->message+sizeof(domain)-1U,UCN_I_ROUTED_REAUTH_RECORD_BYTES);
}

static UCN_I_STACK_PHASE ucn_result_t validate_cold_evidence(ucn_i_routed_reauth_t *r)
{
    const uint8_t *e=r->config.capsule->evidence.body;
    uint8_t *p=r->incoming.canonical;
    ucn_result_t result;
    if(memcmp(e+64U,r->frozen_authority.principal,16U) || get32(e+80U)!=r->frozen_authority.authority_generation)
        return UCN_ERR_SECURITY;
    memcpy(p,e+96U,UCN_I_ROUTED_REAUTH_RECORD_BYTES);
    make_record(r);
    if(memcmp(p+2U,r->record.canonical+2U,62U) || memcmp(p+136U,r->record.canonical+136U,8U)) return UCN_ERR_SECURITY;
    TRY(signed_message(r,&r->incoming));
    TRY(ucn_i_sha256_256(r->message,UCN_I_ROUTED_REAUTH_MESSAGE_BYTES,r->v1_expected_digest,&r->scratch.wire.hash));
    if(memcmp(r->v1_expected_digest,r->actual.transcript_digest,32U) ||
       memcmp(r->v1_expected_digest,r->actual.origin_fingerprint,16U)) return UCN_ERR_SECURITY;
    r->old_transaction=get64(p+112U); r->old_initiator_nonce=get64(p+120U); r->old_responder_nonce=get64(p+128U);
    p[1U]=1U;
    TRY(signed_message(r,&r->incoming));
    TRY(ucn_i_routed_reauth_gate_enter(r,true));
    result=r->config.verify(r->config.product_context,r->old.peer.principal,r->message,
        UCN_I_ROUTED_REAUTH_MESSAGE_BYTES,e+304U,r->config.proof_bytes);
    TRY(ucn_i_routed_reauth_gate_leave(r,result));
    p[1U]=0U; memset(p+128U,0,8U);
    TRY(signed_message(r,&r->incoming));
    TRY(ucn_i_routed_reauth_gate_enter(r,true));
    result=r->config.verify(r->config.product_context,r->old.local.principal,r->message,
        UCN_I_ROUTED_REAUTH_MESSAGE_BYTES,e+240U,r->config.proof_bytes);
    return ucn_i_routed_reauth_gate_leave(r,result);
}

static ucn_result_t queue(ucn_i_routed_reauth_t *r,uint8_t stage)
{
    uint8_t n=0;
    size_t body=record_bytes(r),message=signed_bytes(r);
    uint8_t *proof=r->logical_tx+body+1U;
    ucn_result_t result;
    r->record.canonical[1]=stage;
    TRY(signed_message(r,&r->record));
    TRY(ucn_i_routed_reauth_gate_enter(r,true));
    result=r->config.sign(r->config.product_context,r->old.local.principal,r->message,message,proof,&n);
    TRY(ucn_i_routed_reauth_gate_leave(r,result));
    if(n!=r->config.proof_bytes) return UCN_ERR_SECURITY;
    /* A failed local identity-key selection must not advance durability. */
    TRY(ucn_i_routed_reauth_gate_enter(r,true));
    result=r->config.verify(r->config.product_context,r->old.local.principal,r->message,message,proof,n);
    TRY(ucn_i_routed_reauth_gate_leave(r,result));
    if(stage==1U) memcpy(r->challenge_proof,proof,n);
    if(stage==2U) memcpy(r->response_proof,proof,n);
    if(stage==0U && r->config.capsule && !r->recovery) memcpy(r->config.capsule->hello_proof,proof,n);
    memcpy(r->logical_tx,r->record.canonical,body); r->logical_tx[body]=n;
    r->tx_stage=stage; r->tx_bytes=(uint16_t)(body+1U+n); r->tx_index=0U; r->round_done=0U; r->retry_at=0U;
    return UCN_OK;
}

static ucn_result_t begin(ucn_i_routed_reauth_t *r,uint64_t now)
{
    uint64_t expires;
    if(now>UINT64_MAX-r->config.timeout_us || now>UINT64_MAX-r->config.session_lifetime_us) return UCN_ERR_EXHAUSTED;
    TRY(check_parents(r,now));
    TRY(ucn_i_routed_reauth_revalidate_base(r));
    expires=earlier(r->authority_deadline,r->config.root->expires_at);
    if(expires<=now || !match_budget_valid(&r->config,expires-now)) return UCN_ERR_TIMEOUT;
    r->started=now; r->deadline=earlier(r->authority_deadline,now+r->config.timeout_us);
    r->deadline=earlier(r->deadline,r->config.root->expires_at);
    return r->deadline>now?UCN_OK:UCN_ERR_STATE;
}

ucn_result_t ucn_i_routed_reauth_start(ucn_i_routed_reauth_t *r,ucn_native_t *native,uint64_t transaction,uint64_t now)
{
    uint64_t nonce;
    if(!r || r->magic!=MAGIC || !native || !transaction ||
       ucn_i_ranges_overlap(r,sizeof(*r),native,UCN_NATIVE_STORAGE_BYTES)) return UCN_ERR_ARGUMENT;
    if(r->cold || r->phase!=DORMANT || r->failed || !r->config.initiator || now<r->config.root->now ||
       r->config.root->lifecycle!=UCN_LIFECYCLE_RUNNING) return UCN_ERR_STATE;
    TRY(ucn_native_backend_check_binding(native,&r->config.root->port));
    TRY(begin(r,now)); TRY(fresh(r,&nonce));
    make_record(r); put64(r->record.canonical+112U,transaction); put64(r->record.canonical+120U,nonce);
    TRY(queue(r,0U)); r->native=native; r->phase=CHALLENGE;
    return UCN_OK;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_cold_start(ucn_i_routed_reauth_t *r,uint64_t transaction,uint64_t now)
{
    uint64_t nonce;
    if(!r || r->magic!=MAGIC || !r->cold || r->failed || r->phase!=DORMANT ||
       transaction<=r->old_transaction || now!=r->config.root->now || !now ||
       r->config.root->lifecycle!=UCN_LIFECYCLE_RUNNING) return UCN_ERR_STATE;
    if(r->config.cold_h1) {
        TRY(ucn_i_native_routed_silent_current(r->config.root,r->config.cold_h1_slot,r->config.cold_h1,now));
    }
    TRY(begin(r,now)); TRY(fresh(r,&nonce));
    if(nonce==r->old_initiator_nonce || nonce==r->old_responder_nonce) return UCN_ERR_REPLAY;
    r->recovery=true; make_record(r);
    put64(r->record.canonical+112U,transaction); put64(r->record.canonical+120U,nonce);
    r->phase=COLD_STAGED;
    return ucn_i_routed_reauth_capsule_consume(r,transaction,now);
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_rearm(ucn_i_routed_reauth_t *r,ucn_native_t *native,
    uint64_t transaction,uint64_t now)
{
    ucn_i_native_routed_t *root;
    uint64_t expires,nonce=0U;
    ucn_result_t result;
    bool drained;
    if(!r || r->magic!=MAGIC || !native || ucn_i_ranges_overlap(r,sizeof(*r),native,UCN_NATIVE_STORAGE_BYTES))
        return UCN_ERR_ARGUMENT;
    root=r->config.root;
    if(r->native!=native || root->lifecycle!=UCN_LIFECYCLE_RUNNING || now<root->now || r->work || r->active ||
       r->installed || r->recovery || !r->deadline || now<r->deadline || root->rx_live || root->reauth_tx ||
       root->reauth_tx_result==UCN_I_REAUTH_TX_WAIT) return UCN_ERR_STATE;
    if(r->deadline>UINT64_MAX-r->config.timeout_us || now-r->deadline>=r->config.timeout_us ||
       now>UINT64_MAX-r->config.timeout_us || now>UINT64_MAX-r->config.session_lifetime_us) return UCN_ERR_TIMEOUT;
    if(r->config.initiator) {
        if(r->phase!=ACCEPT || r->record.canonical[1]!=2U || !r->v1_commit_observed || !r->fenced ||
           !transaction || transaction<=get64(r->record.canonical+112U)) return UCN_ERR_SECURITY;
        TRY(ucn_i_native_routed_session_drained(root,native,r->config.security,r->config.predecessor,&drained));
        if(!drained) return UCN_ERR_STATE;
    } else if(r->phase!=RESPONSE || r->record.canonical[1]!=1U || !r->v1_challenge_retained ||
        r->v1_commit_observed || r->fenced || transaction) return UCN_ERR_SECURITY;
    if(r->record.canonical[0]!=1U || r->old.session_generation>=UINT32_MAX-1U ||
       r->old.origin_tx.key_generation>=UINT32_MAX-1U) return UCN_ERR_SECURITY;
    TRY(ucn_native_backend_check_binding(native,&root->port));
    TRY(check_parents(r,now));
    expires=earlier(r->authority_deadline,root->expires_at);
    if(expires<=now || !match_budget_valid(&r->config,expires-now)) return UCN_ERR_TIMEOUT;

    /* Keep exactly the previous authenticated transcript, not a claim that
     * the higher number exists. The low side never saw Response on the Wire. */
    r->incoming=r->record; r->incoming.canonical[1]=2U;
    TRY(signed_message(r,&r->incoming));
    TRY(ucn_i_sha256_256(r->message,UCN_I_ROUTED_REAUTH_MESSAGE_BYTES,r->v1_expected_digest,&r->scratch.wire.hash));
    TRY(ucn_i_routed_reauth_recover_base(r));
    r->old_transaction=get64(r->record.canonical+112U);
    r->old_initiator_nonce=get64(r->record.canonical+120U);
    r->old_responder_nonce=get64(r->record.canonical+128U);
    r->recovery=true; r->failed=false; r->started=now; r->deadline=now+r->config.timeout_us;
    r->callbacks=(uint16_t)(4U*r->config.attempt_cap); r->attempts=0U;
    r->tx_stage=UINT8_MAX; r->rx_mask=0U; r->tx_bytes=0U; r->round_done=0U; r->retry_at=0U;
    root->reauth_tx_result=UCN_I_REAUTH_TX_IDLE;
    if(!r->config.initiator) { r->phase=LISTEN; return UCN_OK; }
    result=fresh(r,&nonce);
    if(result==UCN_OK && nonce==r->old_initiator_nonce) result=UCN_ERR_REPLAY;
    if(result==UCN_OK) {
        make_record(r); put64(r->record.canonical+112U,transaction); put64(r->record.canonical+120U,nonce);
        result=queue(r,0U);
    }
    if(result!=UCN_OK) { r->failed=true; return result; }
    r->phase=CHALLENGE;
    return UCN_OK;
}

static bool permitted_stage(const ucn_i_routed_reauth_t *r,uint8_t stage)
{
    if(r->config.initiator) return (r->phase==CHALLENGE && stage==1U) || (r->phase==ACCEPT && stage==3U);
    return (r->phase==LISTEN && stage==0U) || (r->phase==RESPONSE && stage==2U) ||
        ((r->phase==ACKING || r->phase==FINISHED) && stage==2U);
}

void ucn_i_routed_reauth_take_carrier(ucn_i_routed_reauth_t *r,uint32_t source,const uint8_t *bytes,size_t length)
{
    ucn_i_routed_reauth_fragment_t *f=&r->scratch.wire.fragment;
    uint8_t bit;
    const uint64_t now=r->config.root->now;
    if(r->magic!=MAGIC || r->failed || source!=r->old.peer.address || (r->deadline && now>=r->deadline) ||
       ucn_i_routed_reauth_fragment_decode(bytes,length,f)!=UCN_OK || !permitted_stage(r,f->stage) ||
       f->total_bytes!=record_bytes(r)+1U+r->config.proof_bytes ||
       (r->recovery && f->transaction<=r->old_transaction) ||
       (r->phase!=LISTEN && f->transaction!=get64(r->record.canonical+112U))) return;
    if(r->rx_mask && now>=r->rx_until) r->rx_mask=0U;
    if(r->rx_mask && (r->rx_transaction!=f->transaction || r->rx_stage!=f->stage || r->rx_bytes!=f->total_bytes)) return;
    if(!r->rx_mask) {
        if(now>UINT64_MAX-r->config.timeout_us) return;
        r->rx_stage=f->stage; r->rx_bytes=f->total_bytes; r->rx_transaction=f->transaction;
        r->rx_until=now+r->config.timeout_us;
    }
    bit=(uint8_t)(1U<<f->index);
    /* Conflicting fragments cannot overwrite any already stored bytes. */
    if(r->rx_mask&bit) return;
    memcpy(r->logical_rx+(size_t)f->index*64U,f->data,f->data_bytes); r->rx_mask|=bit;
}

static ucn_result_t accept_message(ucn_i_routed_reauth_t *r,uint64_t now)
{
    const size_t body=record_bytes(r);
    const uint8_t stage=r->rx_stage,*b=r->incoming.canonical,*e=r->record.canonical,*proof=r->logical_rx+body+1U;
    ucn_result_t result;
    uint64_t nonce;
    if(r->phase==LISTEN) make_record(r);
    result=r->recovery?ucn_i_routed_reauth_v2_record_decode(r->logical_rx,body,&r->incoming.v2):
        ucn_i_routed_reauth_record_decode(r->logical_rx,body,&r->incoming.v1);
    if(result!=UCN_OK || b[1]!=stage || b[1]>3U || get64(b+112U)!=r->rx_transaction ||
       r->logical_rx[body]!=r->config.proof_bytes)
        return UCN_ERR_MALFORMED;
    for(size_t i=0;i<UCN_I_ROUTED_REAUTH_RECORD_BYTES;++i) {
        if(i==1U || (r->phase==LISTEN && i>=112U && i<128U) || (r->phase==CHALLENGE && i>=128U && i<136U)) continue;
        if(b[i]!=e[i]) return UCN_ERR_SECURITY;
    }
    if(r->recovery) {
        if(get64(b+120U)==r->old_initiator_nonce || (stage && get64(b+128U)==r->old_responder_nonce)) return UCN_ERR_REPLAY;
        if(r->phase==CHALLENGE) {
            if(get32(b+144U)!=r->old.session_generation || get32(b+148U)!=r->old.origin_tx.key_generation ||
               memcmp(b+152U,r->old.transcript_digest,32U)) return UCN_ERR_SECURITY;
        } else if(r->phase!=LISTEN && memcmp(b+144U,e+144U,40U)) return UCN_ERR_SECURITY;
    }
    if((r->phase==ACKING || r->phase==FINISHED) && memcmp(proof,r->response_proof,r->config.proof_bytes))
        return UCN_ERR_SECURITY;
    TRY(signed_message(r,&r->incoming)); TRY(ucn_i_routed_reauth_gate_enter(r,true));
    result=r->config.verify(r->config.product_context,r->old.peer.principal,r->message,signed_bytes(r),proof,r->config.proof_bytes);
    TRY(ucn_i_routed_reauth_gate_leave(r,result));
    if(r->phase==LISTEN) {
        result=r->recovery?ucn_i_routed_reauth_revalidate_base(r):begin(r,now);
        if(result==UCN_OK) result=fresh(r,&nonce);
        if(result!=UCN_OK) { r->failed=true; return result; }
        if(r->recovery && nonce==r->old_responder_nonce) { r->failed=true; return UCN_ERR_REPLAY; }
        r->record=r->incoming; put64(r->record.canonical+128U,nonce);
        if(r->recovery) {
            put32(r->record.canonical+144U,r->actual.session_generation);
            put32(r->record.canonical+148U,r->actual.origin_tx.key_generation);
            memcpy(r->record.canonical+152U,r->actual.transcript_digest,32U);
        }
        result=queue(r,1U);
        if(result!=UCN_OK) { r->failed=true; return result; }
        if(!r->recovery) r->v1_challenge_retained=true;
        r->phase=RESPONSE;
    } else if(r->phase==CHALLENGE) {
        r->record=r->incoming; memcpy(r->challenge_proof,proof,r->config.proof_bytes);
        result=queue(r,2U);
        if(result!=UCN_OK) { r->failed=true; return result; }
        r->phase=COMMIT_I;
    } else if(r->phase==RESPONSE) {
        r->record=r->incoming; memcpy(r->response_proof,proof,r->config.proof_bytes);
        r->tx_stage=UINT8_MAX; r->phase=COMMIT_R;
    } else if(r->phase==ACCEPT) r->phase=FINISHED;
    else if(r->round_done) r->retry_at=now;
    return UCN_OK;
}

static ucn_result_t prepare_successor(ucn_i_routed_reauth_t *r,uint64_t now)
{
    if(r->record.canonical[1]!=2U) return UCN_ERR_STATE;
    r->next=r->old;
    r->next.session_generation=get32(r->record.canonical+104U);
    r->next.origin_tx.key_generation=r->next.origin_rx.key_generation=get32(r->record.canonical+108U);
    r->next.expires_at_us=earlier(r->authority_deadline,r->started+r->config.session_lifetime_us);
    if(now>=r->next.expires_at_us) return UCN_ERR_TIMEOUT;
    TRY(signed_message(r,&r->record));
    TRY(ucn_i_sha256_256(r->message,signed_bytes(r),r->next.transcript_digest,&r->scratch.wire.hash));
    memcpy(r->next.origin_fingerprint,r->next.transcript_digest,16U);
    return UCN_OK;
}

static ucn_result_t send_fragment(ucn_i_routed_reauth_t *r,uint64_t now)
{
    ucn_i_native_routed_t *root=r->config.root;
    ucn_i_routed_reauth_fragment_t *f=&r->scratch.wire.fragment;
    size_t bytes,offset;
    ucn_result_t result;
    if(r->tx_stage==UINT8_MAX || (r->config.initiator && r->phase==FINISHED) || now<r->retry_at) return UCN_OK;
    if(r->attempts>=r->config.attempt_cap || r->sequence==UINT32_MAX) return UCN_ERR_EXHAUSTED;
    if(root->reauth_tx_result!=UCN_I_REAUTH_TX_IDLE) return UCN_OK;
    if(r->round_done) { r->round_done=0U; r->tx_index=0U; }
    offset=(size_t)r->tx_index*64U;
    memset(f,0,sizeof(*f)); f->stage=r->tx_stage; f->index=r->tx_index; f->total_bytes=r->tx_bytes;
    f->transaction=get64(r->record.canonical+112U);
    f->data_bytes=(uint8_t)((r->tx_bytes-offset)>64U?64U:r->tx_bytes-offset);
    memcpy(f->data,r->logical_tx+offset,f->data_bytes);
    TRY(ucn_i_routed_reauth_fragment_encode(f,r->scratch.wire.payload,sizeof(r->scratch.wire.payload),&bytes));
    result=ucn_i_routed_reauth_carrier_send(root,&r->current,r->sequence+1U,r->deadline,r->scratch.wire.payload,bytes);
    if(result==UCN_OK) { ++r->sequence; ++r->attempts; }
    else r->retry_at=retry_deadline(r,now);
    return UCN_OK;
}

static void retire_transport(ucn_i_routed_reauth_t *r,uint64_t now)
{
    ucn_i_native_routed_t *root=r->config.root;
    if(root->reauth_tx_result==UCN_I_REAUTH_TX_SUCCESS) {
        root->reauth_tx_result=UCN_I_REAUTH_TX_IDLE;
        if(++r->tx_index>=(r->tx_bytes+63U)/64U) {
            r->round_done=1U;
            r->retry_at=retry_deadline(r,now);
        }
    } else if(root->reauth_tx_result==UCN_I_REAUTH_TX_FAILED) {
        root->reauth_tx_result=UCN_I_REAUTH_TX_IDLE;
        r->retry_at=retry_deadline(r,now);
    }
}

static ucn_result_t abort_volatile(ucn_i_routed_reauth_t *r,ucn_result_t result)
{
    r->failed=true;
    if(r->active && !r->installed && !r->work) {
        const ucn_result_t fenced=ucn_i_security_fence(r->config.security,r->successor);
        if(fenced!=UCN_OK) return fenced;
        {
            const ucn_result_t retired=ucn_i_security_retire_fenced(r->config.security,r->successor);
            if(retired!=UCN_OK) return retired;
        }
        r->active=0U;
    }
    return result;
}

static UCN_I_STACK_PHASE ucn_result_t progress_capsule(ucn_i_routed_reauth_t *r,uint64_t now)
{
    uint8_t which=r->work;
    ucn_result_t result=ucn_i_routed_reauth_capsule_progress(r,now);
    if(r->work) return result;
    if(result==UCN_OK && !r->failed) {
        if(which==UCN_I_REAUTH_WORK_PREPARED) result=ucn_i_routed_reauth_after_capsule(r,now);
        else {
            result=ucn_i_routed_reauth_revalidate_base(r);
            if(result==UCN_OK) result=ucn_i_routed_reauth_capsule_current(r);
            if(result==UCN_OK) result=queue(r,0U);
            if(result==UCN_OK) r->phase=CHALLENGE;
        }
        if(result==UCN_OK) return UCN_OK;
    }
    if(which==UCN_I_REAUTH_WORK_PREPARED && !r->work) ucn_i_routed_reauth_discard_prepared(r);
    return abort_volatile(r,result==UCN_OK?UCN_ERR_STATE:result);
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_cold_take(ucn_i_routed_reauth_t *r,uint64_t now,ucn_i_security_handle_t *out)
{
    if(!r || r->magic!=MAGIC || !out || ucn_i_ranges_overlap(r,sizeof(*r),out,sizeof(*out))) return UCN_ERR_ARGUMENT;
    if(!r->cold || !r->installed || !r->active || r->failed || r->cold_taken || r->work ||
       r->config.root->rx_live || r->config.root->reauth_tx || now!=r->config.root->now || now>=r->next.expires_at_us)
        return UCN_ERR_STATE;
    if(ucn_i_ranges_overlap(r->config.capsule,sizeof(*r->config.capsule),out,sizeof(*out)) ||
       ucn_i_ranges_overlap(r->config.root,sizeof(*r->config.root),out,sizeof(*out)) ||
       ucn_i_ranges_overlap(r->config.persistence,sizeof(*r->config.persistence),out,sizeof(*out))) return UCN_ERR_ARGUMENT;
    TRY(ucn_i_security_borrowed_output_check(r->config.security,out,sizeof(*out)));
    TRY(check_parents(r,now)); TRY(ucn_i_routed_reauth_capsule_current(r)); TRY(ucn_i_routed_reauth_cold_policy(r));
    r->current.now_us=now;
    TRY(ucn_i_security_c1_context_check(r->config.security,&r->successor,&r->current,r->next.origin_fingerprint,NULL));
    *out=r->successor; r->cold_taken=true;
    return UCN_OK;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_step(ucn_i_routed_reauth_t *r,ucn_native_t *native,uint64_t now)
{
    ucn_i_native_routed_t *root;
    ucn_result_t result;
    bool drained;
    if(!r || r->magic!=MAGIC || (r->cold?native!=NULL:!native) ||
       (native && ucn_i_ranges_overlap(r,sizeof(*r),native,UCN_NATIVE_STORAGE_BYTES)))
        return UCN_ERR_ARGUMENT;
    root=r->config.root;
    if(now!=root->now || (r->native && native!=r->native)) return UCN_ERR_STATE;
    if(!r->cold) { TRY(ucn_native_backend_check_binding(native,&root->port)); r->native=native; }
    retire_transport(r,now);
    if(r->work) {
        if(r->failed || now>=r->deadline || root->lifecycle!=UCN_LIFECYCLE_RUNNING || check_parents(r,now)!=UCN_OK) r->failed=true;
        if(r->work!=UCN_I_REAUTH_WORK_SESSION) return progress_capsule(r,now);
        result=ucn_i_routed_reauth_finish(r,now);
        if(result!=UCN_OK || (r->work && !(r->cold && r->cold_proof_ready && !r->failed))) return result;
        if(r->failed) return UCN_ERR_STATE;
        if(r->config.initiator) { if(r->phase!=FINISHED) r->phase=ACCEPT; }
        else {
            result=ucn_i_match_origin_policy_check(root,native,r->config.security,r->config.predecessor,
                &r->next,r->session_acl,r->session_acl_count);
            if(result==UCN_OK) result=queue(r,3U);
            if(result!=UCN_OK) return abort_volatile(r,result);
            r->phase=ACKING;
        }
    }
    if(r->phase==DORMANT) return UCN_OK;
    if(r->failed || root->lifecycle!=UCN_LIFECYCLE_RUNNING) return abort_volatile(r,UCN_ERR_STATE);
    if(r->deadline && now>=r->deadline) return r->installed?UCN_OK:abort_volatile(r,UCN_ERR_TIMEOUT);
    if(root->reauth_tx_result==UCN_I_REAUTH_TX_WAIT) return UCN_OK;
    if(r->rx_mask && r->rx_mask==(uint8_t)((1U<<((r->rx_bytes+63U)/64U))-1U)) {
        result=accept_message(r,now); r->rx_mask=0U;
        if(r->failed) return abort_volatile(r,result);
        if(result!=UCN_OK && result!=UCN_ERR_SECURITY && result!=UCN_ERR_MALFORMED && result!=UCN_ERR_REPLAY) return result;
    }
    if(r->phase==LISTEN) return UCN_OK;
    result=check_parents(r,now);
    if(result!=UCN_OK) return abort_volatile(r,result);
    if(r->phase==COMMIT_I || r->phase==COMMIT_R) {
        if(!r->fenced) {
            result=ucn_i_routed_reauth_revalidate_base(r);
            if(result!=UCN_OK) return abort_volatile(r,result);
            if(!r->cold) { TRY(ucn_i_native_routed_fence_session(root,native,r->config.security,r->config.predecessor,now)); }
            r->fenced=true;
        }
        if(r->cold) drained=!root->reauth_tx && !root->rx_live;
        else { TRY(ucn_i_native_routed_session_drained(root,native,r->config.security,r->config.predecessor,&drained)); }
        if(!drained) return UCN_OK;
        TRY(prepare_successor(r,now));
        result=ucn_i_routed_reauth_persist(r,now);
        if(result!=UCN_OK) r->failed=true;
        return result;
    }
    if(!r->installed && ((r->phase==ACKING && r->round_done) || r->phase==FINISHED)) {
        if(r->cold) {
            if(!r->cold_proof_ready || !r->work) return abort_volatile(r,UCN_ERR_SECURITY);
            r->cold_accept_verified=true;
            result=ucn_i_routed_reauth_finish(r,now);
            if(result!=UCN_OK || r->work) return result;
            result=r->active?ucn_i_routed_reauth_capsule_current(r):UCN_ERR_SECURITY;
            if(result==UCN_OK) result=ucn_i_routed_reauth_cold_policy(r);
        } else result=ucn_i_native_routed_handoff_origin(root,native,r->config.security,r->config.predecessor,r->successor,now);
        if(result!=UCN_OK) return abort_volatile(r,result);
        r->installed=1U;
    }
    result=send_fragment(r,now);
    if(result==UCN_ERR_EXHAUSTED) return r->installed?UCN_OK:abort_volatile(r,result);
    return result;
}
