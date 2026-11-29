#include "internal/ucn_native_routed_reauth.h"
#include "internal/ucn_native_match.h"
#include "internal/ucn_stack.h"
#include <string.h>

#define TRY(x) do { ucn_result_t result_=(x); if(result_!=UCN_OK) return result_; } while(0)
static void capture_base(ucn_i_routed_reauth_t *r);

static UCN_I_STACK_PHASE ucn_result_t read_base(ucn_i_routed_reauth_t *r,const ucn_i_security_candidate_t *actual)
{
    ucn_persist_domain_key_t key={0}; size_t bytes; uint32_t realm;
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    key.domain_kind=UCN_PERSIST_DOMAIN_SECURITY_HIGH_WATER; key.domain_id=r->config.domain_id;
    TRY(ucn_i_persistence_domain_get(r->config.persistence,key,&r->scratch.durable.domain));
    if(v->state!=UCN_PERSIST_DOMAIN_READY || v->pending || v->body_bytes!=UCN_I_SECURITY_RECORD_BYTES ||
       v->schema_id!=UCN_I_SECURITY_RECORD_SCHEMA_ID || v->schema_version!=UCN_I_SECURITY_RECORD_SCHEMA ||
       !v->record_generation || v->record_generation==UINT64_MAX || !v->current_transaction_id ||
       v->current_transaction_id==UINT64_MAX) return UCN_ERR_SECURITY;
    TRY(ucn_i_persistence_domain_copy_body(r->config.persistence,key,r->scratch.durable.body,
        UCN_I_SECURITY_RECORD_BYTES,&bytes));
    if(bytes!=UCN_I_SECURITY_RECORD_BYTES) return UCN_ERR_SECURITY;
    TRY(ucn_i_security_record_decode(r->scratch.durable.body,&r->scratch.durable.security_codec,&realm,
        &r->scratch.durable.decoded));
    if(realm!=r->config.security->realm_id) return UCN_ERR_SECURITY;
    if(!actual) return UCN_OK; /* cold path binds directly to the distinct capsule */
    TRY(ucn_i_security_record_encode(realm,actual,r->scratch.durable.original));
    return memcmp(r->scratch.durable.body,r->scratch.durable.original,bytes)?UCN_ERR_SECURITY:UCN_OK;
}

static uint32_t read32(const uint8_t *b)
{ return (uint32_t)b[0]<<24U | (uint32_t)b[1]<<16U | (uint32_t)b[2]<<8U | b[3]; }
static uint64_t read64(const uint8_t *b)
{ return (uint64_t)read32(b)<<32U | read32(b+4U); }

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_load_cold_session(ucn_i_routed_reauth_t *r)
{
    const uint8_t *b=r->config.capsule->evidence.body;
    const uint8_t *record=b+96U;
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    const ucn_i_security_candidate_t *decoded=&r->scratch.durable.decoded;
    TRY(read_base(r,NULL));
    if(v->record_generation!=read64(b+16U) || v->current_transaction_id!=read64(b+24U) ||
       memcmp(v->body_digest,b+32U,16U) || decoded->session_generation!=read32(record+104U) ||
       decoded->origin_tx.key_generation!=read32(record+108U) || decoded->origin_rx.key_generation!=read32(record+108U) ||
       decoded->session_generation==UINT32_MAX || decoded->origin_tx.key_generation==UINT32_MAX ||
       decoded->hop_profile!=UCN_I_HOP_PROFILE_H0) return UCN_ERR_SECURITY;
    r->actual=*decoded; r->old=*decoded;
    r->old.session_generation=read32(record+64U);
    r->old.origin_tx.key_generation=r->old.origin_rx.key_generation=read32(record+68U);
    memcpy(r->old.transcript_digest,record+72U,32U);
    capture_base(r);
    return UCN_OK;
}

static void capture_base(ucn_i_routed_reauth_t *r)
{
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    r->base.domain_id=r->config.domain_id;
    r->base.domain_generation=v->domain_generation;
    r->base.expected_record_generation=v->record_generation;
    r->base.next_transaction_id=v->current_transaction_id+1U;
    r->base.prior_session_generation=r->actual.session_generation;
    r->base.volatile_continuation=1U;
    memcpy(r->base.expected_body_digest,v->body_digest,16U);
}

ucn_result_t ucn_i_routed_reauth_load_base(ucn_i_routed_reauth_t *r)
{
    TRY(read_base(r,&r->actual));
    capture_base(r);
    return UCN_OK;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_revalidate_base(ucn_i_routed_reauth_t *r)
{
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    TRY(read_base(r,&r->actual));
    return v->domain_generation==r->base.domain_generation && v->record_generation==r->base.expected_record_generation &&
       v->current_transaction_id+1U==r->base.next_transaction_id && !memcmp(v->body_digest,r->base.expected_body_digest,16U)
       ? UCN_OK : UCN_ERR_SECURITY;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_recover_base(ucn_i_routed_reauth_t *r)
{
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    if(!r->config.initiator) return ucn_i_routed_reauth_revalidate_base(r);
    if(!r->v1_commit_observed || r->next.session_generation!=r->old.session_generation+1U ||
       r->next.origin_tx.key_generation!=r->old.origin_tx.key_generation+1U ||
       r->next.origin_rx.key_generation!=r->old.origin_rx.key_generation+1U ||
       memcmp(r->next.transcript_digest,r->v1_expected_digest,32U)) return UCN_ERR_SECURITY;
    TRY(read_base(r,&r->next));
    if(v->domain_generation!=r->base.domain_generation || v->record_generation!=r->v1_commit_record ||
       v->current_transaction_id!=r->v1_commit_tx || memcmp(v->body_digest,r->v1_commit_body_digest,16U))
        return UCN_ERR_SECURITY;
    r->actual=r->scratch.durable.decoded;
    capture_base(r);
    return UCN_OK;
}

static UCN_I_STACK_PHASE ucn_result_t submit(ucn_i_routed_reauth_t *r,uint64_t now)
{
    ucn_persistence_request_t *req=&r->scratch.durable.request;
    ucn_i_persist_record_meta_t *meta=&r->scratch.durable.meta;
    const ucn_i_security_requirement_view_t *q=&r->requirement;
    if(q->volatile_continuation>UINT16_MAX) return UCN_ERR_CONFIG;
    memset(req,0,sizeof(*req)); req->struct_size=sizeof(*req); req->api_version=UCN_PERSIST_API_VERSION;
    req->domain.domain_kind=UCN_PERSIST_DOMAIN_SECURITY_HIGH_WATER; req->domain.domain_id=q->domain_id;
    req->runtime_instance=q->runtime_instance; req->caller_owner_instance=q->caller_owner_instance;
    req->domain_generation=q->domain_generation; req->foundation_transaction_id=q->foundation_transaction_id;
    req->expected_record_generation=q->expected_record_generation;
    req->absolute_deadline_us=q->absolute_deadline_us<r->deadline?q->absolute_deadline_us:r->deadline;
    req->business_transition_digest=q->transition_fingerprint; req->canonical_body=q->canonical_body;
    req->body_bytes=q->body_bytes; req->schema_id=q->schema_id; req->schema_version=q->schema_version;
    req->operation_kind=q->operation_kind; memcpy(req->expected_body_digest,q->expected_body_digest,16U);
    req->volatile_continuation.runtime_instance=q->runtime_instance;
    req->volatile_continuation.owner_instance=q->caller_owner_instance;
    req->volatile_continuation.generation=(uint16_t)q->volatile_continuation;
    req->volatile_continuation.object_kind=UCN_OBJECT_KIND_SEND;
    memset(meta,0,sizeof(*meta)); meta->domain=req->domain;
    meta->record_generation=q->expected_record_generation+1U; meta->transaction_id=q->foundation_transaction_id;
    meta->body_bytes=q->body_bytes; meta->schema_id=q->schema_id; meta->schema_version=q->schema_version;
    meta->operation_kind=q->operation_kind;
    TRY(ucn_i_persist_body_digest(meta,q->canonical_body,r->scratch.durable.expected_digest,&r->scratch.durable.codec));
    if(r->config.capsule && !r->recovery) {
        ucn_i_routed_reauth_capsule_lane_t *lane=r->config.capsule;
        if(!lane->mode) return ucn_i_routed_reauth_capsule_prepare(r,meta->record_generation,meta->transaction_id,
            r->scratch.durable.expected_digest,now);
        if(lane->mode!=1U || read64(lane->evidence.body+16U)!=meta->record_generation ||
           read64(lane->evidence.body+24U)!=meta->transaction_id ||
           memcmp(lane->evidence.body+32U,r->scratch.durable.expected_digest,16U)) return UCN_ERR_SECURITY;
    }
    TRY(ucn_i_persistence_submit(r->config.persistence,req,now,&r->persistence_handle));
    r->work=UCN_I_REAUTH_WORK_SESSION;
    memcpy(r->pending_body_digest,r->scratch.durable.expected_digest,16U);
    return ucn_i_security_bind_persistence(r->config.security,r->successor,r->persistence_handle,r->scratch.durable.expected_digest);
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_after_capsule(ucn_i_routed_reauth_t *r,uint64_t now)
{
    TRY(ucn_i_routed_reauth_capsule_current(r));
    TRY(ucn_i_routed_reauth_revalidate_base(r));
    return submit(r,now);
}

void ucn_i_routed_reauth_discard_prepared(ucn_i_routed_reauth_t *r)
{
    if(ucn_i_security_fence(r->config.security,r->successor)==UCN_OK)
        (void)ucn_i_security_retire_fenced(r->config.security,r->successor);
}

static ucn_result_t verify_recovery_with_budget(void *context,const uint8_t principal[16],
    const uint8_t *message,size_t bytes,const uint8_t *proof,uint8_t proof_bytes)
{
    ucn_i_routed_reauth_t *r=context;
    /* Security holds the shared product callback gate for both signatures. */
    if(!r->callbacks) return UCN_ERR_EXHAUSTED;
    --r->callbacks;
    return r->config.verify(r->config.product_context,principal,message,bytes,proof,proof_bytes);
}

static UCN_I_STACK_PHASE ucn_result_t prepare_recovery(ucn_i_routed_reauth_t *r,uint64_t now)
{
    ucn_i_security_origin_recovery_call_t *call=&r->scratch.durable.recovery_call;
    if(r->callbacks<3U) return UCN_ERR_EXHAUSTED;
    --r->callbacks; /* Candidate/key Provider in addition to both signatures. */
    memset(call,0,sizeof(*call)); call->candidate=&r->next; call->actual=&r->actual; call->native_old=&r->old;
    call->durability=&r->base; call->local_record=r->scratch.durable.body; call->native_fence=r->config.predecessor;
    call->expected_v1_successor_digest=r->v1_expected_digest; call->record=&r->record.v2;
    call->challenge_proof=r->challenge_proof; call->response_proof=r->response_proof;
    call->started_us=r->started; call->parent_deadline_us=r->authority_deadline; call->now_us=now;
    call->initiator=r->config.initiator; call->proof_bytes=r->config.proof_bytes;
    call->verify_context=r; call->verify_identity=verify_recovery_with_budget;
    if(r->cold) return ucn_i_security_prepare_origin_cold(r->config.security,call,&r->scratch.durable.recovery_work,&r->successor);
    return ucn_i_security_prepare_origin_recovery(r->config.security,call,&r->scratch.durable.recovery_work,&r->successor);
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_persist(ucn_i_routed_reauth_t *r,uint64_t now)
{
    ucn_result_t result;
    bool fenced=false;
    if(r->cold) {
        if(r->config.capsule->mode!=2U || r->config.capsule->consumed_transaction!=read64(r->record.canonical+112U))
            return UCN_ERR_SECURITY;
        TRY(ucn_i_routed_reauth_capsule_current(r));
    }
    TRY(ucn_i_routed_reauth_revalidate_base(r));
    if(!r->cold) TRY(ucn_i_security_peer_is_fenced(r->config.security,&r->old.local,&r->old.peer,&fenced));
    if((!r->cold&&!fenced) || now>=r->deadline) return UCN_ERR_STATE;
    TRY(ucn_i_routed_reauth_gate_enter(r,true));
    result=r->config.configure_session_policy(r->config.product_context,&r->next,&r->session_acl,&r->session_acl_count);
    TRY(ucn_i_routed_reauth_gate_leave(r,result));
    if(r->cold) { TRY(ucn_i_routed_reauth_cold_policy(r)); }
    else { TRY(ucn_i_match_origin_policy_check(r->config.root,r->native,r->config.security,r->config.predecessor,
        &r->next,r->session_acl,r->session_acl_count)); }
    r->base.absolute_deadline_us=r->next.expires_at_us;
    if(r->recovery) { TRY(prepare_recovery(r,now)); }
    else {
        memcpy(r->scratch.durable.proof_pair,r->challenge_proof,r->config.proof_bytes);
        memcpy(r->scratch.durable.proof_pair+r->config.proof_bytes,r->response_proof,r->config.proof_bytes);
        /* V1 remains a strict +1 from its single exact durable predecessor. */
        TRY(ucn_i_security_prepare_static_session(r->config.security,&r->next,r->scratch.durable.proof_pair,
            (size_t)r->config.proof_bytes*2U,&r->base,now,&r->successor));
    }
    result=ucn_i_security_bind_session_acl(r->config.security,r->successor,r->session_acl,r->session_acl_count);
    if(result==UCN_OK) result=ucn_i_security_requirement_get(r->config.security,r->successor,&r->requirement);
    if(result==UCN_OK) result=submit(r,now);
    if(result!=UCN_OK && !r->work) {
        ucn_i_routed_reauth_discard_prepared(r);
    }
    return result;
}

static void project(ucn_i_routed_reauth_t *r)
{
    const ucn_persistence_proof_t *p=&r->scratch.durable.proof;
    const ucn_i_security_requirement_view_t *q=&r->requirement;
    ucn_i_security_durability_proof_t *d=&r->scratch.durable.projected;
    memset(d,0,sizeof(*d)); d->persistence_handle=r->persistence_handle;
    d->domain_id=p->domain.domain_id; d->record_generation=p->record_generation;
    d->foundation_transaction_id=p->foundation_transaction_id; d->witness_generation=p->witness_generation;
    d->transition_fingerprint=q->transition_fingerprint; d->runtime_instance=p->runtime_instance;
    d->body_bytes=p->body_bytes; d->volatile_continuation=q->volatile_continuation;
    d->persistence_owner_instance=p->persistence_owner_instance; d->caller_owner_instance=p->caller_owner_instance;
    d->domain_generation=p->domain_generation; d->schema_id=q->schema_id; d->schema_version=q->schema_version;
    d->operation_kind=p->operation_kind; memcpy(d->body_digest,p->body_digest,16U);
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_finish(ucn_i_routed_reauth_t *r,uint64_t now)
{
    ucn_persistence_step_result_t step;
    ucn_result_t terminal;
    if(r->work!=UCN_I_REAUTH_WORK_SESSION) return UCN_ERR_STATE;
    TRY(ucn_i_persistence_step(r->config.persistence,now,1U,&step));
    TRY(ucn_i_persistence_request_get(r->config.persistence,r->persistence_handle,&r->scratch.durable.view));
    if(r->scratch.durable.view.state==UCN_PERSIST_REQUEST_FAILED) {
        terminal=r->scratch.durable.view.terminal_result;
        TRY(ucn_i_security_fence(r->config.security,r->successor));
        TRY(ucn_i_persistence_request_retire(r->config.persistence,r->persistence_handle));
        r->failed=true; r->work=0U;
        (void)ucn_i_security_retire_fenced(r->config.security,r->successor);
        return terminal;
    }
    if(r->scratch.durable.view.state!=UCN_PERSIST_REQUEST_PROOF_READY) return UCN_OK;
    if(!r->active) {
        /* Persistence's provider can complete between visits. Revalidate the
         * live end-to-end parents after the actual proof is available. */
        if(r->failed || now>=r->deadline || ucn_i_routed_reauth_carrier_current(r,now)!=UCN_OK ||
           (r->cold && ucn_i_routed_reauth_capsule_current(r)!=UCN_OK)) {
            TRY(ucn_i_security_fence(r->config.security,r->successor)); r->failed=true;
        } else {
            TRY(ucn_i_persistence_proof_get(r->config.persistence,r->persistence_handle,&r->scratch.durable.proof));
            if(r->cold && !r->cold_accept_verified) {
                const ucn_persistence_proof_t *p=&r->scratch.durable.proof;
                const ucn_i_security_requirement_view_t *q=&r->requirement;
                if(p->record_generation!=q->expected_record_generation+1U || p->witness_generation!=p->record_generation ||
                   p->foundation_transaction_id!=q->foundation_transaction_id || p->domain.domain_id!=q->domain_id ||
                   p->runtime_instance!=q->runtime_instance || p->body_bytes!=q->body_bytes ||
                   p->operation_kind!=q->operation_kind || p->domain_generation!=q->domain_generation ||
                   p->domain.domain_kind!=UCN_PERSIST_DOMAIN_SECURITY_HIGH_WATER ||
                   p->persistence_owner_instance!=r->config.persistence->owner_instance ||
                   p->caller_owner_instance!=q->caller_owner_instance || memcmp(p->body_digest,r->pending_body_digest,16U)) {
                    r->failed=true;
                    return UCN_ERR_SECURITY;
                }
                /* Keep the exact Foundation Proof parked, and the Security
                 * slot unpublished, until the fresh signed Accept arrives. */
                r->cold_proof_ready=true;
                return UCN_OK;
            }
            project(r); r->current.now_us=now;
            TRY(ucn_i_security_activate(r->config.security,r->successor,&r->scratch.durable.projected,&r->current));
            r->active=1U;
            if(!r->recovery && r->config.initiator) {
                r->v1_commit_record=r->scratch.durable.proof.record_generation;
                r->v1_commit_tx=r->scratch.durable.proof.foundation_transaction_id;
                memcpy(r->v1_commit_body_digest,r->scratch.durable.proof.body_digest,16U);
                r->v1_commit_observed=true;
            }
        }
    }
    TRY(ucn_i_persistence_proof_retire(r->config.persistence,r->persistence_handle));
    r->work=0U;
    if(r->failed && !r->active) (void)ucn_i_security_retire_fenced(r->config.security,r->successor);
    return UCN_OK;
}
