#ifndef UCN_INTERNAL_ROUTED_REAUTH_H
#define UCN_INTERNAL_ROUTED_REAUTH_H

#include "ucn/ucn.h"

#define UCN_I_ROUTED_REAUTH_RECORD_BYTES 144U
#define UCN_I_ROUTED_REAUTH_SIGN_DOMAIN "UCN6-ORIGIN-REAUTH-V1"
#define UCN_I_ROUTED_REAUTH_MESSAGE_BYTES (sizeof(UCN_I_ROUTED_REAUTH_SIGN_DOMAIN) - 1U + UCN_I_ROUTED_REAUTH_RECORD_BYTES)
#define UCN_I_ROUTED_REAUTH_V2_RECORD_BYTES 184U
#define UCN_I_ROUTED_REAUTH_V2_SIGN_DOMAIN "UCN6-ORIGIN-REAUTH-V2"
#define UCN_I_ROUTED_REAUTH_V2_MESSAGE_BYTES (sizeof(UCN_I_ROUTED_REAUTH_V2_SIGN_DOMAIN) - 1U + UCN_I_ROUTED_REAUTH_V2_RECORD_BYTES)
#define UCN_I_ROUTED_REAUTH_PREFIX_BYTES 20U
#define UCN_I_ROUTED_REAUTH_CHUNK_BYTES 64U
#define UCN_I_ROUTED_REAUTH_MAX_LOGICAL_BYTES 249U
#define UCN_I_ROUTED_REAUTH_MAX_PAYLOAD_BYTES 84U
#define UCN_I_ROUTED_REAUTH_FIRST_OPCODE 0x0017U
#define UCN_I_ROUTED_REAUTH_CAPSULE_BYTES 368U
#define UCN_I_ROUTED_REAUTH_CAPSULE_SCHEMA 0x0608U
#define UCN_I_ROUTED_REAUTH_CAPSULE_VERSION 1U

typedef struct ucn_i_routed_reauth_record {
    uint8_t canonical[UCN_I_ROUTED_REAUTH_RECORD_BYTES];
} ucn_i_routed_reauth_record_t;
typedef struct ucn_i_routed_reauth_v2_record {
    uint8_t canonical[UCN_I_ROUTED_REAUTH_V2_RECORD_BYTES];
} ucn_i_routed_reauth_v2_record_t;
typedef union ucn_i_routed_reauth_round_record {
    uint8_t canonical[UCN_I_ROUTED_REAUTH_V2_RECORD_BYTES];
    ucn_i_routed_reauth_record_t v1;
    ucn_i_routed_reauth_v2_record_t v2;
} ucn_i_routed_reauth_round_record_t;

typedef struct ucn_i_routed_reauth_fragment {
    uint64_t transaction;
    uint16_t total_bytes;
    uint8_t stage, index, data_bytes;
    uint8_t data[UCN_I_ROUTED_REAUTH_CHUNK_BYTES];
} ucn_i_routed_reauth_fragment_t;
typedef struct ucn_i_routed_reauth_capsule {
    uint8_t body[UCN_I_ROUTED_REAUTH_CAPSULE_BYTES];
} ucn_i_routed_reauth_capsule_t;
ucn_result_t ucn_i_routed_reauth_capsule_decode(const uint8_t *,size_t,ucn_i_routed_reauth_capsule_t *);

/* Structural codecs only; success does not attest identity or freshness.
 * 结构编解码；成功不表示身份或新鲜性已经认证。 */
ucn_result_t ucn_i_routed_reauth_record_decode(const uint8_t *, size_t,
    ucn_i_routed_reauth_record_t *);
ucn_result_t ucn_i_routed_reauth_record_encode(const ucn_i_routed_reauth_record_t *,
    uint8_t *, size_t);
ucn_result_t ucn_i_routed_reauth_v2_record_decode(const uint8_t *, size_t,
    ucn_i_routed_reauth_v2_record_t *);
ucn_result_t ucn_i_routed_reauth_v2_record_encode(const ucn_i_routed_reauth_v2_record_t *,
    uint8_t *, size_t);
/* Prefix includes canonical ProtocolOpcode at Payload offset zero.
 * 前缀含 Payload 零偏移协议 Opcode。 */
ucn_result_t ucn_i_routed_reauth_fragment_decode(const uint8_t *, size_t,
    ucn_i_routed_reauth_fragment_t *);
ucn_result_t ucn_i_routed_reauth_fragment_encode(const ucn_i_routed_reauth_fragment_t *,
    uint8_t *, size_t, size_t *);

#endif
