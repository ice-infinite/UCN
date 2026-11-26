#ifndef UCN_PRODUCT_BOOT_H
#define UCN_PRODUCT_BOOT_H

#include "internal/ucn_native_join.h"

/* Fixed first-edition boot edge. The product Coordinator has exclusive access
 * to these Owners during boot. The provisioning policy supplies the exact
 * authority address-binding domain; it is never learned from the UART peer.
 * The Adapter must be newly configured, with RX disabled and no obligations.
 * This starts only JOIN: Capability/Native still require their live proofs. */
ucn_result_t ucn_product_boot_join(ucn_i_native_join_t *join,
    const ucn_i_native_join_config_t *config, uint64_t authority_binding_domain, uint64_t now_us);
#endif
