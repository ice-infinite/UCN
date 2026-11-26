#ifndef UCN_INTERNAL_NATIVE_SERVICE_H
#define UCN_INTERNAL_NATIVE_SERVICE_H
#include "ucn/ucn_native_backend.h"

/* Routed endpoint slots name a peer AND a Service. The legacy peer-wide
 * facade SPI has no Service selector and cannot distinguish sibling slots. */
typedef struct ucn_native_backend_service_requirements {
    uint16_t payload_bytes;
    uint8_t minimum, inbound, outbound;
} ucn_native_backend_service_requirements_t;
ucn_result_t ucn_native_backend_running(ucn_native_t *,const ucn_native_backend_t *);
/* NULL samples the monotone enqueue boundary while the actor is idle;
 * non-NULL identifies the exact command passed by Native's send actor. */
ucn_result_t ucn_native_backend_command_order(ucn_native_t *,const uint8_t *payload,uint32_t *out);
ucn_result_t ucn_native_backend_retire_service(ucn_native_t *, uint16_t service,
    ucn_native_source_t, ucn_native_scope_t);
ucn_result_t ucn_native_backend_service_quiescent(ucn_native_t *, uint16_t service,
    ucn_native_source_t, ucn_native_scope_t, bool *);
ucn_result_t ucn_native_backend_retired_service_requirements(ucn_native_t *, uint16_t service,
    ucn_native_source_t, ucn_native_scope_t, ucn_native_backend_service_requirements_t *);
#endif
