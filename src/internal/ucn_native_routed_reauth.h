#ifndef UCN_INTERNAL_NATIVE_ROUTED_REAUTH_H
#define UCN_INTERNAL_NATIVE_ROUTED_REAUTH_H

#include "internal/ucn_routed_reauth.h"
#include "internal/ucn_native_routed.h"
#include "internal/ucn_native_join.h"

/* Explicitly provision a private routed maintenance Service on an endpoint or
 * relay before starting the Root. No policy downgrade or raw registration. */
ucn_result_t ucn_i_routed_reauth_carrier_enable(ucn_i_native_routed_t *,uint16_t,
    const ucn_i_security_binding_t[2],bool,bool);
/* Origin Coordinator-only stage on the existing bounded routed TX holder.
 * The caller advances a fragment only after reading an actual terminal result. */
ucn_result_t ucn_i_routed_reauth_carrier_send(ucn_i_native_routed_t *,
    const ucn_i_security_current_facts_t *,uint32_t,uint64_t,const uint8_t *,size_t);
enum { UCN_I_REAUTH_TX_IDLE, UCN_I_REAUTH_TX_WAIT, UCN_I_REAUTH_TX_SUCCESS, UCN_I_REAUTH_TX_FAILED };
enum { UCN_I_REAUTH_WORK_IDLE, UCN_I_REAUTH_WORK_SESSION, UCN_I_REAUTH_WORK_PREPARED, UCN_I_REAUTH_WORK_CONSUMED };

typedef ucn_result_t (*ucn_i_routed_reauth_sign_fn)(void *, const uint8_t[16],
    const uint8_t *, size_t, uint8_t[64], uint8_t *);
typedef ucn_result_t (*ucn_i_routed_reauth_verify_fn)(void *, const uint8_t[16],
    const uint8_t *, size_t, const uint8_t *, uint8_t);
typedef ucn_result_t (*ucn_i_routed_reauth_nonce_fn)(void *, uint64_t *);
typedef ucn_result_t (*ucn_i_routed_reauth_current_binding_fn)(void *,const ucn_i_security_binding_t *,
    uint64_t,ucn_i_identity_binding_view_t *);

typedef struct ucn_i_routed_reauth_service_template {
    uint16_t service,payload_bytes;
    uint8_t minimum,inbound,outbound;
} ucn_i_routed_reauth_service_template_t;
typedef struct ucn_i_routed_reauth_capsule_lane {
    ucn_i_routed_reauth_capsule_t evidence,readback;
    uint8_t hello_proof[64],digest[16];
    uint64_t goal_record,goal_tx,consumed_transaction;
    uint16_t domain_generation;
    uint8_t mode;
} ucn_i_routed_reauth_capsule_lane_t;

typedef struct ucn_i_routed_reauth_config {
    ucn_i_native_routed_t *root;
    ucn_i_security_owner_t *security;
    ucn_persistence_owner_t *persistence;
    ucn_i_identity_owner_t *identity;
    ucn_i_identity_handle_t local, peer;
    ucn_i_security_handle_t predecessor;
    uint64_t domain_id;
    void *product_context;
    ucn_i_native_join_authority_fn authority;
    ucn_i_native_join_policy_fn configure_session_policy;
    ucn_i_routed_reauth_sign_fn sign;
    ucn_i_routed_reauth_verify_fn verify;
    ucn_i_routed_reauth_nonce_fn fresh;
    ucn_i_routed_reauth_capsule_lane_t *capsule;
    uint64_t capsule_domain;
    uint16_t capsule_owner;
    /* Cold maintenance-only Root may use live static product Bindings from
     * trusted credential assembly instead of borrowing a live Identity Owner. */
    ucn_i_routed_reauth_current_binding_fn current_binding;
    uint16_t cold_authority_owner,cold_identity_persistence_owner;
    const ucn_i_routed_reauth_service_template_t *cold_services;
    uint16_t cold_service_count;
    struct ucn_i_native_capability *cold_h1;
    uint16_t cold_h1_slot;
    uint64_t cold_match_retry_us;
    uint64_t timeout_us, session_lifetime_us, retry_us;
    uint16_t owner_instance, attempt_cap;
    uint8_t initiator, proof_bytes;
} ucn_i_routed_reauth_config_t;

typedef struct ucn_i_routed_reauth {
    uint32_t magic, operation, sequence;
    ucn_i_routed_reauth_config_t config;
    ucn_native_t *native;
    ucn_i_security_candidate_t old, actual, next;
    ucn_i_security_current_facts_t current;
    ucn_i_identity_authority_view_t frozen_authority;
    ucn_i_identity_binding_view_t frozen_local, frozen_peer;
    ucn_i_security_handle_t successor;
    ucn_i_security_durability_base_t base;
    ucn_i_security_requirement_view_t requirement;
    ucn_handle_t persistence_handle;
    const ucn_i_security_acl_rule_t *session_acl;
    ucn_i_routed_reauth_round_record_t record, incoming;
    ucn_i_callback_claim_t claim;
    uint64_t started, deadline, retry_at, rx_transaction, rx_until, authority_deadline;
    uint64_t old_transaction, old_initiator_nonce, old_responder_nonce, v1_commit_record, v1_commit_tx;
    uint16_t callbacks, session_acl_count, tx_bytes, rx_bytes, attempts;
    uint8_t phase, rx_stage, rx_mask, tx_stage, tx_index, round_done, work, active, installed;
    bool failed, fenced, recovery, v1_challenge_retained, v1_commit_observed, cold, cold_taken,
        cold_proof_ready, cold_accept_verified;
    uint8_t logical_tx[UCN_I_ROUTED_REAUTH_MAX_LOGICAL_BYTES], logical_rx[UCN_I_ROUTED_REAUTH_MAX_LOGICAL_BYTES];
    uint8_t challenge_proof[64], response_proof[64], message[UCN_I_ROUTED_REAUTH_V2_MESSAGE_BYTES];
    uint8_t v1_expected_digest[32], v1_commit_body_digest[16], pending_body_digest[16];
    union {
        struct {
            ucn_i_routed_reauth_fragment_t fragment;
            uint8_t payload[UCN_I_ROUTED_REAUTH_MAX_PAYLOAD_BYTES];
            ucn_i_sha256_workspace_t hash;
        } wire;
        struct {
            ucn_i_identity_authority_view_t authority;
            ucn_i_identity_binding_view_t local, peer;
        } parents;
        struct {
            ucn_persistence_domain_view_t domain;
            ucn_i_security_candidate_t decoded;
            ucn_i_security_codec_workspace_t security_codec;
            uint8_t body[UCN_I_SECURITY_RECORD_BYTES], original[UCN_I_SECURITY_RECORD_BYTES];
            uint8_t expected_digest[16], proof_pair[128];
            ucn_i_security_origin_recovery_call_t recovery_call;
            ucn_i_security_origin_recovery_workspace_t recovery_work;
            ucn_persistence_request_t request;
            ucn_i_persist_record_meta_t meta;
            ucn_i_persist_codec_workspace_t codec;
            ucn_persistence_proof_t proof;
            ucn_i_security_durability_proof_t projected;
            ucn_persistence_request_view_t view;
        } durable;
    } scratch;
} ucn_i_routed_reauth_t;

ucn_result_t ucn_i_routed_reauth_attach(ucn_i_routed_reauth_t *,const ucn_i_routed_reauth_config_t *,uint64_t);
ucn_result_t ucn_i_routed_reauth_cold_attach(ucn_i_routed_reauth_t *,const ucn_i_routed_reauth_config_t *,uint64_t);
ucn_result_t ucn_i_routed_reauth_cold_attach_silent(ucn_i_routed_reauth_t *,const ucn_i_routed_reauth_config_t *,uint64_t);
ucn_result_t ucn_i_routed_reauth_cold_start(ucn_i_routed_reauth_t *,uint64_t,uint64_t);
ucn_result_t ucn_i_routed_reauth_cold_take(ucn_i_routed_reauth_t *,uint64_t,ucn_i_security_handle_t *);
/* Entry points for the sole Product Coordinator. Step is called outside the
 * facade's active step, after the facade has retired adapter RX claims. */
ucn_result_t ucn_i_routed_reauth_start(ucn_i_routed_reauth_t *,ucn_native_t *,uint64_t,uint64_t);
ucn_result_t ucn_i_routed_reauth_rearm(ucn_i_routed_reauth_t *,ucn_native_t *,uint64_t,uint64_t);
ucn_result_t ucn_i_routed_reauth_step(ucn_i_routed_reauth_t *,ucn_native_t *,uint64_t);
ucn_result_t ucn_i_routed_reauth_carrier_current(ucn_i_routed_reauth_t *,uint64_t);
void ucn_i_routed_reauth_take_carrier(ucn_i_routed_reauth_t *,uint32_t,const uint8_t *,size_t);
ucn_result_t ucn_i_routed_reauth_load_base(ucn_i_routed_reauth_t *);
ucn_result_t ucn_i_routed_reauth_revalidate_base(ucn_i_routed_reauth_t *);
ucn_result_t ucn_i_routed_reauth_recover_base(ucn_i_routed_reauth_t *);
ucn_result_t ucn_i_routed_reauth_persist(ucn_i_routed_reauth_t *,uint64_t);
ucn_result_t ucn_i_routed_reauth_finish(ucn_i_routed_reauth_t *,uint64_t);
ucn_result_t ucn_i_routed_reauth_gate_enter(ucn_i_routed_reauth_t *,bool);
ucn_result_t ucn_i_routed_reauth_gate_leave(ucn_i_routed_reauth_t *,ucn_result_t);
ucn_result_t ucn_i_routed_reauth_capsule_prepare(ucn_i_routed_reauth_t *,uint64_t,uint64_t,const uint8_t[16],uint64_t);
ucn_result_t ucn_i_routed_reauth_capsule_consume(ucn_i_routed_reauth_t *,uint64_t,uint64_t);
ucn_result_t ucn_i_routed_reauth_capsule_progress(ucn_i_routed_reauth_t *,uint64_t);
ucn_result_t ucn_i_routed_reauth_capsule_load(ucn_i_routed_reauth_t *);
ucn_result_t ucn_i_routed_reauth_capsule_current(ucn_i_routed_reauth_t *);
ucn_result_t ucn_i_routed_reauth_load_cold_session(ucn_i_routed_reauth_t *);
ucn_result_t ucn_i_routed_reauth_after_capsule(ucn_i_routed_reauth_t *,uint64_t);
void ucn_i_routed_reauth_discard_prepared(ucn_i_routed_reauth_t *);
ucn_result_t ucn_i_routed_reauth_cold_policy(const ucn_i_routed_reauth_t *);

#endif
