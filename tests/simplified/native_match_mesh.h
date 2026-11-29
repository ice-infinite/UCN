/* Test-only process transport: a C Native endpoint and a separate C Native
 * relay/Adapter/Security Owner. The relay never gets the A-C Origin context. */
#include <inttypes.h>
#include "internal/ucn_native_route_control.h"
#include "internal/ucn_persistence.h"
#include "fake_persistence_provider.h"

static ucn_i_native_route_control_t mesh_controls[3];
static ucn_i_native_match_t mesh_match;
static ucn_i_security_acl_rule_t mesh_acl[8][26], hot_old_acl[6], hot_next_acl[6];
static ucn_i_native_endpoint_t hot_endpoints[3];
static ucn_i_security_handle_t hot_old, hot_next;
static ucn_i_security_candidate_t hot_candidate;
static bool hot_hold, hot_held;
static ucn_driver_token_t hot_token;
static session_fixture_t ad,da,bd,db;
static ucn_i_route_domain_t mesh_flows[2];
static uint64_t mesh_clock,mesh_counters[7];
static unsigned mesh_delivered,mesh_frame_count;
static uint8_t mesh_frames[16][UCN_ADAPTER_FRAME_BYTES];
static size_t mesh_lengths[16];
static unsigned mesh_seen[3],mesh_type_frames,mesh_discoveries;
static ucn_native_handle_t mesh_pub,mesh_sub,mesh_raw;
static ucn_native_lifecycle_storage_t mesh_lifecycle;
static int reauth_mode;
static bool mesh_cold_enabled;
static bool mesh_silent_enabled;
static bool mesh_bad_hello_delivered,mesh_valid_hello_retried;
static uint8_t mesh_old_h1[UCN_ADAPTER_FRAME_BYTES];
static size_t mesh_old_h1_length;
static bool mesh_raw_h1_replayed;
enum { MESH_BEFORE_BOOT, MESH_BOOT_REFUSED, MESH_MAINTENANCE, MESH_FRESH_FACADE, MESH_H1_MAINTENANCE };
static unsigned mesh_boot;

static void mesh_rules(session_fixture_t *f,unsigned ix,bool hop)
{
    unsigned count=0;
    for(unsigned d=1;d<=2;d++) {
        for(uint16_t svc=0x40;svc<=(hop?0x42U:0x41U);svc++) {
            ucn_i_security_acl_rule_t *r=&mesh_acl[ix][count++];
            *r=f->acl; r->service_id=svc; r->direction=(uint8_t)d;
            if(hop) memcpy(r->context_fingerprint,f->candidate.hop_fingerprint,16);
        }
        if(hop) for(uint16_t op=0x201;op<=0x206;op++) {
            ucn_i_security_acl_rule_t *r=&mesh_acl[ix][count++];
            *r=f->acl; r->direction=(uint8_t)d; r->service_id=0; r->protocol_opcode=op;
        }
        if(hop && reauth_mode) for(uint16_t op=0x17U;op<=0x1AU;op++) {
            ucn_i_security_acl_rule_t *r=&mesh_acl[ix][count++];
            *r=f->acl; r->direction=(uint8_t)d; r->service_id=0x43; r->protocol_opcode=op;
            memcpy(r->context_fingerprint,f->candidate.hop_fingerprint,16U);
        }
    }
    f->owner.acl_rules=mesh_acl[ix]; f->owner.acl_rule_count=(uint16_t)count;
}

static ucn_i_security_candidate_t mesh_candidate(const ucn_i_security_binding_t *local,
    const ucn_i_security_binding_t *remote,unsigned origin,bool hop,uint32_t generation)
{
    ucn_i_security_candidate_t c;
    bool initiator=local->address<remote->address;
    make_h1_candidate(&c,local,remote,generation,1,1,2,0x80);
    c.origin_tx.key_id=initiator?1:2; c.origin_rx.key_id=initiator?2:1;
    c.origin_tx.key_generation=c.origin_rx.key_generation=generation;
    c.hop_tx.key_id=c.origin_tx.key_id; c.hop_rx.key_id=c.origin_rx.key_id;
    c.hop_tx.key_generation=c.hop_rx.key_generation=1;
    c.address_width=2;
    if(!hop) {
        c.hop_profile=UCN_I_HOP_PROFILE_H0;
        memset(&c.hop_tx,0,sizeof(c.hop_tx)); memset(&c.hop_rx,0,sizeof(c.hop_rx));
    }
    memset(c.origin_fingerprint,(int)origin,16);
    memset(c.hop_fingerprint,(int)(origin+1),16);
    if(mesh_silent_enabled && hop && origin<=8U) {
        memset(c.transcript_digest,7,32U); c.policy_generation=1U;
    }
    return c;
}

static void mesh_context(session_fixture_t *f,const ucn_i_security_binding_t *local,
    const ucn_i_security_binding_t *remote,unsigned origin,bool hop,unsigned ix,uint32_t generation)
{
    const ucn_i_security_candidate_t c=mesh_candidate(local,remote,origin,hop,generation);
    assert(fixture_activate_profile(f,&c,UCN_I_SECURITY_ACCESS_OUTBOUND,220U+ix,
        (uint16_t)(155U+ix),0x40,0,1,2)==0);
    mesh_rules(f,ix,hop);
}

/* The host simulates only media and cryptography. Foundation actually commits,
 * witnesses and reloads both exact Origin records in the same domain. */
static ucn_persistence_storage_t hot_store;
static ucn_persist_gate_storage_t hot_persist_gate_storage;
static ucn_persistence_digest_workspace_t hot_digest;
static ucn_persist_manifest_t hot_manifest;
static ucn_persist_manifest_entry_t hot_entries[4];
static ucn_persist_domain_binding_t hot_bindings[4];
#define hot_entry (hot_entries[reauth_mode?2:0])
#define hot_binding (hot_bindings[reauth_mode?2:0])
static ucn_persistence_provider_t hot_media;
static fake_persist_provider_t hot_fake;
static ucn_persistence_owner_t *hot_persist;
static test_lock_t hot_persist_lock,hot_persist_gate_lock;
static ucn_i_routed_reauth_t reauth;
static ucn_i_routed_reauth_capsule_lane_t mesh_capsule;
static ucn_i_identity_owner_t reauth_identity;
static ucn_i_identity_handle_t reauth_bindings[2];
static ucn_i_identity_authority_view_t reauth_authority;
static ucn_i_identity_domain_rule_t reauth_identity_domains[2];
static test_lock_t reauth_identity_lock;

/* Host deterministic signature simulator. The production Owner accepts no
 * callback from the carrier and never treats this as deployed crypto. */
static ucn_result_t mesh_reauth_mac(const uint8_t principal[16],
    const uint8_t *message,size_t message_bytes,uint8_t digest[32])
{
    const uint8_t label[]="UCN-M6-HOST-ONLY";
    uint8_t input[sizeof(label)-1U+16U+UCN_I_ROUTED_REAUTH_V2_MESSAGE_BYTES];
    static ucn_i_sha256_workspace_t work;
    if(message_bytes!=UCN_I_ROUTED_REAUTH_MESSAGE_BYTES && message_bytes!=UCN_I_ROUTED_REAUTH_V2_MESSAGE_BYTES)
        return UCN_ERR_ARGUMENT;
    memcpy(input,label,sizeof(label)-1U); memcpy(input+sizeof(label)-1U,principal,16U);
    memcpy(input+sizeof(label)-1U+16U,message,message_bytes);
    return ucn_i_sha256_256(input,sizeof(label)-1U+16U+message_bytes,digest,&work);
}
static ucn_result_t mesh_reauth_sign(void *context,const uint8_t principal[16],
    const uint8_t *message,size_t message_bytes,uint8_t out[64],uint8_t *length)
{
    uint8_t digest[32]; (void)context;
    if(memcmp(principal,ac.candidate.local.principal,16U)) return UCN_ERR_SECURITY;
    if(mesh_reauth_mac(principal,message,message_bytes,digest)!=UCN_OK) return UCN_ERR_STATE;
    memcpy(out,digest,16U); *length=16U; return UCN_OK;
}
static ucn_result_t mesh_reauth_verify(void *context,const uint8_t principal[16],
    const uint8_t *message,size_t message_bytes,const uint8_t *proof,uint8_t length)
{
    uint8_t digest[32]; (void)context;
    if(length!=16U || (memcmp(principal,ac.candidate.local.principal,16U) && memcmp(principal,ac.candidate.peer.principal,16U)))
        return UCN_ERR_SECURITY;
    if(mesh_reauth_mac(principal,message,message_bytes,digest)!=UCN_OK) return UCN_ERR_STATE;
    return memcmp(proof,digest,16U)?UCN_ERR_SECURITY:UCN_OK;
}
static ucn_result_t mesh_reauth_verify_session(void *context,const ucn_i_security_candidate_t *candidate,
    const uint8_t *proof,size_t proof_bytes)
{
    const char *label=reauth.recovery?UCN_I_ROUTED_REAUTH_V2_SIGN_DOMAIN:UCN_I_ROUTED_REAUTH_SIGN_DOMAIN;
    uint8_t raw[UCN_I_ROUTED_REAUTH_V2_MESSAGE_BYTES],digest[32];
    static ucn_i_sha256_workspace_t hash;
    const size_t n=sizeof(UCN_I_ROUTED_REAUTH_SIGN_DOMAIN)-1U;
    const size_t b=reauth.recovery?UCN_I_ROUTED_REAUTH_V2_RECORD_BYTES:UCN_I_ROUTED_REAUTH_RECORD_BYTES;
    if(proof_bytes==1U) return verify_session(context,candidate,proof,proof_bytes);
    if(!candidate || !proof || proof_bytes!=32U || candidate->session_generation!=(reauth.recovery?3U:2U) ||
       candidate->hop_profile!=UCN_I_HOP_PROFILE_H0 || memcmp(candidate->local.principal,ac.candidate.local.principal,16U) ||
       memcmp(candidate->peer.principal,ac.candidate.peer.principal,16U)) return UCN_ERR_SECURITY;
    memcpy(raw,label,n); memcpy(raw+n,reauth.record.canonical,b);
    raw[n+1U]=2U;
    if(ucn_i_sha256_256(raw,n+b,digest,&hash)!=UCN_OK ||
       memcmp(digest,candidate->transcript_digest,32U) || memcmp(digest,candidate->origin_fingerprint,16U) ||
       mesh_reauth_verify(NULL,raw+n+24U,raw,n+b,proof+16U,16U)!=UCN_OK) return UCN_ERR_SECURITY;
    raw[n+1U]=1U;
    return mesh_reauth_verify(NULL,raw+n+48U,raw,n+b,proof,16U);
}
static ucn_result_t mesh_reauth_current_authority(void *context,uint64_t now,ucn_i_identity_authority_view_t *out)
{ (void)context; if(now>=reauth_authority.local_deadline_us) return UCN_ERR_TIMEOUT; *out=reauth_authority; return UCN_OK; }
static ucn_result_t mesh_reauth_policy(void *context,const ucn_i_security_candidate_t *candidate,
    const ucn_i_security_acl_rule_t **rules,uint16_t *count)
{
    (void)context;
    for(unsigned i=0;i<6;i++) {
        hot_next_acl[i]=acl_make(candidate,(uint8_t)(i%2U+1U)); hot_next_acl[i].service_id=(uint16_t)(0x40U+i/2U);
    }
    *rules=hot_next_acl; *count=6U;
    return UCN_OK;
}
static ucn_result_t mesh_reauth_fresh(void *context,uint64_t *out)
{
    static uint64_t next=UINT64_C(0x4D36000000000000);
    (void)context;
    /* Separate host model of fresh post-reboot nonce Provider entropy. */
    *out=mesh_boot?UINT64_C(0x4D36700000000000)+mesh_clock:++next;
    return UCN_OK;
}

static int mesh_hot_security(const ucn_i_security_binding_t *a,const ucn_i_security_binding_t *c)
{
    ucn_i_lock_ops_t security_gate=lock_ops(&ac.gate_lock);
    ac.candidate=mesh_candidate(a,c,20U,false,1U);
    if(reauth_mode) memset(ac.candidate.transcript_digest,0x55,32U);
    ac.rule.domain_id=0x8001U; memcpy(ac.rule.peer_principal,c->principal,16);
    for(unsigned i=0;i<6;i++) {
        hot_old_acl[i]=acl_make(&ac.candidate,(uint8_t)(i%2+1U));
        hot_old_acl[i].service_id=(uint16_t)(0x40U+i/2U);
    }
    CHECK(ucn_i_callback_gate_init(&ac.gate,155U,&security_gate)==UCN_OK);
    ac.config=config_make(&ac.state_lock,&ac.gate,&ac.provider,&ac.rule,1U,hot_old_acl,6U);
    ac.config.runtime_instance=220U; ac.config.realm_id=1U; ac.config.address_width=2U;
    if(reauth_mode) ac.config.provider.verify_session=mesh_reauth_verify_session;
    CHECK(ucn_i_security_owner_init(&ac.owner,&ac.config)==UCN_OK);
    ac.provider.owner=&ac.owner; ac.provider.expect_proof=0xC3U;
    return 0;
}

static int mesh_hot_mount(bool boot)
{
    ucn_persist_callback_gate_t *gate=NULL;
    ucn_persistence_config_t cfg={0};
    ucn_lock_ops_t gate_lock={0};
    fake_persist_provider_make_public(&hot_fake,0xFFU,&hot_media);
    gate_lock.struct_size=sizeof(gate_lock); gate_lock.api_version=UCN_API_VERSION;
    gate_lock.enter=lock_enter; gate_lock.leave=lock_leave; gate_lock.context=&hot_persist_gate_lock;
    CHECK(ucn_persist_callback_gate_init_in_place(&hot_persist_gate_storage,sizeof(hot_persist_gate_storage),
        &gate_lock,&gate)==UCN_OK);
    cfg.struct_size=sizeof(cfg); cfg.api_version=UCN_PERSIST_API_VERSION; cfg.runtime_instance=ac.config.runtime_instance;
    cfg.owner_instance=8U; cfg.required_domain_mask=mesh_cold_enabled?15U:reauth_mode?7U:1U; cfg.manifest=&hot_manifest;
    cfg.domain_bindings=hot_bindings; cfg.domain_binding_count=hot_manifest.entry_count; cfg.provider=&hot_media;
    cfg.shared_callback_gate=gate; cfg.digest_workspace=&hot_digest;
    cfg.state_lock=gate_lock; cfg.state_lock.context=&hot_persist_lock;
    CHECK(ucn_persistence_init_in_place(&hot_store,sizeof(hot_store),&cfg,&hot_persist)==UCN_OK);
    CHECK(ucn_i_persistence_start_recovery(hot_persist)==UCN_OK);
    for(unsigned i=0;i<128;i++) {
        ucn_persistence_step_result_t step;
        const ucn_result_t status=ucn_i_persistence_step(hot_persist,boot?mesh_clock:i+1U,8U,&step);
        if(status!=UCN_OK && boot) return 1;
        CHECK(status==UCN_OK);
        if(step.owner_ready && !step.made_progress) return 0;
    }
    return 1;
}

static int mesh_hot_setup(const ucn_i_security_binding_t *a,const ucn_i_security_binding_t *c)
{
    uint8_t digest[16];
    CHECK(mesh_hot_security(a,c)==0);
    hot_entry.struct_size=sizeof(hot_entry); hot_entry.api_version=UCN_PERSIST_API_VERSION;
    hot_entry.domain.domain_kind=UCN_PERSIST_DOMAIN_SECURITY_HIGH_WATER;
    hot_entry.domain.domain_id=ac.rule.domain_id;
    hot_entry.body_capacity_bytes=UCN_PERSIST_BODY_BYTES; hot_entry.slot_capacity_bytes=UCN_PERSIST_SLOT_BYTES;
    hot_entry.schema_id=UCN_I_SECURITY_RECORD_SCHEMA_ID; hot_entry.schema_version=UCN_I_SECURITY_RECORD_SCHEMA;
    hot_entry.digest_suite=UCN_PERSIST_DIGEST_BLAKE2S_128; hot_entry.witness_policy=UCN_PERSIST_WITNESS_INDEPENDENT_MONOTONIC;
    hot_entry.provider_atomicity_class=UCN_PERSIST_ATOMIC_COMMIT_MARKER_16;
    if(reauth_mode) for(unsigned i=0U;i<2U;++i) {
        hot_entries[i]=hot_entry;
        hot_entries[i].domain.domain_id+=i+1U;
        hot_entries[i].domain.domain_kind=UCN_PERSIST_DOMAIN_IDENTITY_BINDING;
        hot_entries[i].schema_id=UCN_I_IDENTITY_BINDING_SCHEMA_ID;
        hot_entries[i].schema_version=UCN_I_IDENTITY_BINDING_RECORD_SCHEMA;
    }
    hot_manifest.struct_size=sizeof(hot_manifest); hot_manifest.api_version=UCN_PERSIST_API_VERSION;
    hot_manifest.protocol_manifest_version=UCN_PERSIST_PROTOCOL_MANIFEST_VERSION;
    hot_manifest.storage_layout_version=UCN_PERSIST_STORAGE_LAYOUT;
    hot_manifest.composition_feature_bits=UCN_COMPILED_FEATURE_MASK; hot_manifest.entries=hot_entries;
    if(mesh_cold_enabled) {
        hot_entries[3]=hot_entry; hot_entries[3].domain.domain_id=0x8004U;
        hot_entries[3].domain.domain_kind=UCN_PERSIST_DOMAIN_PRODUCT_CONFIG;
        hot_entries[3].schema_id=UCN_I_ROUTED_REAUTH_CAPSULE_SCHEMA; hot_entries[3].schema_version=1U;
    }
    hot_manifest.entry_count=mesh_cold_enabled?4U:reauth_mode?3U:1U; hot_manifest.profile_id=UCN_PROFILE;
    CHECK(ucn_persistence_manifest_digest(&hot_manifest,&hot_digest,digest)==UCN_OK);
    memcpy(hot_manifest.expected_digest,digest,sizeof(digest));
    hot_binding.struct_size=sizeof(hot_binding); hot_binding.api_version=UCN_PERSIST_API_VERSION;
    hot_binding.domain=hot_entry.domain; hot_binding.business_owner_instance=ac.config.persistence_business_owner_instance;
    hot_binding.domain_generation=1U;
    if(reauth_mode) for(unsigned i=0U;i<2U;++i) {
        hot_bindings[i]=hot_binding; hot_bindings[i].domain=hot_entries[i].domain; hot_bindings[i].business_owner_instance=9U;
    }
    if(mesh_cold_enabled) {
        hot_bindings[3]=hot_binding; hot_bindings[3].domain=hot_entries[3].domain;
        hot_bindings[3].business_owner_instance=26U;
    }
    fake_persist_provider_init(&hot_fake,&hot_manifest,0xFFU);
    return mesh_hot_mount(false);
}

static int mesh_hot_activate(const ucn_i_security_candidate_t *candidate,ucn_i_security_handle_t *handle)
{
    const uint8_t product_proof=0xC3U;
    ucn_persistence_domain_view_t view;
    ucn_i_security_durability_base_t base={0};
    ucn_i_security_requirement_view_t q;
    ucn_persistence_request_t req={0};
    ucn_i_persist_record_meta_t meta={0};
    ucn_i_persist_codec_workspace_t codec;
    ucn_handle_t persisted;
    ucn_persistence_proof_t durable;
    ucn_i_security_durability_proof_t proof={0};
    ucn_i_security_current_facts_t facts={0};
    uint8_t digest[16];
    CHECK(ucn_i_persistence_domain_get(hot_persist,hot_entry.domain,&view)==UCN_OK);
    base.domain_id=hot_entry.domain.domain_id; base.domain_generation=view.domain_generation;
    base.expected_record_generation=view.record_generation;
    base.next_transaction_id=view.current_transaction_id+1U;
    base.absolute_deadline_us=candidate->expires_at_us;
    base.prior_session_generation=candidate->session_generation-1U; base.volatile_continuation=17U;
    memcpy(base.expected_body_digest,view.body_digest,sizeof(base.expected_body_digest));
    CHECK(ucn_i_security_prepare_static_session(&ac.owner,candidate,&product_proof,1U,&base,mesh_clock,handle)==UCN_OK);
    CHECK(ucn_i_security_requirement_get(&ac.owner,*handle,&q)==UCN_OK);
    req.struct_size=sizeof(req); req.api_version=UCN_PERSIST_API_VERSION;
    req.domain=hot_entry.domain; req.runtime_instance=q.runtime_instance;
    req.caller_owner_instance=q.caller_owner_instance; req.domain_generation=q.domain_generation;
    req.foundation_transaction_id=q.foundation_transaction_id; req.expected_record_generation=q.expected_record_generation;
    req.absolute_deadline_us=q.absolute_deadline_us; req.business_transition_digest=q.transition_fingerprint;
    req.canonical_body=q.canonical_body; req.body_bytes=q.body_bytes; req.schema_id=q.schema_id;
    req.schema_version=q.schema_version; req.operation_kind=q.operation_kind;
    memcpy(req.expected_body_digest,q.expected_body_digest,16);
    req.volatile_continuation.runtime_instance=q.runtime_instance; req.volatile_continuation.owner_instance=q.caller_owner_instance;
    req.volatile_continuation.generation=(uint16_t)q.volatile_continuation;
    req.volatile_continuation.object_kind=UCN_OBJECT_KIND_SEND;
    meta.domain=req.domain; meta.record_generation=req.expected_record_generation+1U; meta.transaction_id=req.foundation_transaction_id;
    meta.body_bytes=req.body_bytes; meta.schema_id=req.schema_id; meta.schema_version=req.schema_version; meta.operation_kind=req.operation_kind;
    CHECK(ucn_i_persist_body_digest(&meta,q.canonical_body,digest,&codec)==UCN_OK);
    CHECK(ucn_i_persistence_submit(hot_persist,&req,mesh_clock,&persisted)==UCN_OK);
    CHECK(ucn_i_security_bind_persistence(&ac.owner,*handle,persisted,digest)==UCN_OK);
    for(unsigned i=0;i<128;i++) {
        ucn_persistence_step_result_t step;
        CHECK(ucn_i_persistence_step(hot_persist,mesh_clock,8U,&step)==UCN_OK);
        if(step.proofs_ready) break;
    }
    CHECK(ucn_i_persistence_proof_get(hot_persist,persisted,&durable)==UCN_OK);
    CHECK(durable.record_generation==candidate->session_generation && durable.witness_generation==durable.record_generation);
    proof.persistence_handle=persisted; proof.domain_id=durable.domain.domain_id;
    proof.record_generation=durable.record_generation; proof.foundation_transaction_id=durable.foundation_transaction_id;
    proof.witness_generation=durable.witness_generation; proof.transition_fingerprint=q.transition_fingerprint;
    proof.runtime_instance=durable.runtime_instance; proof.body_bytes=durable.body_bytes;
    proof.volatile_continuation=q.volatile_continuation; proof.persistence_owner_instance=durable.persistence_owner_instance;
    proof.caller_owner_instance=durable.caller_owner_instance; proof.domain_generation=durable.domain_generation;
    proof.schema_id=q.schema_id; proof.schema_version=q.schema_version; proof.operation_kind=durable.operation_kind;
    memcpy(proof.body_digest,durable.body_digest,16);
    facts.local=candidate->local; facts.peer=candidate->peer; facts.now_us=mesh_clock;
    facts.link_generation=candidate->link_generation; facts.policy_generation=candidate->policy_generation;
    CHECK(ucn_i_security_activate(&ac.owner,*handle,&proof,&facts)==UCN_OK);
    CHECK(ucn_i_persistence_proof_retire(hot_persist,persisted)==UCN_OK);
    return 0;
}

static int mesh_install_identity(const ucn_i_security_binding_t *binding,unsigned i)
{
    ucn_i_identity_binding_issue_t issue={0}; ucn_i_identity_durability_base_t base={0};
    ucn_i_identity_requirement_view_t q; ucn_i_identity_binding_view_t active;
    ucn_persistence_request_t req={0}; ucn_i_persist_record_meta_t meta={0};
    ucn_handle_t stored; ucn_persistence_proof_t proof; ucn_i_identity_durability_proof_t exact={0};
    static ucn_i_persist_codec_workspace_t codec;
    uint8_t digest[16];
    issue.transaction_id=77U+i; issue.challenge_started_local_us=100U;
    issue.challenge_deadline_us=4800U; issue.lease_duration_us=4500U;
    issue.authority_lease_sequence=reauth_authority.lease_sequence; issue.runtime_instance=220U;
    issue.realm_id=1U; issue.address=binding->address; issue.binding_generation=binding->binding_generation;
    issue.authority_generation=reauth_authority.authority_generation; issue.link_generation=1U;
    issue.admission_generation=1U; issue.admission_owner_instance=11U; issue.address_width=2U;
    issue.mode=UCN_I_IDENTITY_ADDRESS_LEASED;
    memcpy(issue.principal,binding->principal,16U); memcpy(issue.authority_principal,reauth_authority.principal,16U);
    memset(issue.lease_id,(int)(0x55U+i),16U); memset(issue.transcript_digest,0x32,32U);
    base.domain_id=hot_entries[i].domain.domain_id; base.next_transaction_id=1U;
    base.absolute_deadline_us=3900U; base.domain_generation=1U;
    base.volatile_continuation.runtime_instance=220U; base.volatile_continuation.owner_instance=9U;
    base.volatile_continuation.slot=(uint16_t)(i+1U); base.volatile_continuation.generation=1U;
    base.volatile_continuation.object_kind=UCN_OBJECT_KIND_SEND;
    CHECK(ucn_i_identity_prepare_binding(&reauth_identity,&issue,&reauth_authority,&base,mesh_clock,&reauth_bindings[i])==UCN_OK);
    CHECK(ucn_i_identity_requirement_get(&reauth_identity,reauth_bindings[i],&q)==UCN_OK);
    req.struct_size=sizeof(req); req.api_version=UCN_PERSIST_API_VERSION; req.domain=hot_entries[i].domain;
    req.runtime_instance=q.runtime_instance; req.caller_owner_instance=q.caller_owner_instance;
    req.domain_generation=q.domain_generation; req.foundation_transaction_id=q.foundation_transaction_id;
    req.expected_record_generation=q.expected_record_generation; req.absolute_deadline_us=q.absolute_deadline_us;
    req.business_transition_digest=q.transition_fingerprint; req.canonical_body=q.canonical_body;
    req.body_bytes=q.body_bytes; req.schema_id=q.schema_id; req.schema_version=q.schema_version; req.operation_kind=q.operation_kind;
    req.volatile_continuation=q.volatile_continuation; memcpy(req.expected_body_digest,q.expected_body_digest,16U);
    meta.domain=req.domain; meta.record_generation=1U; meta.transaction_id=req.foundation_transaction_id;
    meta.body_bytes=req.body_bytes; meta.schema_id=req.schema_id; meta.schema_version=req.schema_version; meta.operation_kind=req.operation_kind;
    CHECK(ucn_i_persist_body_digest(&meta,q.canonical_body,digest,&codec)==UCN_OK);
    CHECK(ucn_i_persistence_submit(hot_persist,&req,mesh_clock,&stored)==UCN_OK);
    CHECK(ucn_i_identity_bind_persistence(&reauth_identity,reauth_bindings[i],stored,digest)==UCN_OK);
    for(unsigned n=0U;n<64U;++n) {
        ucn_persistence_step_result_t step;
        CHECK(ucn_i_persistence_step(hot_persist,mesh_clock,8U,&step)==UCN_OK);
        if(step.proofs_ready) break;
    }
    CHECK(ucn_i_persistence_proof_get(hot_persist,stored,&proof)==UCN_OK);
    exact.persistence_handle=stored; exact.domain_id=proof.domain.domain_id; exact.record_generation=proof.record_generation;
    exact.foundation_transaction_id=proof.foundation_transaction_id; exact.witness_generation=proof.witness_generation;
    exact.transition_fingerprint=q.transition_fingerprint; exact.runtime_instance=proof.runtime_instance;
    exact.body_bytes=proof.body_bytes; exact.volatile_continuation=q.volatile_continuation;
    exact.persistence_owner_instance=proof.persistence_owner_instance; exact.caller_owner_instance=proof.caller_owner_instance;
    exact.domain_generation=proof.domain_generation; exact.schema_id=q.schema_id; exact.schema_version=q.schema_version;
    exact.operation_kind=proof.operation_kind; memcpy(exact.body_digest,proof.body_digest,16U);
    CHECK(ucn_i_identity_activate_binding(&reauth_identity,reauth_bindings[i],&exact,&reauth_authority,mesh_clock,&active)==UCN_OK);
    CHECK(ucn_i_persistence_proof_retire(hot_persist,stored)==UCN_OK);
    return 0;
}

static ucn_i_routed_reauth_config_t mesh_reauth_config(void)
{
    ucn_i_routed_reauth_config_t cfg={0};
    cfg.root=&nodes[0]; cfg.security=&ac.owner; cfg.persistence=hot_persist; cfg.domain_id=hot_entry.domain.domain_id;
    cfg.authority=mesh_reauth_current_authority; cfg.configure_session_policy=mesh_reauth_policy;
    cfg.sign=mesh_reauth_sign; cfg.verify=mesh_reauth_verify; cfg.fresh=mesh_reauth_fresh;
    cfg.timeout_us=400U; cfg.session_lifetime_us=1200U; cfg.retry_us=16U; cfg.owner_instance=29U; cfg.attempt_cap=64U;
    cfg.initiator=(uint8_t)(reauth_mode==1); cfg.proof_bytes=16U;
    if(mesh_cold_enabled) { cfg.capsule=&mesh_capsule; cfg.capsule_domain=hot_entries[3].domain.domain_id; cfg.capsule_owner=26U; }
    return cfg;
}

static int mesh_reauth_attach(const ucn_i_security_binding_t *local,const ucn_i_security_binding_t *remote)
{
    ucn_i_identity_config_t id={0}; ucn_i_routed_reauth_config_t cfg={0};
    id.struct_size=sizeof(id); id.api_version=UCN_API_VERSION; id.runtime_instance=220U;
    id.realm_id=1U; id.owner_instance=9U; id.authority_owner_instance=10U; id.persistence_business_owner_instance=9U;
    id.persistence_owner_instance=8U; id.address_width=2U;
    id.domain_rules=reauth_identity_domains; id.domain_rule_count=2U; id.state_lock=lock_ops(&reauth_identity_lock);
    reauth_identity_domains[0].domain_id=hot_entries[0U].domain.domain_id;
    reauth_identity_domains[1].domain_id=hot_entries[1U].domain.domain_id;
    CHECK(ucn_i_identity_owner_init(&reauth_identity,&id)==UCN_OK);
    reauth_authority.lease_sequence=1U; reauth_authority.local_deadline_us=5000U;
    reauth_authority.record_generation=1U; reauth_authority.foundation_transaction_id=1U; reauth_authority.witness_generation=1U;
    reauth_authority.runtime_instance=220U; reauth_authority.realm_id=1U; reauth_authority.authority_generation=1U;
    reauth_authority.authority_owner_instance=10U; reauth_authority.persistence_owner_instance=8U;
    reauth_authority.schema_id=UCN_I_IDENTITY_AUTHORITY_SCHEMA_ID; reauth_authority.schema_version=1U;
    memset(reauth_authority.principal,0xB1,16U); memset(reauth_authority.body_digest,0xB2,16U);
    CHECK(mesh_install_identity(local,0U)==0 && mesh_install_identity(remote,1U)==0);
    cfg=mesh_reauth_config(); cfg.identity=&reauth_identity;
    cfg.local=reauth_bindings[0]; cfg.peer=reauth_bindings[1]; cfg.predecessor=ac.handle;
    CHECK(ucn_i_routed_reauth_attach(&reauth,&cfg,mesh_clock)==UCN_OK);
    return 0;
}

static int mesh_hot_successor(void)
{
    if(hot_next.session_generation) return 0;
    hot_candidate=mesh_candidate(&ac.candidate.local,&ac.candidate.peer,24U,false,2U);
    for(unsigned i=0;i<6;i++) {
        hot_next_acl[i]=acl_make(&hot_candidate,(uint8_t)(i%2+1U));
        hot_next_acl[i].service_id=(uint16_t)(0x40U+i/2U);
    }
    CHECK(mesh_hot_activate(&hot_candidate,&hot_next)==0);
    ac.owner.acl_rules=hot_next_acl; ac.owner.acl_rule_count=6U;
    return 0;
}

static ucn_result_t mesh_hot_commit(void)
{ return ucn_i_native_routed_handoff_origin(&nodes[0],native[0],&ac.owner,hot_old,hot_next,mesh_clock); }

static int mesh_hot_action(char op,ucn_result_t *tx)
{
    ucn_i_native_routed_t *root=&nodes[0];
    bool drained=false;
    if(op=='h') { hot_hold=true; *tx=UCN_OK; }
    if(op=='v') {
        ucn_tx_meta_t meta={0};
        meta.struct_size=sizeof(meta); meta.api_version=UCN_API_VERSION;
        CHECK(hot_held);
        CHECK(ucn_i_adapter_tx_complete(&adapters[0],hot_token,UCN_OK,&meta)==UCN_OK);
        hot_held=false; *tx=UCN_OK;
    }
    if(op=='f') {
        const uint32_t snapshot=mesh_match.gates[0].generation;
        const uint8_t payload[4]={0x11,0x22,0x33,0x44};
        *tx=ucn_i_native_routed_fence_session(root,native[0],&ac.owner,hot_old,mesh_clock);
        CHECK(*tx==UCN_OK);
        /* The concurrent producer's publication snapshot is only written in
         * step. Before the next step, the locked retirement already denies. */
        CHECK(mesh_match.gates[0].generation==snapshot);
        CHECK(ucn_publish(native[0],mesh_pub,payload,sizeof(payload))==UCN_ERR_ACCESS);
    }
    if(op=='d') {
        *tx=ucn_i_native_routed_session_drained(root,native[0],&ac.owner,hot_old,&drained);
        if(*tx==UCN_OK && !drained) *tx=UCN_ERR_STATE;
    }
    if(op=='x' || op=='u') {
        ucn_i_native_endpoint_t before[3];
        static ucn_i_route_owner_t routes_before;
        ucn_i_native_neighbor_t neighbors_before[UCN_I_NATIVE_NEIGHBORS];
        ucn_i_security_session_view_t old_view;
        CHECK(ucn_i_native_routed_session_drained(root,native[0],&ac.owner,hot_old,&drained)==UCN_OK);
        CHECK(mesh_hot_successor()==0);
        memcpy(before,root->endpoints,sizeof(before));
        routes_before=*root->routes;
        memcpy(neighbors_before,root->neighbors,sizeof(neighbors_before));
        CHECK(ucn_i_native_routed_handoff_origin(root,native[0],&ac.owner,hot_old,hot_old,mesh_clock)==UCN_ERR_STATE);
        CHECK(ucn_i_native_routed_handoff_origin(root,native[0],&ab.owner,hot_old,hot_next,mesh_clock)==UCN_ERR_NOT_FOUND);
        CHECK(ucn_i_native_routed_handoff_origin(root,native[0],&ac.owner,hot_next,ab.handle,mesh_clock)==UCN_ERR_NOT_FOUND);
        if(drained) {
            CHECK(ucn_i_native_routed_handoff_origin(root,native[0],&ac.owner,hot_old,ab.handle,mesh_clock)==UCN_ERR_STATE);
            if(op=='x') {
                /* A separately authenticated Origin for the same peer cannot
                 * be used to make the batch silently drop one business row. */
                root->endpoints[2].security=&conflicting_neighbor.owner;
                root->endpoints[2].session=conflicting_neighbor.handle;
                memcpy(root->endpoints[2].fingerprint,conflicting_neighbor.candidate.origin_fingerprint,16U);
                CHECK(mesh_hot_commit()==UCN_ERR_STATE);
                root->endpoints[2]=before[2];
            }
        }
        /* Omit only the last registered raw Service's outbound ACL, after all
         * M6 rows would already have individually passed preflight. Fixture
         * default table is restored locally; production does not rewrite ACL. */
        if(op=='x') ac.owner.acl_rule_count=5U;
        *tx=mesh_hot_commit();
        ac.owner.acl_rule_count=6U;
        CHECK(!memcmp(&routes_before,root->routes,sizeof(routes_before)));
        CHECK(!memcmp(neighbors_before,root->neighbors,sizeof(neighbors_before)));
        if(!drained || op=='x') {
            CHECK(*tx==(drained?UCN_ERR_ACCESS:UCN_ERR_STATE));
            CHECK(!memcmp(before,root->endpoints,sizeof(before)));
            for(unsigned i=0;i<3;i++) CHECK(root->endpoint_fenced[i] && root->endpoint_generation[i]==1U);
            CHECK(ucn_i_security_session_get(&ac.owner,hot_old,&old_view)==UCN_OK &&
                old_view.phase==UCN_I_SECURITY_SESSION_FENCED);
        } else {
            CHECK(*tx==UCN_OK);
            CHECK(ucn_i_security_session_get(&ac.owner,hot_old,&old_view)==UCN_ERR_STATE);
            ac.handle=hot_next; ac.candidate=hot_candidate;
            for(unsigned i=0;i<3;i++) {
                const ucn_i_native_endpoint_t *e=&root->endpoints[i];
                CHECK(!root->endpoint_fenced[i] && root->endpoint_generation[i]==2U);
                CHECK(!memcmp(&e->session,&hot_next,sizeof(hot_next)) &&
                    !memcmp(e->fingerprint,hot_candidate.origin_fingerprint,16));
            }
            CHECK(!ucn_i_match_data_ok(root,0,true,mesh_clock,4));
            CHECK(!ucn_i_match_data_ok(root,0,false,mesh_clock,4));
        }
    }
    return 0;
}

static ucn_result_t mesh_counter(void *ctx,ucn_i_security_owner_t *owner,
    ucn_i_security_handle_t session,uint64_t *out)
{
    (void)ctx; (void)session;
    session_fixture_t *const owners[]={&ab,&ba,&bc,&ad,&da,&bd,&db};
    for(unsigned i=0;i<7;i++) if(owner==&owners[i]->owner) {
        *out=++mesh_counters[i]; return UCN_OK;
    }
    return UCN_ERR_ACCESS;
}

static void mesh_rx(unsigned node,unsigned slot,uint32_t peer,const uint8_t *p,size_t n)
{
    ucn_link_handle_t link; ucn_rx_meta_t meta={0};
    meta.struct_size=sizeof(meta); meta.api_version=UCN_API_VERSION;
    meta.sender_discriminator=peer; meta.timestamp_us=mesh_clock;
    assert(ucn_i_adapter_link_handle(&adapters[node],(uint16_t)slot,&link)==UCN_OK);
    assert(ucn_i_adapter_rx_publish(&adapters[node],link,p,n,&meta)==UCN_OK);
}

static ucn_driver_submit_result_t mesh_tx(void *ctx,ucn_link_handle_t link,const uint8_t *p,
    size_t n,ucn_driver_token_t token)
{
    unsigned from=(unsigned)(uintptr_t)ctx; (void)token;
    static const uint32_t addr[]={7,8,10};
    if(mesh_silent_enabled && mesh_boot==MESH_H1_MAINTENANCE && n>47U && p[0]==0x60U && !p[27]) {
        if(!from && p[28]==0x10U && p[31]+1U==p[32]) {
            if(!mesh_bad_hello_delivered) {
                uint8_t bad[UCN_ADAPTER_FRAME_BYTES];
                memcpy(bad,p,n); bad[n-1U]^=1U;
                mesh_rx(1U,0U,7U,bad,n);
                mesh_bad_hello_delivered=true;
                return UCN_DRIVER_COMPLETE;
            }
            mesh_valid_hello_retried=true;
        } else if(from==1U && p[28]==0x11U) {
            assert(mesh_bad_hello_delivered && mesh_valid_hello_retried);
        }
    }
    if(p[0]==0x61 && reauth_mode && (p[2]>>6U)==0U) {
        assert(n>49U && n<=113U && p[5]==0U && (p[6]==9U || p[6]==7U));
        assert((p[1]==0x85U || p[1]==0x89U) && p[7]==0U && p[8]==0x43U && p[13]==0U &&
            p[14]>=0x17U && p[14]<=0x1AU);
        if(from==0U && mesh_boot==MESH_MAINTENANCE) {
            assert(hot_fake.domains[3].witness_generation==2U && mesh_capsule.mode==2U);
            assert(!native[0] && !nodes[0].endpoint_count);
        }
    } else if(p[0]==0x61) {
        assert(n==49 || n==101);
        if(mesh_cold_enabled && !mesh_boot && from==1U && link.slot==1U && n==49U && !mesh_old_h1_length) {
            memcpy(mesh_old_h1,p,n); mesh_old_h1_length=n;
        }
        ++mesh_seen[from];
        if(n==101) ++mesh_type_frames;
        if(from==0 && hot_hold) {
            assert(!hot_held);
            hot_hold=false; hot_held=true; hot_token=token;
            return UCN_DRIVER_SUBMIT_UNKNOWN;
        }
    } else if(from==0 && p[0]==0x60 && n>=29 && p[27]==2 && p[28]==1) {
        ++mesh_discoveries;
    }
    if(from==1 && link.slot==2) {
        assert(mesh_frame_count<16 && n<=UCN_ADAPTER_FRAME_BYTES);
        memcpy(mesh_frames[mesh_frame_count],p,n); mesh_lengths[mesh_frame_count++]=n;
    } else {
        unsigned to=from==0?(link.slot==1?1U:2U):
            from==1?(link.slot==1?0U:2U):(link.slot==1?0U:1U);
        unsigned receiver_slot=(from==2 && to==1)?2U:
            ((from==2 && to==0) || (from==1 && to==2))?1U:0U;
        mesh_rx(to,receiver_slot,addr[from],p,n);
    }
    return UCN_DRIVER_COMPLETE;
}

static ucn_result_t mesh_cancel(void *ctx,ucn_driver_token_t token)
{
    (void)token;
    return (uintptr_t)ctx==0 && hot_held ? UCN_ERR_STATE : UCN_OK;
}

static void mesh_sample(void *ctx,const ucn_native_sample_t *sample)
{
    (void)ctx;
    if(sample->source.address==7) return;
    assert(sample->source.address==9 && sample->payload_bytes==4 &&
        sample->payload[0]==0x22 && sample->principal[0]==0x33);
    if(mesh_cold_enabled && mesh_boot==MESH_FRESH_FACADE) assert(sample->payload[1]!=2U);
    ++mesh_delivered;
}

/* Rewrap a retained Origin envelope on the NEW network's live AB Hop.
 * The relay processes it normally; only the far endpoint has Origin keys. */
static int mesh_old_origin(uint8_t *p,size_t bytes)
{
    static ucn_i_security_packet_workspace_t work;
    uint8_t wrapped[UCN_ADAPTER_FRAME_BYTES];
    size_t written=0;
    CHECK(bytes==49 || bytes==101);
    p[2]=(uint8_t)((p[2]&0xc0U)|8U);
    ab.facts.now_us=mesh_clock;
    CHECK(ucn_i_security_c1_hop_wrap(&ab.owner,ab.handle,&ab.facts,p,bytes-16U,
        &work,wrapped,sizeof(wrapped),&written)==UCN_OK);
    mesh_rx(1,0,7,wrapped,written);
    return 0;
}

static int mesh_late_confirmation(void)
{
    static ucn_i_security_packet_workspace_t work;
    static ucn_i_security_c1_origin_material_t material;
    ucn_i_security_access_request_t access={0};
    ucn_i_security_tx_handle_t tx;
    ucn_i_match_body_t body={0};
    uint8_t payload[56],origin[UCN_ADAPTER_FRAME_BYTES],wrapped[UCN_ADAPTER_FRAME_BYTES];
    size_t bytes=0,final=0;
    access.session=ac.handle; access.service_id=0x41; access.direction=UCN_I_SECURITY_ACCESS_OUTBOUND;
    memcpy(access.context_fingerprint,ac.candidate.origin_fingerprint,16);
    ac.facts.now_us=mesh_clock; ab.facts.now_us=mesh_clock;
    CHECK(ucn_i_security_tx_reserve(&ac.owner,&access,&ac.facts,&tx)==UCN_OK);
    body.kind=2; body.generation=1; body.transaction=123; body.service=0x40;
    body.type=mesh_match.relations[0].config.type;
    CHECK(ucn_i_match_encode(&body,payload,sizeof(payload)));
    material.session=ac.handle; material.facts=ac.facts;
    material.common_header[0]=0x61; material.common_header[1]=0x80; material.common_header[2]=0x48;
    material.source_address=7; material.destination_address=9; material.service_id=0x41;
    material.origin_sequence=tx.origin_sequence; material.direction=UCN_I_SECURITY_ACCESS_OUTBOUND;
    material.payload_bytes=sizeof(payload);
    CHECK(ucn_i_security_c1_seal_layer(true,&ac.owner,tx,&material,payload,&work,origin,sizeof(origin),&bytes)==UCN_OK);
    CHECK(ucn_i_security_c1_hop_wrap(&ab.owner,ab.handle,&ab.facts,origin,bytes,
        &work,wrapped,sizeof(wrapped),&final)==UCN_OK);
    mesh_rx(1,0,7,wrapped,final);
    return 0;
}

#include "native_match_silent_hop.h"

static const ucn_i_routed_reauth_service_template_t cold_services[]={
    {0x40U,4U,UCN_NATIVE_ORIGIN_AUTH,1U,1U}, {0x41U,56U,UCN_NATIVE_ORIGIN_AUTH,1U,1U},
    {0x42U,4U,UCN_NATIVE_ORIGIN_AUTH,1U,1U}
};

static ucn_result_t mesh_cold_binding(void *context,const ucn_i_security_binding_t *binding,
    uint64_t now,ucn_i_identity_binding_view_t *out)
{
    unsigned i=binding->address==7U?0U:1U;
    const ucn_persist_domain_key_t key=hot_entries[i].domain;
    ucn_i_identity_binding_issue_t record;
    ucn_persistence_domain_view_t v;
    uint8_t body[UCN_I_IDENTITY_BINDING_RECORD_BYTES];
    size_t n;
    (void)context;
    if(now>=reauth_authority.local_deadline_us || ucn_i_persistence_domain_get(hot_persist,key,&v)!=UCN_OK ||
       v.state!=UCN_PERSIST_DOMAIN_READY || v.pending || !v.record_generation || !v.current_transaction_id ||
       v.schema_id!=UCN_I_IDENTITY_BINDING_SCHEMA_ID || v.schema_version!=UCN_I_IDENTITY_BINDING_RECORD_SCHEMA ||
       ucn_i_persistence_domain_copy_body(hot_persist,key,body,sizeof(body),&n)!=UCN_OK || n!=sizeof(body) ||
       ucn_i_identity_binding_record_decode(body,&record)!=UCN_OK || record.realm_id!=reauth_authority.realm_id ||
       hot_persist->runtime_instance!=reauth_authority.runtime_instance || record.address!=binding->address ||
       record.binding_generation!=binding->binding_generation || memcmp(binding->principal,record.principal,16U) ||
       record.authority_generation!=reauth_authority.authority_generation ||
       record.authority_lease_sequence!=reauth_authority.lease_sequence ||
       memcmp(record.authority_principal,reauth_authority.principal,16U)) return UCN_ERR_SECURITY;
    /* Test product reauthorizes its current static pair against the recovered
     * Binding records. An old local clock reading is never restored. */
    memset(out,0,sizeof(*out)); out->runtime_instance=hot_persist->runtime_instance; out->realm_id=record.realm_id;
    out->address=record.address; out->binding_generation=record.binding_generation;
    out->authority_generation=record.authority_generation; out->link_generation=2U;
    out->record_generation=v.record_generation; out->witness_generation=v.record_generation;
    out->foundation_transaction_id=v.current_transaction_id; out->slot_generation=1U;
    out->identity_owner_instance=9U; out->persistence_owner_instance=8U;
    out->schema_id=v.schema_id; out->schema_version=v.schema_version;
    out->local_deadline_us=reauth_authority.local_deadline_us;
    memcpy(out->principal,record.principal,16U); memcpy(out->body_digest,v.body_digest,16U);
    return UCN_OK;
}

static int mesh_cold_assemble(const ucn_i_security_binding_t pair[2],bool maintenance)
{
    ucn_i_native_routed_config_t cfg={0};
    memset(&nodes[0],0,sizeof(nodes[0])); memset(&mesh_controls[0],0,sizeof(mesh_controls[0]));
    cfg.adapter=&adapters[0]; cfg.routes=&routes[0]; cfg.gate=ac.owner.provider_gate;
    cfg.local=(ucn_native_source_t){.address=7U,.binding_generation=1U,.principal_digest=1U};
    cfg.now_us=mesh_clock; cfg.expires_at_us=3900U; cfg.relay_lifetime_us=500U; cfg.hop_limit=8U;
    cfg.neighbors=neighbors[0]; cfg.neighbor_count=1U; cfg.control=&mesh_controls[0];
    cfg.reserve_c0=mesh_silent_enabled?mesh_h1_counter:mesh_counter;
    if(mesh_silent_enabled) cfg.counter_context=silent_hop;
    if(!maintenance) {
        endpoint(0,0,&ac); endpoint(0,1,&ac); eps[0][0].service=0x40; eps[0][1].service=0x41;
        hot_endpoints[0]=eps[0][0]; hot_endpoints[1]=eps[0][1]; hot_endpoints[2]=eps[0][0]; hot_endpoints[2].service=0x42;
        cfg.endpoints=hot_endpoints; cfg.endpoint_count=3U;
    }
    CHECK(ucn_i_native_routed_init(&nodes[0],&cfg)==UCN_OK);
    if(maintenance) CHECK(ucn_i_routed_reauth_carrier_enable(&nodes[0],0x43U,pair,true,false)==UCN_OK);
    return 0;
}

static int mesh_cold_mismatch(ucn_result_t *tx)
{
    static ucn_i_persist_codec_workspace_t scratch;
    uint8_t body[UCN_I_ROUTED_REAUTH_CAPSULE_BYTES];
    ucn_i_persist_record_meta_t meta;
    ucn_persistence_domain_view_t v;
    uint8_t *slot;
    ucn_i_persist_record_decode_request_t decode={0};
    ucn_i_persist_record_encode_request_t encode={0};
    CHECK(ucn_i_persistence_domain_get(hot_persist,hot_entries[3].domain,&v)==UCN_OK && v.record_generation==1U);
    CHECK(v.active_slot<UCN_PERSIST_SLOT_COUNT && hot_fake.domains[3].witness_generation==1U);
    slot=hot_fake.domains[3].slots[v.active_slot];
    decode.slot=slot; decode.manifest=&hot_entries[3]; decode.durable_manifest_digest=hot_persist->durable_manifest_digest;
    decode.meta_out=&meta; decode.body_out=body; decode.slot_bytes=hot_entries[3].slot_capacity_bytes;
    decode.body_capacity=sizeof(body); decode.erased_value=0xFFU;
    CHECK(ucn_i_persist_record_decode(&decode,&scratch)==UCN_OK && meta.body_bytes==sizeof(body));
    /* The evidence's own independent slot, CRC, digest and Witness will all
     * verify; only its exact cross-domain link to the actual Session differs. */
    body[32U]^=1U;
    encode.meta=&meta; encode.manifest_digest=hot_persist->durable_manifest_digest; encode.body=body;
    encode.body_capacity=sizeof(body); encode.slot_bytes=decode.slot_bytes; encode.erased_value=0xFFU; encode.slot_out=slot;
    CHECK(ucn_i_persist_record_encode(&encode,&scratch)==UCN_OK);
    CHECK(ucn_i_persist_marker_encode(meta.record_generation,slot+encode.slot_bytes-UCN_PERSIST_COMMIT_MARKER_BYTES)==UCN_OK);
    *tx=UCN_OK; return 0;
}

static int mesh_cold_unpublished(void)
{
    ucn_i_security_session_view_t session;
    ucn_i_security_handle_t out;
    const ucn_i_security_handle_t empty={0};
    memset(&out,0,sizeof(out));
    CHECK(ucn_i_routed_reauth_cold_take(&reauth,mesh_clock,&out)==UCN_ERR_STATE && !memcmp(&out,&empty,sizeof(out)));
    if(reauth.cold_proof_ready && !reauth.failed) {
        CHECK(ucn_i_security_session_get(&ac.owner,reauth.successor,&session)==UCN_OK);
        CHECK(session.phase!=UCN_I_SECURITY_SESSION_ACTIVE);
    }
    return 0;
}

/* This preflight is read-only. Production still re-checks full canonical
 * evidence and its two signatures after the intended H1 Capability. */
static bool mesh_cold_foundation_matches(void)
{
    ucn_persistence_domain_view_t view;
    ucn_i_routed_reauth_capsule_t capsule;
    size_t n;
    return ucn_i_persistence_domain_get(hot_persist,hot_entry.domain,&view)==UCN_OK &&
        ucn_i_persistence_domain_copy_body(hot_persist,hot_entries[3].domain,capsule.body,sizeof(capsule.body),&n)==UCN_OK &&
        n==sizeof(capsule.body) && !memcmp(capsule.body+32U,view.body_digest,16U);
}

static int mesh_cold_start_origin(const ucn_i_security_binding_t pair[2],const ucn_i_security_binding_t *b,
    uint32_t link_generation,ucn_result_t *tx)
{
    ucn_i_routed_reauth_config_t cfg;
    ucn_i_route_static_entry_t route={0};
    neighbor(0,0,&ab); memcpy(neighbors[0][0].control_fingerprint,ab.candidate.origin_fingerprint,16U);
    route_binding(&route.destination,&pair[1]); route_binding(&route.next_hop.peer,b);
    route.next_hop.link_id=1U; route.next_hop.link_generation=link_generation; route.next_hop.cost=1U;
    route.next_hop.frame_mtu=127U; route.next_hop.capability_bits=3U; route.path_frame_mtu=127U;
    CHECK(ucn_i_route_install_static(&routes[0],&route)==UCN_OK);
    CHECK(mesh_cold_assemble(pair,true)==0);
    reauth_authority.runtime_instance=220U; reauth_authority.realm_id=1U; reauth_authority.authority_generation=1U;
    reauth_authority.lease_sequence=1U; reauth_authority.local_deadline_us=5000U;
    reauth_authority.record_generation=1U; reauth_authority.foundation_transaction_id=1U; reauth_authority.witness_generation=1U;
    reauth_authority.authority_owner_instance=10U; reauth_authority.persistence_owner_instance=8U;
    reauth_authority.schema_id=UCN_I_IDENTITY_AUTHORITY_SCHEMA_ID; reauth_authority.schema_version=1U;
    memset(reauth_authority.principal,0xB1,16U); memset(reauth_authority.body_digest,0xB2,16U);
    cfg=mesh_reauth_config(); cfg.current_binding=mesh_cold_binding; cfg.cold_authority_owner=10U;
    cfg.cold_identity_persistence_owner=8U; cfg.cold_services=cold_services;
    cfg.cold_service_count=sizeof(cold_services)/sizeof(cold_services[0]); cfg.cold_match_retry_us=40U;
    cfg.cold_h1=&silent_hop[0].capability; cfg.cold_h1_slot=0U;
    *tx=ucn_i_routed_reauth_cold_attach_silent(&reauth,&cfg,mesh_clock);
    if(*tx!=UCN_OK) return 0;
    CHECK(nodes[0].port.start(&nodes[0],mesh_clock)==UCN_OK);
    *tx=ucn_i_routed_reauth_cold_start(&reauth,82U,mesh_clock);
    if(*tx==UCN_OK) mesh_boot=MESH_MAINTENANCE;
    return 0;
}

static int mesh_cold_reset(const ucn_i_security_binding_t pair[2],const ucn_i_security_binding_t *b,ucn_result_t *tx)
{
    mesh_silent_hop_t *h=&silent_hop[0];
    ucn_i_lock_ops_t gate=lock_ops(&ab.gate_lock);
    bool drained;
    if(mesh_boot || !reauth.v1_commit_observed || reauth.work || hot_fake.pending.valid || mesh_clock<reauth.deadline ||
       ucn_i_adapter_obligations_drained(&adapters[0],&drained)!=UCN_OK || !drained) return 0;
    if(!silent_hop[1].armed) return 0;
    mesh_boot=MESH_BOOT_REFUSED;
    /* A is the single restarted endpoint. Only raw media, its independent
     * Witness and fresh product provisioning cross this fixture boundary. */
    memset(&ac,0,sizeof(ac)); memset(&ab,0,sizeof(ab)); memset(&ad,0,sizeof(ad));
    memset(&reauth_identity,0,sizeof(reauth_identity)); memset(reauth_bindings,0,sizeof(reauth_bindings));
    memset(&reauth,0,sizeof(reauth)); memset(&mesh_capsule,0,sizeof(mesh_capsule));
    memset(&hot_store,0,sizeof(hot_store)); memset(&hot_persist_gate_storage,0,sizeof(hot_persist_gate_storage));
    memset(&hot_fake.pending,0,sizeof(hot_fake.pending)); memset(&hot_digest,0,sizeof(hot_digest));
    memset(&adapters[0],0,sizeof(adapters[0])); memset(&routes[0],0,sizeof(routes[0]));
    memset(&nstorage[0],0,sizeof(nstorage[0])); memset(&mesh_lifecycle,0,sizeof(mesh_lifecycle));
    memset(&mesh_match,0,sizeof(mesh_match)); memset(hot_endpoints,0,sizeof(hot_endpoints));
    memset(eps[0],0,sizeof(eps[0])); memset(neighbors[0],0,sizeof(neighbors[0]));
    memset(&hot_old,0,sizeof(hot_old)); memset(&mesh_pub,0,sizeof(mesh_pub)); memset(&mesh_sub,0,sizeof(mesh_sub));
    memset(&mesh_raw,0,sizeof(mesh_raw)); memset(&reauth_authority,0,sizeof(reauth_authority)); native[0]=NULL;
    mesh_delivered=0U; mesh_seen[0]=0U; mesh_counters[0]=0U;
    CHECK(mesh_hot_security(&pair[0],&pair[1])==0);
    if(mesh_hot_mount(true)) { *tx=UCN_ERR_SECURITY; return 0; }
    if(!mesh_cold_foundation_matches()) { *tx=UCN_ERR_SECURITY; return 0; }
    setup_node_links_generation(0,&pair[0],2U,2U); routes[0].realm=1U;
    for(unsigned i=0U;i<adapters[0].link_count;i++) {
        adapters[0].links[i].frame_mtu=127U; adapters[0].links[i].tx.submit=mesh_tx; adapters[0].links[i].tx.cancel=mesh_cancel;
    }
    /* Fresh A Adapter assembly uses a new local physical namespace.
     * Relay B keeps its original generation: no Link event is issued. */
    ab.candidate=mesh_candidate(&pair[0],b,5U,true,1U);
    ab.rule.domain_id=h->entry.domain.domain_id; memcpy(ab.rule.peer_principal,b->principal,16U);
    ab.acl=acl_make(&ab.candidate,UCN_I_SECURITY_ACCESS_OUTBOUND); ab.acl.service_id=0x40U;
    CHECK(ucn_i_callback_gate_init(&ab.gate,156U,&gate)==UCN_OK);
    ab.config=config_make(&ab.state_lock,ac.owner.provider_gate,&ab.provider,&ab.rule,1U,&ab.acl,1U);
    ab.config.runtime_instance=221U; ab.config.realm_id=1U; ab.config.address_width=2U;
    ab.config.provider.verify_session=mesh_h1_verify_session;
    CHECK(ucn_i_security_owner_init(&ab.owner,&ab.config)==UCN_OK);
    ab.provider.owner=&ab.owner; ab.facts.local=pair[0]; ab.facts.peer=*b;
    memset(&h->store,0,sizeof(h->store)); memset(&h->persist_gate,0,sizeof(h->persist_gate));
    CHECK(!h->fake.pending.valid && mesh_h1_mount(h)==0);
    CHECK(ucn_i_adapter_set_rx_enabled(&adapters[0],true)==UCN_OK);
    *tx=mesh_h1_arm(h,true);
    if(*tx==UCN_OK) mesh_boot=MESH_H1_MAINTENANCE;
    return 0;
}

static int mesh_cold_publish_root(const ucn_i_security_binding_t pair[2],ucn_native_config_t nc,
    const ucn_i_native_match_config_t *relation)
{
    bool quiet;
    CHECK(ucn_i_routed_reauth_cold_take(&reauth,mesh_clock,&ac.handle)==UCN_OK);
    ac.candidate=reauth.next; ac.facts=reauth.current; ac.facts.now_us=mesh_clock;
    CHECK(nodes[0].port.stop(&nodes[0])==UCN_OK);
    CHECK(nodes[0].port.step(&nodes[0],mesh_clock,2U)==UCN_OK);
    CHECK(ucn_i_adapter_quiescent(&adapters[0],&quiet)==UCN_OK && quiet);
    CHECK(mesh_cold_assemble(pair,false)==0);
    CHECK(ucn_i_native_match_attach(&nodes[0],&mesh_match,relation,1U)==UCN_OK);
    nc.lock.context=&nlocks[0]; nc.instance=330U;
    CHECK(ucn_native_init_backend(&nstorage[0],sizeof(nstorage[0]),&nodes[0].port,&nc,&native[0])==UCN_OK);
    CHECK(ucn_native_backend_enable_lifecycle(native[0],&mesh_lifecycle,sizeof(mesh_lifecycle))==UCN_OK);
    CHECK(ucn_publisher_create(native[0],1U,&mesh_pub)==UCN_OK);
    CHECK(ucn_publisher_create(native[0],2U,&mesh_raw)==UCN_OK);
    CHECK(ucn_subscription_create(native[0],1U,mesh_sample,NULL,&mesh_sub)==UCN_OK);
    CHECK(ucn_native_start(native[0],mesh_clock)==UCN_OK);
    if(mesh_silent_enabled) CHECK(ucn_i_native_routed_silent_current(&nodes[0],0U,&silent_hop[0].capability,mesh_clock)==UCN_OK);
    mesh_boot=MESH_FRESH_FACADE;
    return 0;
}

static int mixed_mesh(bool mismatch,uint32_t generation,bool small_route,bool hot)
{
    ucn_i_security_binding_t a,b,c,d;
    const unsigned counts[]={2,3,2};
    const uint32_t addresses[]={7,8,10};
    const uint8_t principal[]={0x11,0x22,0x44};
    const session_fixture_t *const peers[3][3]={{&ab,&ad,NULL},{&ba,&bc,&bd},{&da,&db,NULL}};
    ucn_native_channel_t channel={0},hot_channels[2]={0};
    ucn_native_config_t nc={0};
    ucn_i_native_match_config_t relation={0};
    ucn_i_security_binding_t identity_pair[2];
    ucn_result_t reauth_error=UCN_OK;
    char line[1024],op;
    size_t bytes;
    uint8_t p[UCN_ADAPTER_FRAME_BYTES];
    int at;
    routed_address_width=2;
    binding_set(&a,7,1,0x11); binding_set(&b,8,1,0x22); binding_set(&c,9,1,0x33);
    binding_set(&d,10,1,0x44); memset(d.principal,0x44,16);
    memset(a.principal,0x11,16); memset(b.principal,0x22,16); memset(c.principal,0x33,16);
    identity_pair[0]=reauth_mode==2?c:a; identity_pair[1]=reauth_mode==2?a:c;
    mesh_clock=1500;
    if(hot) {
        const ucn_i_security_candidate_t split=mesh_candidate(&a,&c,28U,false,1U);
        CHECK(mesh_hot_setup(&a,&c)==0);
        CHECK(mesh_hot_activate(&ac.candidate,&ac.handle)==0);
        ac.facts.local=ac.candidate.local; ac.facts.peer=ac.candidate.peer; ac.facts.now_us=mesh_clock;
        ac.facts.link_generation=ac.candidate.link_generation; ac.facts.policy_generation=ac.candidate.policy_generation;
        hot_old=ac.handle;
        CHECK(fixture_activate_profile(&conflicting_neighbor,&split,UCN_I_SECURITY_ACCESS_OUTBOUND,228U,163U,
            0x42U,0U,1U,2U)==0);
        conflicting_neighbor.owner.provider_gate=ac.owner.provider_gate;
    } else mesh_context(&ac,&a,&c,generation==1?20U:24U,false,0,generation);
    mesh_context(&ab,&a,&b,5,true,1,1);
    mesh_context(&ba,&b,&a,5,true,2,1);
    mesh_context(&bc,&b,&c,8,true,3,1);
    mesh_context(&ad,&a,&d,11,true,4,1);
    mesh_context(&da,&d,&a,11,true,5,1);
    mesh_context(&bd,&b,&d,14,true,6,1);
    mesh_context(&db,&d,&b,14,true,7,1);
    ab.owner.provider_gate=ac.owner.provider_gate;
    bc.owner.provider_gate=ba.owner.provider_gate;
    ad.owner.provider_gate=ac.owner.provider_gate;
    bd.owner.provider_gate=ba.owner.provider_gate;
    db.owner.provider_gate=da.owner.provider_gate;
    if(mesh_silent_enabled) {
        if(reauth_mode==1) {
            CHECK(mesh_h1_seed(&silent_hop[0],&ab,0U,0U)==0);
            CHECK(mesh_h1_seed(&silent_hop[1],&ba,1U,0U)==0);
        } else CHECK(mesh_h1_seed(&silent_hop[2],&bc,1U,1U)==0);
    }
    endpoint(0,0,&ac); endpoint(0,1,&ac); eps[0][0].service=0x40; eps[0][1].service=0x41;
    if(hot) {
        hot_endpoints[0]=eps[0][0]; hot_endpoints[1]=eps[0][1];
        hot_endpoints[2]=eps[0][0]; hot_endpoints[2].service=0x42;
    }
    neighbor(0,0,&ab); neighbor(1,0,&ba); neighbor(1,1,&bc);
    neighbor(0,1,&ad); neighbor(1,2,&bd); neighbor(2,0,&da); neighbor(2,1,&db);
    for(unsigned i=0;i<3;i++) for(unsigned j=0;j<counts[i];j++)
        memcpy(neighbors[i][j].control_fingerprint,peers[i][j]->candidate.origin_fingerprint,16);
    setup_node_links(0,&a,2); setup_node_links(1,&b,3); setup_node_links(2,&d,2);
    route_binding(&mesh_flows[0].origin,&a); route_binding(&mesh_flows[0].destination,&c);
    mesh_flows[0].realm=1; mesh_flows[0].origin_session_generation=1;
    mesh_flows[1]=mesh_flows[0]; mesh_flows[1].origin=mesh_flows[0].destination;
    mesh_flows[1].destination=mesh_flows[0].origin;
    channel.id=1; channel.service_id=0x40; channel.schema_id=1; channel.schema_revision=1; channel.payload_bytes=4;
    channel.traffic_class=UCN_TRAFFIC_Q2; channel.queue_policy=UCN_NATIVE_KEEP_LATEST;
    channel.security_minimum=UCN_NATIVE_ORIGIN_AUTH; channel.max_local_age_us=500;
    channel.source_count=2; channel.sources[0]=(ucn_native_source_t){.address=7,.binding_generation=1,.principal_digest=1};
    channel.sources[1]=eps[0][0].source; channel.target_count=1;
    channel.targets[0]=(ucn_native_target_t){.address=9,.binding_generation=1};
    if(hot) {
        hot_channels[0]=hot_channels[1]=channel;
        hot_channels[1].id=2; hot_channels[1].service_id=0x42; hot_channels[1].source_count=1;
        memset(&hot_channels[1].sources[1],0,sizeof(hot_channels[1].sources[1]));
    }
    nc.api_version=UCN_NATIVE_API_VERSION; nc.storage_layout=UCN_NATIVE_LAYOUT; nc.manifest_hash=UCN_NATIVE_MANIFEST_HASH;
    nc.lock.struct_size=sizeof(nc.lock); nc.lock.api_version=UCN_API_VERSION; nc.lock.enter=lock_enter; nc.lock.leave=lock_leave;
    for(unsigned i=0;i<3;i++) {
        ucn_i_native_routed_config_t cfg={0};
        routes[i].realm=1; routes[i].local_session_generation=1;
        routes[i].discovery_lifetime_us=1000; routes[i].reverse_lifetime_us=1000;
        for(unsigned j=0;j<adapters[i].link_count;j++) {
            adapters[i].links[j].frame_mtu=127; adapters[i].links[j].tx.submit=mesh_tx;
            if(hot) adapters[i].links[j].tx.cancel=mesh_cancel;
        }
        cfg.adapter=&adapters[i]; cfg.routes=&routes[i]; cfg.gate=peers[i][0]->owner.provider_gate;
        cfg.local=channel.sources[0]; cfg.local.address=addresses[i]; cfg.local.principal_digest=principal[i];
        if(!i) { cfg.gate=ac.owner.provider_gate; cfg.local.principal_digest=1; }
        cfg.now_us=mesh_clock; cfg.expires_at_us=3900; cfg.relay_lifetime_us=500; cfg.hop_limit=8;
        cfg.neighbors=neighbors[i]; cfg.neighbor_count=(uint16_t)counts[i]; cfg.control=&mesh_controls[i];
        cfg.reserve_c0=mesh_silent_enabled?mesh_h1_counter:mesh_counter;
        if(mesh_silent_enabled) cfg.counter_context=silent_hop;
        if(i) { cfg.forward_domains=mesh_flows; cfg.forward_count=2; }
        else { cfg.endpoints=hot?hot_endpoints:eps[0]; cfg.endpoint_count=hot?3:2; }
        CHECK(ucn_i_native_routed_init(&nodes[i],&cfg)==UCN_OK);
        if(reauth_mode) CHECK(ucn_i_routed_reauth_carrier_enable(&nodes[i],0x43U,identity_pair,true,false)==UCN_OK);
        nc.lock.context=&nlocks[i]; nc.instance=300U+i; nc.channels=i?NULL:hot?hot_channels:&channel;
        nc.channel_count=i?0:hot?2:1;
        if(!i) {
            relation.control_slot=1; relation.origin_payload_limit=64;
            relation.tx_enabled=relation.rx_enabled=1; relation.max_attempts=16;
            relation.retry_us=40; relation.window_us=1500;
            relation.type.schema_id=relation.type.revision=1; relation.type.payload_bytes=4;
            memset(relation.type.fingerprint,mismatch?0x28:0x19,32);
            CHECK(ucn_i_native_match_attach(&nodes[i],&mesh_match,&relation,1)==UCN_OK);
            if(reauth_mode) CHECK(mesh_reauth_attach(&a,&c)==0);
        }
        if(!i) {
            CHECK(ucn_native_init_backend(&nstorage[i],sizeof(nstorage[i]),&nodes[i].port,&nc,&native[i])==UCN_OK);
            CHECK(ucn_native_start(native[i],mesh_clock)==UCN_ERR_STATE &&
                  nodes[i].lifecycle==UCN_LIFECYCLE_INITIALIZED);
            CHECK(ucn_native_backend_enable_lifecycle(native[0],&mesh_lifecycle,sizeof(mesh_lifecycle))==UCN_OK);
            CHECK(ucn_publisher_create(native[0],1,&mesh_pub)==UCN_OK);
            if(hot) CHECK(ucn_publisher_create(native[0],2,&mesh_raw)==UCN_OK);
            CHECK(ucn_subscription_create(native[0],1,mesh_sample,NULL,&mesh_sub)==UCN_OK);
            CHECK(ucn_native_start(native[i],mesh_clock)==UCN_OK);
        } else {
            CHECK(nodes[i].port.start(&nodes[i],mesh_clock)==UCN_OK);
        }
    }
    /* C outbound uses a known eligible Route. Rust outbound proves its Route
     * through C0 over B; B can relay without any M6 configuration. */
    install_mtu(0,&c,0,small_route?100:127); install_mtu(1,&a,0,127); install_mtu(1,&c,1,127);
    install_mtu(2,&a,0,127); install_mtu(2,&c,1,127);
    if(mesh_silent_enabled) CHECK(mesh_h1_arm(reauth_mode==1?&silent_hop[1]:&silent_hop[2],false)==UCN_OK);
    nc.channels=hot?hot_channels:&channel; nc.channel_count=hot?2U:1U;
    puts("READY"); fflush(stdout);
    while(fgets(line,sizeof(line),stdin)) {
        uint16_t delivered; ucn_result_t tx=UCN_ERR_STATE;
        CHECK(sscanf(line," %c %" SCNu64 " %n",&op,&mesh_clock,&at)>=2);
        if(op=='q') break;
        if(hot && !reauth_mode) CHECK(mesh_hot_action(op,&tx)==0);
        if(reauth_mode && op=='a') tx=ucn_i_routed_reauth_start(&reauth,native[0],81U,mesh_clock);
        if(reauth_mode && op=='k') { reauth.v1_challenge_retained=false; tx=UCN_OK; }
        if(reauth_mode && op=='b') tx=ucn_i_routed_reauth_rearm(&reauth,native[0],reauth_mode==1?82U:0U,mesh_clock);
        if(mesh_cold_enabled && op=='d' && !mesh_boot && hot_fake.domains[3].witness_generation==1U) {
            /* The loss of only the evidence slots, with its independent
             * witness still at generation 1, is not a Factory reset. */
            memset(hot_fake.domains[3].slots,0xFF,sizeof(hot_fake.domains[3].slots)); tx=UCN_OK;
        }
        if(mesh_cold_enabled && op=='x' && !mesh_boot) CHECK(mesh_cold_mismatch(&tx)==0);
        if(mesh_cold_enabled && op=='z') CHECK(mesh_cold_reset(identity_pair,&b,&tx)==0);
        if(op=='w') {
            /* Same authenticated Origin, different live next hop both ways;
             * no Owner/key/endpoint swap happens here. */
            install_mtu(0,&c,1,127); install_mtu(1,&a,2,127);
            uint16_t invalidated;
            CHECK(ucn_i_route_invalidate_link(&routes[0],1,1,&invalidated)==UCN_OK);
            CHECK(ucn_i_route_invalidate_link(&routes[1],1,1,&invalidated)==UCN_OK);
        }
        if(op=='r' || op=='o') {
            size_t chars=strcspn(line+at,"\r\n"); CHECK(chars%2==0 && chars/2<=sizeof(p));
            bytes=chars/2;
            for(size_t i=0;i<bytes;i++) {
                unsigned v; CHECK(sscanf(line+at+2*i,"%2x",&v)==1); p[i]=(uint8_t)v;
            }
            if(op=='r') mesh_rx(1,1,9,p,bytes);
            else CHECK(mesh_old_origin(p,bytes)==0);
        }
        if(op=='l') CHECK(mesh_late_confirmation()==0);
        if(op=='p' && native[0]) {
            const uint8_t data[4]={0x11,0x22,0x33,0x44};
            tx=ucn_publish(native[0],mesh_pub,data,sizeof(data));
        }
        if(op=='g' && native[0]) {
            const uint8_t data[4]={0x11,0x42,0x33,0x44};
            CHECK(hot);
            tx=ucn_publish(native[0],mesh_raw,data,sizeof(data));
        }
        if(op!='r' && op!='g') {
            ucn_native_backend_message_t unused;
            uint8_t scratch[UCN_NATIVE_PAYLOAD_BYTES];
            if(native[0]) {
                CHECK(ucn_native_step(native[0],mesh_clock,2)==UCN_OK);
                if(reauth_mode && !mesh_boot) {
                    reauth_error=ucn_i_routed_reauth_step(&reauth,native[0],mesh_clock);
                    if(reauth.installed) { ac.handle=reauth.successor; ac.candidate=reauth.next; }
                }
                CHECK(ucn_native_dispatch(native[0],mesh_clock,8,&delivered)==UCN_OK);
                if(mesh_cold_enabled && mesh_boot==MESH_FRESH_FACADE && !mesh_raw_h1_replayed &&
                   ucn_i_match_data_ok(&nodes[0],0U,true,mesh_clock,4U) &&
                   ucn_i_match_data_ok(&nodes[0],0U,false,mesh_clock,4U)) {
                    static ucn_i_security_packet_workspace_t work;
                    ucn_i_security_hop_replay_handle_t replay;
                    const unsigned prior_deliveries=mesh_delivered;
                    CHECK(mesh_old_h1_length==49U);
                    ab.facts.now_us=mesh_clock;
                    CHECK(ucn_i_security_c1_hop_open(&ab.owner,ab.handle,&ab.facts,mesh_old_h1,mesh_old_h1_length,
                        &work,&replay)!=UCN_OK);
                    mesh_rx(0U,0U,8U,mesh_old_h1,mesh_old_h1_length); mesh_raw_h1_replayed=true;
                    CHECK(ucn_native_step(native[0],mesh_clock,2U)==UCN_OK);
                    CHECK(ucn_native_dispatch(native[0],mesh_clock,8U,&delivered)==UCN_OK && mesh_delivered==prior_deliveries);
                }
            } else if(mesh_boot==MESH_H1_MAINTENANCE) {
                mesh_silent_hop_t *h=&silent_hop[0];
                CHECK(mesh_h1_advance(h)==0);
                if(h->installed && silent_hop[1].installed) {
                    CHECK(ucn_i_adapter_set_rx_enabled(&adapters[0],false)==UCN_OK);
                    routes[0].local_session_generation=h->established.session.session_generation;
                    CHECK(mesh_cold_start_origin(identity_pair,&b,h->established.candidate.link_generation,&reauth_error)==0 &&
                        reauth_error==UCN_OK);
                }
            } else if(mesh_boot==MESH_MAINTENANCE) {
                CHECK(nodes[0].port.step(&nodes[0],mesh_clock,2)==UCN_OK);
                CHECK(nodes[0].port.poll(&nodes[0],&unused,scratch,sizeof(scratch))!=UCN_OK);
                CHECK(nodes[0].port.poll(&nodes[0],&unused,scratch,sizeof(scratch))!=UCN_OK);
                reauth_error=ucn_i_routed_reauth_step(&reauth,NULL,mesh_clock);
                if(reauth.installed) CHECK(mesh_cold_publish_root(identity_pair,nc,&relation)==0);
                else CHECK(mesh_cold_unpublished()==0);
            }
            for(unsigned i=1;i<3;i++) {
                CHECK(nodes[i].port.step(&nodes[i],mesh_clock,2)==UCN_OK);
                CHECK(nodes[i].port.poll(&nodes[i],&unused,scratch,sizeof(scratch))!=UCN_OK);
                CHECK(nodes[i].port.poll(&nodes[i],&unused,scratch,sizeof(scratch))!=UCN_OK);
            }
            if(mesh_silent_enabled) CHECK(mesh_h1_advance(reauth_mode==1?&silent_hop[1]:&silent_hop[2])==0);
        }
        for(unsigned i=0;i<mesh_frame_count;i++) {
            fputs("F ",stdout);
            for(size_t j=0;j<mesh_lengths[i];j++) printf("%02x",mesh_frames[i][j]);
            puts("");
        }
        mesh_frame_count=0;
        printf("T %d %u %u %u %u %u %u %u %u",(int)tx,mesh_delivered,mesh_seen[0],mesh_seen[1],
            mesh_match.relations[0].tx.phase,mesh_match.relations[0].rx.phase,mesh_seen[2],mesh_type_frames,
            mesh_discoveries);
        if(reauth_mode) {
            ucn_persistence_domain_view_t domain;
            CHECK(ucn_i_persistence_domain_get(hot_persist,hot_entry.domain,&domain)==UCN_OK);
            if(reauth.installed) CHECK(hot_fake.domains[2].witness_generation==domain.record_generation &&
                domain.record_generation==(reauth.recovery && reauth_mode==2?2U:ac.handle.session_generation));
            printf(" %u %" PRIu64 " %d %u",(unsigned)ac.handle.session_generation,domain.record_generation,
                (int)reauth_error,(unsigned)reauth.phase);
            if(mesh_silent_enabled) {
                const mesh_silent_hop_t *h=reauth_mode==1?&silent_hop[0]:&silent_hop[2];
                printf(" %" PRIu64 " %u",h->fake.domains[0].witness_generation,h->installed?h->established.session.session_generation:0U);
            }
        }
        puts(""); fflush(stdout);
    }
    return 0;
}
