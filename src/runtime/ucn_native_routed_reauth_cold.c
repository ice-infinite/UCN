#include "internal/ucn_native_routed_reauth.h"
#include "internal/ucn_stack.h"
#include <string.h>

#define TRY(x) do { ucn_result_t result_=(x); if(result_!=UCN_OK) return result_; } while(0)
#define BODY_BYTES UCN_I_ROUTED_REAUTH_CAPSULE_BYTES
#define SCHEMA UCN_I_ROUTED_REAUTH_CAPSULE_SCHEMA
#define VERSION UCN_I_ROUTED_REAUTH_CAPSULE_VERSION

static uint64_t get64(const uint8_t *b)
{ uint64_t v=0; for(size_t i=0;i<8U;i++) v=(v<<8U)|b[i]; return v; }
static void put64(uint8_t *b,uint64_t v)
{ for(size_t i=0;i<8U;i++) { b[7U-i]=(uint8_t)v; v>>=8U; } }
static void put32(uint8_t *b,uint32_t v)
{ b[0]=(uint8_t)(v>>24U); b[1]=(uint8_t)(v>>16U); b[2]=(uint8_t)(v>>8U); b[3]=(uint8_t)v; }

static ucn_persist_domain_key_t capsule_key(const ucn_i_routed_reauth_t *r)
{ ucn_persist_domain_key_t k={0}; k.domain_kind=UCN_PERSIST_DOMAIN_PRODUCT_CONFIG; k.domain_id=r->config.capsule_domain; return k; }

static UCN_I_STACK_PHASE ucn_result_t capsule_view(ucn_i_routed_reauth_t *r,bool busy)
{
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    TRY(ucn_i_persistence_domain_get(r->config.persistence,capsule_key(r),&r->scratch.durable.domain));
    return v->state==UCN_PERSIST_DOMAIN_READY && (busy || !v->pending) &&
        v->schema_id==SCHEMA && v->schema_version==VERSION && v->domain_generation?UCN_OK:UCN_ERR_SECURITY;
}

static UCN_I_STACK_PHASE ucn_result_t capsule_digest(ucn_i_routed_reauth_t *r,const uint8_t *body,
    uint64_t record,uint64_t transaction,uint8_t digest[16])
{
    ucn_i_persist_record_meta_t *m=&r->scratch.durable.meta;
    memset(m,0,sizeof(*m)); m->domain=capsule_key(r); m->record_generation=record; m->transaction_id=transaction;
    m->body_bytes=BODY_BYTES; m->schema_id=SCHEMA; m->schema_version=VERSION; m->operation_kind=SCHEMA;
    return ucn_i_persist_body_digest(m,body,digest,&r->scratch.durable.codec);
}

static UCN_I_STACK_PHASE ucn_result_t capsule_read(ucn_i_routed_reauth_t *r)
{
    size_t n;
    ucn_i_routed_reauth_capsule_lane_t *lane=r->config.capsule;
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    if(v->body_bytes!=BODY_BYTES || !v->record_generation || !v->current_transaction_id) return UCN_ERR_SECURITY;
    TRY(ucn_i_persistence_domain_copy_body(r->config.persistence,capsule_key(r),lane->readback.body,BODY_BYTES,&n));
    if(n!=BODY_BYTES) return UCN_ERR_SECURITY;
    TRY(capsule_digest(r,lane->readback.body,v->record_generation,v->current_transaction_id,r->scratch.durable.expected_digest));
    return memcmp(v->body_digest,r->scratch.durable.expected_digest,16U)?UCN_ERR_SECURITY:UCN_OK;
}

static UCN_I_STACK_PHASE ucn_result_t capsule_submit(ucn_i_routed_reauth_t *r,uint8_t work,uint64_t now)
{
    ucn_i_routed_reauth_capsule_lane_t *lane=r->config.capsule;
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    ucn_persistence_request_t *q=&r->scratch.durable.request;
    if(v->record_generation==UINT64_MAX || v->current_transaction_id==UINT64_MAX || now>=r->deadline) return UCN_ERR_STATE;
    lane->goal_record=v->record_generation+1U; lane->goal_tx=v->current_transaction_id+1U;
    lane->domain_generation=v->domain_generation;
    /* Self-validate canonical issuance before any media request. */
    TRY(ucn_i_routed_reauth_capsule_decode(lane->evidence.body,BODY_BYTES,&lane->readback));
    TRY(capsule_digest(r,lane->evidence.body,lane->goal_record,lane->goal_tx,lane->digest));
    memset(q,0,sizeof(*q)); q->struct_size=sizeof(*q); q->api_version=UCN_PERSIST_API_VERSION;
    q->domain=capsule_key(r); q->runtime_instance=r->config.persistence->runtime_instance;
    q->caller_owner_instance=r->config.capsule_owner; q->domain_generation=v->domain_generation;
    q->foundation_transaction_id=lane->goal_tx; q->expected_record_generation=v->record_generation;
    q->absolute_deadline_us=r->deadline; q->business_transition_digest=lane->goal_tx;
    q->canonical_body=lane->evidence.body; q->body_bytes=BODY_BYTES;
    q->schema_id=SCHEMA; q->schema_version=VERSION; q->operation_kind=SCHEMA;
    memcpy(q->expected_body_digest,v->body_digest,16U);
    q->volatile_continuation.runtime_instance=q->runtime_instance;
    q->volatile_continuation.owner_instance=q->caller_owner_instance;
    q->volatile_continuation.generation=1U; q->volatile_continuation.object_kind=UCN_OBJECT_KIND_SEND;
    TRY(ucn_i_persistence_submit(r->config.persistence,q,now,&r->persistence_handle));
    r->work=work;
    return UCN_OK;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_capsule_prepare(ucn_i_routed_reauth_t *r,uint64_t record,
    uint64_t transaction,const uint8_t digest[16],uint64_t now)
{
    ucn_i_routed_reauth_capsule_lane_t *lane=r->config.capsule;
    uint8_t *b=lane->evidence.body;
    if(r->cold || r->recovery || !r->config.initiator || lane->mode || r->work || r->record.canonical[1]!=2U)
        return UCN_ERR_STATE;
    /* Build the cross-domain pointer before capsule operations use scratch. */
    memset(b,0,BODY_BYTES); memcpy(b,"ORC1",4U); b[4U]=1U; b[5U]=1U; b[6U]=r->config.proof_bytes;
    put64(b+8U,r->config.domain_id); put64(b+16U,record); put64(b+24U,transaction);
    memcpy(b+32U,digest,16U); memcpy(b+48U,r->base.expected_body_digest,16U);
    memcpy(b+64U,r->frozen_authority.principal,16U); put32(b+80U,r->frozen_authority.authority_generation);
    memcpy(b+96U,r->record.canonical,UCN_I_ROUTED_REAUTH_RECORD_BYTES);
    memcpy(b+240U,lane->hello_proof,r->config.proof_bytes); memcpy(b+304U,r->challenge_proof,r->config.proof_bytes);
    TRY(capsule_view(r,false));
    if(r->scratch.durable.domain.record_generation || r->scratch.durable.domain.current_transaction_id ||
       r->scratch.durable.domain.body_bytes) return UCN_ERR_SECURITY;
    return capsule_submit(r,UCN_I_REAUTH_WORK_PREPARED,now);
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_capsule_load(ucn_i_routed_reauth_t *r)
{
    ucn_i_routed_reauth_capsule_lane_t *lane=r->config.capsule;
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    TRY(capsule_view(r,false)); TRY(capsule_read(r));
    if(v->record_generation!=1U || v->current_transaction_id!=1U) return UCN_ERR_SECURITY;
    TRY(ucn_i_routed_reauth_capsule_decode(lane->readback.body,BODY_BYTES,&lane->evidence));
    if(lane->evidence.body[5U]!=1U || lane->evidence.body[6U]!=r->config.proof_bytes ||
       get64(lane->evidence.body+8U)!=r->config.domain_id) return UCN_ERR_SECURITY;
    lane->mode=1U; lane->goal_record=v->record_generation; lane->goal_tx=v->current_transaction_id;
    lane->domain_generation=v->domain_generation; memcpy(lane->digest,v->body_digest,16U);
    return UCN_OK;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_capsule_current(ucn_i_routed_reauth_t *r)
{
    const ucn_i_routed_reauth_capsule_lane_t *lane=r->config.capsule;
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    TRY(capsule_view(r,false));
    if(!lane->mode || v->domain_generation!=lane->domain_generation || v->record_generation!=lane->goal_record ||
       v->current_transaction_id!=lane->goal_tx || memcmp(v->body_digest,lane->digest,16U)) return UCN_ERR_SECURITY;
    TRY(capsule_read(r));
    return memcmp(lane->evidence.body,lane->readback.body,BODY_BYTES)?UCN_ERR_SECURITY:UCN_OK;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_capsule_consume(ucn_i_routed_reauth_t *r,uint64_t transaction,uint64_t now)
{
    ucn_i_routed_reauth_capsule_lane_t *lane=r->config.capsule;
    if(!r->cold || r->work || lane->mode!=1U || transaction<=get64(lane->evidence.body+208U)) return UCN_ERR_STATE;
    TRY(ucn_i_routed_reauth_capsule_current(r));
    lane->evidence.body[5U]=2U; put64(lane->evidence.body+88U,transaction);
    lane->consumed_transaction=transaction;
    return capsule_submit(r,UCN_I_REAUTH_WORK_CONSUMED,now);
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_capsule_progress(ucn_i_routed_reauth_t *r,uint64_t now)
{
    ucn_persistence_step_result_t step;
    ucn_i_routed_reauth_capsule_lane_t *lane=r->config.capsule;
    const ucn_persistence_proof_t *p=&r->scratch.durable.proof;
    const ucn_persistence_domain_view_t *v=&r->scratch.durable.domain;
    uint8_t target;
    ucn_result_t status;
    if(r->work!=UCN_I_REAUTH_WORK_PREPARED && r->work!=UCN_I_REAUTH_WORK_CONSUMED) return UCN_ERR_STATE;
    target=(uint8_t)(r->work==UCN_I_REAUTH_WORK_PREPARED?1U:2U);
    TRY(ucn_i_persistence_step(r->config.persistence,now,1U,&step));
    TRY(ucn_i_persistence_request_get(r->config.persistence,r->persistence_handle,&r->scratch.durable.view));
    if(r->scratch.durable.view.state==UCN_PERSIST_REQUEST_FAILED) {
        status=r->scratch.durable.view.terminal_result;
        TRY(ucn_i_persistence_request_retire(r->config.persistence,r->persistence_handle));
        r->work=0U;
        return status;
    }
    if(r->scratch.durable.view.state!=UCN_PERSIST_REQUEST_PROOF_READY) return UCN_OK;
    status=ucn_i_persistence_proof_get(r->config.persistence,r->persistence_handle,&r->scratch.durable.proof);
    if(status==UCN_OK && (p->domain.domain_kind!=UCN_PERSIST_DOMAIN_PRODUCT_CONFIG || p->domain.domain_id!=r->config.capsule_domain ||
       p->runtime_instance!=r->config.persistence->runtime_instance || p->caller_owner_instance!=r->config.capsule_owner ||
       p->persistence_owner_instance!=r->config.persistence->owner_instance || p->domain_generation!=lane->domain_generation ||
       p->record_generation!=lane->goal_record || p->witness_generation!=lane->goal_record ||
       p->foundation_transaction_id!=lane->goal_tx || p->body_bytes!=BODY_BYTES || p->operation_kind!=SCHEMA ||
       memcmp(p->body_digest,lane->digest,16U))) status=UCN_ERR_SECURITY;
    if(status==UCN_OK) status=capsule_view(r,true);
    if(status==UCN_OK && (v->domain_generation!=lane->domain_generation || v->record_generation!=lane->goal_record ||
        v->current_transaction_id!=lane->goal_tx || p->active_slot!=v->active_slot ||
        memcmp(v->body_digest,lane->digest,16U))) status=UCN_ERR_SECURITY;
    if(status==UCN_OK) status=capsule_read(r);
    if(status==UCN_OK && memcmp(lane->evidence.body,lane->readback.body,BODY_BYTES)) status=UCN_ERR_SECURITY;
    TRY(ucn_i_persistence_proof_retire(r->config.persistence,r->persistence_handle));
    r->work=0U;
    if(status==UCN_OK) lane->mode=target;
    return status;
}

UCN_I_STACK_PHASE ucn_result_t ucn_i_routed_reauth_cold_policy(const ucn_i_routed_reauth_t *r)
{
    if(!r->cold || !r->session_acl || !r->session_acl_count || r->session_acl_count>UCN_I_SECURITY_SESSION_ACL_MAX)
        return UCN_ERR_CONFIG;
    for(uint16_t i=0;i<r->config.cold_service_count;i++) {
        const ucn_i_routed_reauth_service_template_t *t=&r->config.cold_services[i];
        bool in=false,out=false;
        if(r->next.origin_level+1U<t->minimum) return UCN_ERR_SECURITY;
        for(uint16_t j=0;j<r->session_acl_count;j++) {
            const ucn_i_security_acl_rule_t *rule=&r->session_acl[j];
            if(rule->service_id!=t->service || rule->protocol_opcode || rule->peer_binding_generation!=r->next.peer.binding_generation ||
               memcmp(rule->peer_principal,r->next.peer.principal,16U) || memcmp(rule->context_fingerprint,r->next.origin_fingerprint,16U)) continue;
            in=in || rule->direction==UCN_I_SECURITY_ACCESS_INBOUND;
            out=out || rule->direction==UCN_I_SECURITY_ACCESS_OUTBOUND;
        }
        if((t->inbound&&!in) || (t->outbound&&!out)) return UCN_ERR_ACCESS;
    }
    return UCN_OK;
}
