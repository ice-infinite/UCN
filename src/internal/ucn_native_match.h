#ifndef UCN_INTERNAL_NATIVE_MATCH_H
#define UCN_INTERNAL_NATIVE_MATCH_H
#include "internal/ucn_native_routed.h"

#define UCN_I_MATCH_BYTES 56U
enum { UCN_I_MATCH_IDLE, UCN_I_MATCH_WAIT, UCN_I_MATCH_READY, UCN_I_MATCH_CLOSED };
typedef struct ucn_i_match_type {
    uint32_t schema_id;
    uint16_t revision, payload_bytes;
    uint8_t fingerprint[32];
} ucn_i_match_type_t;
typedef struct ucn_i_match_body {
    uint64_t transaction;
    uint32_t generation;
    uint16_t service;
    uint8_t kind;
    ucn_i_match_type_t type;
} ucn_i_match_body_t;
typedef struct ucn_i_native_match_config {
    uint16_t data_slot, control_slot;
    /* Trusted end-to-end Payload cap for independently provisioned Origin.
     * Zero requires the existing combined Session/Capability path. */
    uint16_t origin_payload_limit;
    uint8_t tx_enabled, rx_enabled, max_attempts;
    uint64_t retry_us, window_us;
    ucn_i_match_type_t type;
} ucn_i_native_match_config_t;
typedef struct ucn_i_match_direction {
    uint64_t transaction, deadline, next;
    uint8_t phase, attempts, sent;
} ucn_i_match_direction_t;
typedef struct ucn_i_match_relation {
    ucn_i_native_match_config_t config;
    ucn_i_match_direction_t tx, rx;
    ucn_i_match_type_t rejected;
    uint64_t until;
    uint32_t generation, data_epoch, control_epoch;
    uint8_t reply, rx_ok;
} ucn_i_match_relation_t;
typedef struct ucn_i_native_match {
    ucn_native_publish_gate_t gates[UCN_I_NATIVE_ENDPOINTS-1U];
    ucn_i_match_relation_t relations[UCN_I_NATIVE_ENDPOINTS-1U];
    ucn_i_match_body_t body;
    uint8_t wire[UCN_I_MATCH_BYTES];
    ucn_native_t *origin_native;
    uint32_t origin_command_cutoff[UCN_I_NATIVE_ENDPOINTS];
    ucn_i_security_candidate_t origin_successor;
    uint16_t count, cursor, holder;
    uint8_t holder_kind;
} ucn_i_native_match_t;

/* Exclusive setup immediately after routed init, before Facade init/preflight.
 * Same private control Service for all peers, no public Channel. Zero storage
 * remains borrowed through teardown. Combined sessions require the dynamic
 * Coordinator before start; independent Origin needs its own payload policy. */
ucn_result_t ucn_i_native_match_attach(ucn_i_native_routed_t *,ucn_i_native_match_t *,
    const ucn_i_native_match_config_t *,uint16_t);
/* Serialized, trusted Product ingress: old Origin group already fenced and
 * physically drained; successor already verified and activated by the exact
 * same Security Owner via durability. No Hop/Route or application handles
 * are changed, and no caller-selected subset of services can be published. */
ucn_result_t ucn_i_native_routed_handoff_origin(ucn_i_native_routed_t *,
    ucn_native_t *,ucn_i_security_owner_t *,ucn_i_security_handle_t,ucn_i_security_handle_t,uint64_t);
ucn_result_t ucn_i_match_origin_group_check(const ucn_i_native_routed_t *,ucn_i_security_owner_t *,
    ucn_i_security_handle_t);
ucn_result_t ucn_i_match_origin_policy_check(ucn_i_native_routed_t *,ucn_native_t *,ucn_i_security_owner_t *,
    ucn_i_security_handle_t,const ucn_i_security_candidate_t *,const ucn_i_security_acl_rule_t *,uint16_t);
void ucn_i_match_fence_endpoints(ucn_i_native_routed_t *,uint8_t);
ucn_result_t ucn_i_match_command_current(const ucn_i_native_match_t *,uint16_t,const uint8_t *);
bool ucn_i_match_decode(const uint8_t *,size_t,ucn_i_match_body_t *);
bool ucn_i_match_encode(const ucn_i_match_body_t *,uint8_t *,size_t);
uint64_t ucn_i_match_deadline(uint64_t,uint64_t,uint64_t);
size_t ucn_i_match_frame_budget(uint8_t width,const ucn_i_match_type_t *);
void ucn_i_match_accept(ucn_i_match_relation_t *,const ucn_i_match_body_t *,uint64_t);
ucn_result_t ucn_i_match_start(ucn_i_native_routed_t *,uint64_t);
void ucn_i_match_refresh(ucn_i_native_routed_t *);
void ucn_i_match_drive(ucn_i_native_routed_t *);
bool ucn_i_match_receive(ucn_i_native_routed_t *,uint16_t);
bool ucn_i_match_data_ok(const ucn_i_native_routed_t *,uint16_t,bool,uint64_t,size_t);
bool ucn_i_match_holder_ok(const ucn_i_native_routed_t *);
bool ucn_i_match_private(const ucn_i_native_routed_t *,uint16_t);
bool ucn_i_match_channel(const ucn_i_native_routed_t *,const ucn_native_channel_t *);
/* Internal routed phases; never application-supplied authentication evidence. */
ucn_result_t ucn_i_match_parent(ucn_i_native_routed_t *,ucn_i_match_relation_t *,uint64_t,
    uint64_t *,uint32_t *,bool *,bool *);
ucn_result_t ucn_i_match_stage(ucn_i_native_routed_t *,const ucn_i_match_relation_t *,uint64_t);
#endif
