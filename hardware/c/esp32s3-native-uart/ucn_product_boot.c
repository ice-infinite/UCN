#include "ucn_product_boot.h"
#include "internal/ucn_stack.h"

#include <string.h>

static ucn_result_t require_domain(const ucn_persistence_owner_t *owner, uint64_t id,
    ucn_persist_domain_kind_t kind, uint16_t schema, ucn_persistence_domain_view_t *view)
{
    ucn_persist_domain_key_t key = {0};
    ucn_result_t result;
    key.domain_id = id;
    key.domain_kind = kind;
    result = ucn_i_persistence_domain_get(owner, key, view);
    if (result != UCN_OK) return result;
    if (!view->required || view->schema_id != schema || view->schema_version != 1U)
        return UCN_ERR_CONFIG;
    return view->state == UCN_PERSIST_DOMAIN_READY && !view->pending ? UCN_OK : UCN_ERR_STATE;
}

static UCN_I_STACK_PHASE ucn_result_t verify_anchor(const ucn_i_native_join_config_t *c, uint64_t id, uint64_t now)
{
    ucn_persistence_domain_view_t stored;
    ucn_i_identity_binding_view_t active;
    ucn_result_t result = require_domain(c->persistence, id, UCN_PERSIST_DOMAIN_IDENTITY_BINDING,
        UCN_I_IDENTITY_BINDING_SCHEMA_ID, &stored);
    if (result != UCN_OK) return result;
    if (stored.record_generation == 0U || stored.current_transaction_id == 0U)
        return UCN_ERR_ACCESS;
    result = ucn_i_identity_binding_get(c->identity, c->authority_binding, now, &active);
    if (result != UCN_OK) return result;
    /* Match the still-active proof to the recovered history, not just a
     * nonempty slot or the volatile address cached by the previous boot. */
    if (active.record_generation != stored.record_generation ||
        active.witness_generation != stored.record_generation ||
        active.foundation_transaction_id != stored.current_transaction_id ||
        memcmp(active.body_digest, stored.body_digest, sizeof(stored.body_digest)) != 0)
        return UCN_ERR_SECURITY;
    return UCN_OK;
}

ucn_result_t ucn_product_boot_join(ucn_i_native_join_t *join,
    const ucn_i_native_join_config_t *c, uint64_t authority_binding_domain, uint64_t now)
{
    ucn_persistence_domain_view_t view;
    ucn_result_t result;
    bool ready, drained;
    if (!join || !c || !c->persistence || !c->identity || !c->adapter || !now || !authority_binding_domain ||
        !c->binding_domain_id || !c->session_domain_id || authority_binding_domain == c->binding_domain_id)
        return UCN_ERR_ARGUMENT;
    result = ucn_i_persistence_owner_lock(c->persistence);
    if (result != UCN_OK) return result;
    ready = c->persistence->owner_phase == UCN_I_PERSIST_OWNER_READY;
    if (c->persistence->runtime_instance != c->identity->runtime_instance ||
        c->persistence->owner_instance != c->identity->persistence_owner_instance)
        ready = false;
    ucn_i_persistence_owner_unlock(c->persistence);
    if (!ready) return UCN_ERR_STATE;
    result = require_domain(c->persistence, c->binding_domain_id, UCN_PERSIST_DOMAIN_IDENTITY_BINDING,
        UCN_I_IDENTITY_BINDING_SCHEMA_ID, &view);
    if (result != UCN_OK) return result;
    result = require_domain(c->persistence, c->session_domain_id, UCN_PERSIST_DOMAIN_SECURITY_HIGH_WATER,
        UCN_I_SECURITY_RECORD_SCHEMA_ID, &view);
    if (result != UCN_OK) return result;
    result = verify_anchor(c, authority_binding_domain, now);
    if (result != UCN_OK) return result;
    result = ucn_i_adapter_obligations_drained(c->adapter, &drained);
    if (result != UCN_OK) return result;
    /* This is a cold-start Coordinator edge. Do not take over live ingress. */
    if (!drained || c->adapter->rx_enabled) return UCN_ERR_STATE;
    result = ucn_i_native_join_init(join, c, now);
    if (result != UCN_OK) return result;
    result = ucn_i_adapter_set_rx_enabled(c->adapter, true);
    if (result != UCN_OK) {
        /* No submit, persistence write or RX was started by JOIN init. */
        memset(join, 0, sizeof(*join));
    }
    return result;
}
