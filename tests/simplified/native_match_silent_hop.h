/* Test product media and fixed provisioning. Peer Reauth, Capability, routing
 * and Adapter holders themselves are the production Owners. */
#include "internal/ucn_native_reauth.h"
#include "internal/ucn_native_capability.h"

typedef struct mesh_silent_hop {
    session_fixture_t *fixture;
    ucn_i_native_reauth_t owner;
    ucn_i_native_reauth_config_t config;
    ucn_i_native_reauth_silent_config_t silent;
    ucn_i_native_capability_t capability;
    ucn_i_capability_owner_t cap_owner;
    ucn_i_native_join_current_t established;
    ucn_i_security_acl_rule_t acl[64];
    test_lock_t cap_lock, persist_lock, persist_gate_lock;
    ucn_persistence_storage_t store;
    ucn_persist_gate_storage_t persist_gate;
    ucn_persistence_digest_workspace_t digest;
    ucn_persist_manifest_entry_t entry;
    ucn_persist_manifest_t manifest;
    ucn_persist_domain_binding_t binding;
    ucn_persistence_owner_t *persist;
    ucn_persistence_provider_t provider;
    fake_persist_provider_t fake;
    uint64_t c0,nonce;
    unsigned node,slot;
    bool armed, cap_started, installed;
} mesh_silent_hop_t;

/* A→B, B→A, B→C. Rust supplies only its own current product resources. */
static mesh_silent_hop_t silent_hop[3];

static ucn_result_t mesh_h1_mac(const uint8_t principal[16],const uint8_t *message,size_t len,uint8_t out[32])
{
    static ucn_i_sha256_workspace_t hash;
    uint8_t raw[sizeof("UCN-M6-HOST-ONLY")-1U+16U+UCN_I_NATIVE_REAUTH_MESSAGE_BYTES];
    const size_t n=sizeof("UCN-M6-HOST-ONLY")-1U;
    if(!len || len>UCN_I_NATIVE_REAUTH_MESSAGE_BYTES) return UCN_ERR_ARGUMENT;
    memcpy(raw,"UCN-M6-HOST-ONLY",n); memcpy(raw+n,principal,16U); memcpy(raw+n+16U,message,len);
    return ucn_i_sha256_256(raw,n+16U+len,out,&hash);
}
static ucn_result_t mesh_h1_sign_for(void *ctx,const uint8_t principal[16],const uint8_t *message,size_t len,uint8_t sig[64],uint8_t *n)
{
    const mesh_silent_hop_t *h=ctx;
    uint8_t full[32];
    if(memcmp(principal,h->fixture->candidate.local.principal,16U) || mesh_h1_mac(principal,message,len,full)!=UCN_OK)
        return UCN_ERR_SECURITY;
    memcpy(sig,full,16U); *n=16U; return UCN_OK;
}
static ucn_result_t mesh_h1_verify_for(void *ctx,const uint8_t principal[16],const uint8_t *message,size_t len,const uint8_t *sig,uint8_t n)
{
    const mesh_silent_hop_t *h=ctx;
    uint8_t full[32];
    if(n!=16U || (memcmp(principal,h->fixture->candidate.local.principal,16U) &&
       memcmp(principal,h->fixture->candidate.peer.principal,16U)) || mesh_h1_mac(principal,message,len,full)!=UCN_OK)
        return UCN_ERR_SECURITY;
    return memcmp(sig,full,16U)?UCN_ERR_SECURITY:UCN_OK;
}
static ucn_result_t mesh_h1_sign(void *ctx,const uint8_t id[16],const uint8_t message[227],uint8_t sig[64],uint8_t *n)
{ return mesh_h1_sign_for(ctx,id,message,227U,sig,n); }
static ucn_result_t mesh_h1_verify(void *ctx,const uint8_t id[16],const uint8_t message[227],const uint8_t *sig,uint8_t n)
{ return mesh_h1_verify_for(ctx,id,message,227U,sig,n); }
static ucn_result_t mesh_h1_verify_session(void *ctx,const ucn_i_security_candidate_t *candidate,const uint8_t *proof,size_t n)
{
    uint8_t message[227],digest[32];
    static ucn_i_sha256_workspace_t hash;
    mesh_silent_hop_t *h=NULL;
    if(n==1U) return verify_session(ctx,candidate,proof,n);
    if(n!=32U || !proof || !candidate || candidate->hop_profile!=UCN_I_HOP_PROFILE_H1) return UCN_ERR_SECURITY;
    for(size_t i=0U;i<3U;i++) if(silent_hop[i].fixture && ctx==&silent_hop[i].fixture->provider) h=&silent_hop[i];
    if(!h) return UCN_ERR_SECURITY;
    memcpy(message,"UCN6-PEER-REAUTH-V2",19U); memcpy(message+19U,h->owner.record.canonical,208U);
    message[20U]=2U;
    if(ucn_i_sha256_256(message,sizeof(message),digest,&hash)!=UCN_OK || memcmp(digest,candidate->transcript_digest,32U) ||
       memcmp(digest,candidate->origin_fingerprint,16U) || memcmp(digest+16U,candidate->hop_fingerprint,16U) ||
       mesh_h1_verify(h,message+35U,message,proof+16U,16U)!=UCN_OK) return UCN_ERR_SECURITY;
    message[20U]=1U;
    return mesh_h1_verify(h,message+59U,message,proof,16U);
}
static ucn_result_t mesh_h1_fresh(void *ctx,uint64_t *out)
{
    mesh_silent_hop_t *h=ctx;
    if(h->nonce==UINT64_MAX) return UCN_ERR_EXHAUSTED;
    *out=++h->nonce; return UCN_OK;
}
static void mesh_h1_binding(const ucn_i_security_binding_t *b,uint32_t rt,ucn_i_identity_binding_view_t *out)
{
    memset(out,0,sizeof(*out)); out->runtime_instance=rt; out->realm_id=1U; out->address=b->address;
    out->binding_generation=b->binding_generation; out->authority_generation=1U; out->local_deadline_us=5000U;
    out->record_generation=out->witness_generation=out->foundation_transaction_id=1U;
    out->identity_owner_instance=9U; out->persistence_owner_instance=8U; out->schema_id=UCN_I_IDENTITY_BINDING_SCHEMA_ID;
    out->schema_version=1U; memcpy(out->principal,b->principal,16U); memset(out->body_digest,0x71,16U);
}
static ucn_result_t mesh_h1_parents(void *ctx,uint64_t now,ucn_i_native_join_current_t *out)
{
    const mesh_silent_hop_t *h=ctx;
    const uint32_t rt=h->fixture->owner.runtime_instance;
    if(now>=5000U) return UCN_ERR_TIMEOUT;
    memset(out,0,sizeof(*out)); out->authority.runtime_instance=rt; out->authority.realm_id=1U;
    out->authority.authority_generation=1U; out->authority.local_deadline_us=5000U;
    out->authority.record_generation=out->authority.witness_generation=out->authority.foundation_transaction_id=1U;
    out->authority.lease_sequence=1U; out->authority.authority_owner_instance=10U; out->authority.persistence_owner_instance=8U;
    out->authority.schema_id=UCN_I_IDENTITY_AUTHORITY_SCHEMA_ID; out->authority.schema_version=1U;
    memset(out->authority.principal,0xB1,16U); memset(out->authority.body_digest,0xB2,16U);
    mesh_h1_binding(&h->fixture->candidate.local,rt,&out->local); mesh_h1_binding(&h->fixture->candidate.peer,rt,&out->peer);
    return UCN_OK;
}
static void mesh_h1_rule(ucn_i_security_acl_rule_t *r,const ucn_i_security_candidate_t *c,
    uint16_t svc,uint16_t op,uint8_t direction,bool hop)
{
    *r=acl_make(c,direction); r->service_id=svc; r->protocol_opcode=op;
    if(hop) memcpy(r->context_fingerprint,c->hop_fingerprint,16U);
}
static ucn_result_t mesh_h1_policy(void *ctx,const ucn_i_security_candidate_t *c,const ucn_i_security_acl_rule_t **p,uint16_t *count)
{
    mesh_silent_hop_t *h=ctx;
    uint16_t n=0U;
    for(uint8_t d=1U;d<=2U;d++) {
        for(uint16_t svc=0x40U;svc<=0x42U;svc++) mesh_h1_rule(&h->acl[n++],c,svc,0U,d,true);
        for(uint16_t op=0x17U;op<=0x1AU;op++) mesh_h1_rule(&h->acl[n++],c,0x43U,op,d,true);
        for(uint16_t op=0x101U;op<=0x108U;op++) {
            mesh_h1_rule(&h->acl[n++],c,0U,op,d,true); mesh_h1_rule(&h->acl[n++],c,0U,op,d,false);
        }
        for(uint16_t op=0x201U;op<=0x206U;op++) mesh_h1_rule(&h->acl[n++],c,0U,op,d,false);
    }
    *p=h->acl; *count=n; return UCN_OK;
}

static int mesh_h1_mount(mesh_silent_hop_t *h)
{
    ucn_persist_callback_gate_t *gate=NULL;
    ucn_persistence_config_t cfg={0};
    ucn_lock_ops_t lock={0};
    fake_persist_provider_make_public(&h->fake,0xFFU,&h->provider);
    lock.struct_size=sizeof(lock); lock.api_version=UCN_API_VERSION;
    lock.enter=lock_enter; lock.leave=lock_leave; lock.context=&h->persist_gate_lock;
    CHECK(ucn_persist_callback_gate_init_in_place(&h->persist_gate,sizeof(h->persist_gate),&lock,&gate)==UCN_OK);
    cfg.struct_size=sizeof(cfg); cfg.api_version=UCN_PERSIST_API_VERSION;
    cfg.runtime_instance=h->fixture->owner.runtime_instance; cfg.owner_instance=8U; cfg.required_domain_mask=1U;
    cfg.manifest=&h->manifest; cfg.domain_bindings=&h->binding; cfg.domain_binding_count=1U; cfg.provider=&h->provider;
    cfg.shared_callback_gate=gate; cfg.digest_workspace=&h->digest;
    cfg.state_lock=lock; cfg.state_lock.context=&h->persist_lock;
    CHECK(ucn_persistence_init_in_place(&h->store,sizeof(h->store),&cfg,&h->persist)==UCN_OK);
    CHECK(ucn_i_persistence_start_recovery(h->persist)==UCN_OK);
    for(unsigned i=0U;i<128U;i++) {
        ucn_persistence_step_result_t step;
        CHECK(ucn_i_persistence_step(h->persist,mesh_clock,8U,&step)==UCN_OK);
        if(step.owner_ready && !step.made_progress) return 0;
    }
    return 1;
}

static int mesh_h1_seed(mesh_silent_hop_t *h,session_fixture_t *f,unsigned node,unsigned slot)
{
    ucn_persistence_request_t q={0}; ucn_handle_t holder;
    ucn_persistence_proof_t proof;
    uint8_t body[UCN_I_SECURITY_RECORD_BYTES];
    uint8_t digest[16];
    h->fixture=f; h->node=node; h->slot=slot;
    h->entry=hot_entry; h->entry.domain.domain_id=f->rule.domain_id;
    h->manifest=hot_manifest; h->manifest.entry_count=1U; h->manifest.entries=&h->entry;
    CHECK(ucn_persistence_manifest_digest(&h->manifest,&h->digest,digest)==UCN_OK);
    memcpy(h->manifest.expected_digest,digest,16U);
    h->binding=hot_binding; h->binding.domain=h->entry.domain; h->binding.business_owner_instance=f->owner.persistence_business_owner_instance;
    fake_persist_provider_init(&h->fake,&h->manifest,0xFFU);
    CHECK(mesh_h1_mount(h)==0);
    CHECK(ucn_i_security_record_encode(f->owner.realm_id,&f->candidate,body)==UCN_OK);
    q.struct_size=sizeof(q); q.api_version=UCN_PERSIST_API_VERSION; q.domain=h->entry.domain;
    q.runtime_instance=f->owner.runtime_instance; q.caller_owner_instance=f->owner.persistence_business_owner_instance;
    q.domain_generation=1U; q.foundation_transaction_id=1U; q.absolute_deadline_us=3900U;
    q.business_transition_digest=1U; q.canonical_body=body; q.body_bytes=sizeof(body);
    q.schema_id=h->entry.schema_id; q.schema_version=h->entry.schema_version; q.operation_kind=UCN_I_SECURITY_OPERATION_KIND;
    q.volatile_continuation=(ucn_handle_t){.runtime_instance=q.runtime_instance,.owner_instance=q.caller_owner_instance,
        .generation=1U,.object_kind=UCN_OBJECT_KIND_SEND};
    CHECK(ucn_i_persistence_submit(h->persist,&q,mesh_clock,&holder)==UCN_OK);
    for(unsigned i=0U;i<128U;i++) {
        ucn_persistence_step_result_t step;
        CHECK(ucn_i_persistence_step(h->persist,mesh_clock,8U,&step)==UCN_OK);
        if(step.proofs_ready) break;
    }
    CHECK(ucn_i_persistence_proof_get(h->persist,holder,&proof)==UCN_OK && proof.record_generation==1U && proof.witness_generation==1U);
    CHECK(ucn_i_persistence_proof_retire(h->persist,holder)==UCN_OK);
    f->owner.provider.verify_session=mesh_h1_verify_session;
    return 0;
}

static ucn_result_t mesh_h1_counter(void *ctx,ucn_i_security_owner_t *security,ucn_i_security_handle_t session,uint64_t *out)
{
    (void)ctx;
    for(unsigned i=0U;i<3U;i++) {
        mesh_silent_hop_t *h=&silent_hop[i];
        if(h->fixture && &h->fixture->owner==security && h->owner.active &&
           !memcmp(&session,&h->owner.session,sizeof(session))) {
            if(h->c0==UINT64_MAX) return UCN_ERR_EXHAUSTED;
            *out=++h->c0; return UCN_OK;
        }
    }
    return mesh_counter(NULL,security,session,out);
}

static ucn_result_t mesh_h1_arm(mesh_silent_hop_t *h,bool restarted)
{
    session_fixture_t *f=h->fixture;
    const bool initiator=f->candidate.local.address<f->candidate.peer.address;
    ucn_i_native_reauth_silent_config_t *s=&h->silent;
    ucn_i_native_reauth_config_t *cfg=&h->config;
    ucn_result_t result;
    if(h->armed) return UCN_ERR_STATE;
    s->ports=(ucn_i_native_reauth_ports_t){.adapter=&adapters[h->node],.security=&f->owner,.persistence=h->persist,
        .callback_gate=f->owner.provider_gate,.session_domain_id=h->entry.domain.domain_id,.realm_id=1U,
        .physical_peer=f->candidate.peer.address,.link_generation=restarted?2U:1U,.link_index=(uint16_t)h->slot,.address_width=2U};
    s->pair[initiator?0U:1U]=f->candidate.local; s->pair[initiator?1U:0U]=f->candidate.peer;
    s->restarted=(uint8_t)restarted;
    if(!restarted) s->predecessor=f->handle;
    s->parents_current=mesh_h1_parents; s->fresh=mesh_h1_fresh;
    s->wake_sign=mesh_h1_sign_for; s->wake_verify=mesh_h1_verify_for;
    s->listen_until_us=3800U; s->wake_rate_limit_us=12U;
    s->authority_owner_instance=10U; s->identity_persistence_owner_instance=8U;
    h->nonce=UINT64_C(0x4D36210000000000)+(uint64_t)f->candidate.local.address*UINT64_C(0x1000000)+mesh_clock;
    cfg->silent=s; cfg->product_context=h; cfg->sign=mesh_h1_sign; cfg->verify=mesh_h1_verify;
    cfg->configure_session_policy=mesh_h1_policy; cfg->timeout_us=325U; cfg->session_lifetime_us=1600U;
    cfg->retry_interval_us=18U; cfg->policy_generation=f->candidate.policy_generation;
    cfg->owner_instance=39U; cfg->max_attempts=96U; cfg->proof_bytes=16U; cfg->initiator=(uint8_t)initiator;
    result=ucn_i_native_reauth_init_silent(&h->owner,cfg,mesh_clock); if(result!=UCN_OK) return result;
    if(!restarted) {
        result=ucn_i_native_routed_silent_attach(&nodes[h->node],(uint16_t)h->slot,&h->owner,mesh_clock);
        if(result!=UCN_OK) return result;
    }
    h->armed=true;
    return UCN_OK;
}

static int mesh_h1_capability(mesh_silent_hop_t *h)
{
    ucn_i_native_capability_config_t c={0};
    ucn_i_lock_ops_t lock=lock_ops(&h->cap_lock);
    const ucn_i_native_reauth_ports_t *p=&h->owner.ports;
    CHECK(ucn_i_capability_owner_init(&h->cap_owner,p->security->runtime_instance,p->realm_id,42U,p->security->owner_instance,
        1500U,1500U,&lock)==UCN_OK);
    c.adapter=p->adapter; c.security=p->security; c.capability_owner=&h->cap_owner; c.restart_parents=&h->owner;
    c.callback_gate=p->callback_gate; c.session=h->established.session; c.candidate=h->established.candidate;
    c.reserve_c0=mesh_h1_counter; c.counter_context=silent_hop;
    c.deadline_us=mesh_clock+400U; c.retry_interval_us=18U; c.physical_peer=p->physical_peer;
    c.link_generation=p->link_generation; c.link_slot=p->link_index; c.owner_instance=43U; c.max_attempts=64U;
    c.device=h->owner.config.initiator; c.service=0x40U;
    c.local_record.capability_generation=1U; c.local_record.link.link_instance_generation=p->link_generation;
    c.local_record.link.carrier_mtu=135U; c.local_record.link.link_frame_mtu=127U; c.local_record.link.processing_frame_mtu=127U;
    c.local_record.link.nominal_rate_bps=1000000U; c.local_record.link.carrier_header_bytes=4U; c.local_record.link.carrier_crc_bytes=4U;
    c.local_record.link.carrier_max_fragments=1U; c.local_record.link.link_flags=8U; c.local_record.link.hardware_priority_count=1U;
    c.local_record.peer.feature_bits=0x010bU; c.local_record.peer.hop_suite_bits=2U; c.local_record.peer.e2e_suite_bits=2U;
    c.local_record.peer.max_message_class=UCN_I_MESSAGE_T128; c.local_record.peer.max_rx_window=1U; c.local_record.peer.max_concurrent_transfers=1U;
    c.requirements.required_feature_bits=0x010bU; c.requirements.required_hop_suite_bits=2U; c.requirements.required_e2e_suite_bits=2U;
    c.requirements.minimum_message_class=UCN_I_MESSAGE_T128; c.requirements.minimum_rx_window=1U; c.requirements.minimum_concurrent_transfers=1U;
    CHECK(ucn_i_native_capability_init(&h->capability,&c,mesh_clock)==UCN_OK);
    if(!h->silent.restarted) CHECK(ucn_i_native_routed_silent_stage(&nodes[h->node],(uint16_t)h->slot,&h->capability,mesh_clock)==UCN_OK);
    h->cap_started=true; return 0;
}

static void mesh_h1_receive_cold(mesh_silent_hop_t *h)
{
    ucn_i_adapter_rx_view_t rx;
    ucn_i_c0_frame_t f;
    if(ucn_i_adapter_rx_claim(&adapters[0],&rx)!=UCN_OK) return;
    if(ucn_i_c0_decode(rx.frame,rx.frame_bytes,2U,UCN_I_CONTROL_H0,&f)==UCN_OK &&
       ((f.opcode>=0x10U && f.opcode<=0x14U) || f.opcode==UCN_I_OPCODE_PEER_RESTART_WAKE))
        (void)ucn_i_native_reauth_receive_claimed(&h->owner,&rx,mesh_clock);
    else if(h->cap_started && ucn_i_c0_decode(rx.frame,rx.frame_bytes,2U,UCN_I_CONTROL_H1,&f)==UCN_OK &&
       f.opcode>=0x101U && f.opcode<=0x108U) (void)ucn_i_native_capability_receive_claimed(&h->capability,&rx,mesh_clock);
    assert(ucn_i_adapter_rx_retire(&adapters[0],&rx.token)==UCN_OK);
}

static int mesh_h1_advance(mesh_silent_hop_t *h)
{
    ucn_result_t status;
    if(!h->armed || h->installed) return 0;
    if(h->silent.restarted) {
        mesh_h1_receive_cold(h); mesh_h1_receive_cold(h);
    }
    CHECK(ucn_i_native_reauth_retire_one(&h->owner,mesh_clock)==UCN_OK);
    if(h->owner.work) {
        ucn_persistence_step_result_t s;
        CHECK(ucn_i_persistence_step(h->persist,mesh_clock,1U,&s)==UCN_OK);
        CHECK(ucn_i_native_reauth_finish_durability(&h->owner,mesh_clock)==UCN_OK);
    }
    if(!h->silent.restarted && !h->owner.fence_confirmed) {
        if(!h->owner.fresh_verified) CHECK(!nodes[h->node].neighbor_fenced[h->slot] && h->fake.domains[0].witness_generation==1U);
        status=ucn_i_native_routed_silent_fence(&nodes[h->node],(uint16_t)h->slot,mesh_clock);
        CHECK(status==UCN_OK || status==UCN_ERR_STATE);
    }
    status=ucn_i_native_reauth_drive_one(&h->owner,mesh_clock);
    CHECK(status==UCN_OK || status==UCN_ERR_TIMEOUT || status==UCN_ERR_EXHAUSTED || status==UCN_ERR_NO_SPACE);
    if(!h->cap_started && ucn_i_native_reauth_session_current(&h->owner,mesh_clock,&h->established)==UCN_OK)
        CHECK(mesh_h1_capability(h)==0);
    if(!h->cap_started) return 0;
    CHECK(ucn_i_native_capability_retire_one(&h->capability,mesh_clock)==UCN_OK);
    status=ucn_i_native_capability_drive_one(&h->capability,mesh_clock);
    CHECK(status==UCN_OK || status==UCN_ERR_TIMEOUT || status==UCN_ERR_EXHAUSTED || status==UCN_ERR_NO_SPACE);
    if(ucn_i_native_capability_validate_selected(&h->capability,mesh_clock)!=UCN_OK ||
       !ucn_i_native_capability_handoff_idle(&h->capability)) return 0;
    if(h->silent.restarted) status=ucn_i_native_reauth_handoff(&h->owner,mesh_clock,&h->established);
    else status=ucn_i_native_routed_silent_publish(&nodes[h->node],(uint16_t)h->slot,mesh_clock);
    if(status!=UCN_OK) { CHECK(status==UCN_ERR_STATE); return 0; }
    if(!h->silent.restarted) {
        ucn_i_security_session_view_t retired;
        CHECK(ucn_i_security_session_get(&h->fixture->owner,h->silent.predecessor,&retired)!=UCN_OK);
    }
    h->fixture->handle=h->established.session;
    h->fixture->candidate=h->established.candidate;
    h->fixture->facts.link_generation=h->established.candidate.link_generation;
    h->fixture->facts.policy_generation=h->established.candidate.policy_generation;
    h->fixture->facts.now_us=mesh_clock;
    CHECK(h->fake.domains[0].witness_generation==2U);
    h->installed=true; return 0;
}
