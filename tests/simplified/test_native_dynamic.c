/* Real JOIN -> durable Session -> authenticated Capability -> Native Pub/Sub.
 * Host Driver/provider only; no fabricated authenticated event or hardware. */
#define UCN_CAPABILITY_FIXTURE_ONLY
#define UCN_NATIVE_DYNAMIC_CONTROL_FIXTURE
#include <stdlib.h>
#include "test_native_capability.c"
#include "internal/ucn_native_dynamic.h"
#include "native_reauth_fixture.h"
#include "internal/ucn_native_route_control.h"

#if UCN_PERSIST_DOMAIN_COUNT >= 3U
#define UCN_TEST_SECOND_SERVICE_BYTES 33U
#include "native_dynamic_fixture.h"
static uint64_t clock_now;
static unsigned callbacks[2], callbacks_second[2];
static size_t business_bytes;
static unsigned route_packets;
static unsigned business_packets;
static bool reject_route_mtu;
typedef struct hot_bank {
    ucn_i_native_reauth_t roots[2];
    native_reauth_fixture_t products[2];
    ucn_i_native_capability_t capabilities[2];
    ucn_i_native_capability_config_t configs[2];
    ucn_i_security_acl_rule_t rules[2][64];
} hot_bank_t;
static hot_bank_t hot_banks[3],*hot;
#define renewal (hot->roots)
#define renewal_product (hot->products)
#define successor_cap (hot->capabilities)
#define successor_config (hot->configs)
#define fresh_rules (hot->rules)
static ucn_i_native_join_current_t renewed[2];
#ifndef UCN_NATIVE_SMALL_MTU_TEST
static union {
    ucn_i_security_acl_rule_t rules[UCN_I_SECURITY_SESSION_ACL_MAX];
    ucn_i_native_join_current_t reauth_view;
    ucn_i_security_session_view_t session_view;
    ucn_i_security_requirement_view_t requirement_view;
    ucn_node_view_t node_view;
} repaired_policy;
#define repaired_rules (repaired_policy.rules)
static uint16_t repaired_prefix_count;
static bool reject_expired_repair;
static bool recover_expired;
static bool expire_discovery_lease;
static bool recover_reopened;
static const uint32_t reopened_generations[2]={13U,19U};
static bool hold_old_business;
static size_t old_business_bytes;
static uint8_t old_business[UCN_ADAPTER_FRAME_BYTES];
static ucn_driver_token_t old_business_token;
static bool hold_accept, accepted_token_live;
static ucn_driver_token_t accepted_token;

static int repair_alias_denied(ucn_i_security_handle_t session, uint64_t now)
{
    ucn_i_security_acl_rule_t before[UCN_I_SECURITY_SESSION_ACL_MAX];
    memcpy(before,repaired_rules,sizeof(before));
    REQUIRE(ucn_i_native_reauth_bindings_current(&renewal[0],now,&repaired_policy.reauth_view)==UCN_ERR_ARGUMENT);
    REQUIRE(ucn_i_native_reauth_session_current(&renewal[0],now,&repaired_policy.reauth_view)==UCN_ERR_ARGUMENT);
    REQUIRE(ucn_i_security_session_get(&device.security,session,&repaired_policy.session_view)==UCN_ERR_ARGUMENT);
    REQUIRE(ucn_i_security_requirement_get(&device.security,session,&repaired_policy.requirement_view)==UCN_ERR_ARGUMENT);
    REQUIRE(memcmp(before,repaired_rules,sizeof(before))==0);
    return 0;
}
#endif

static ucn_result_t renewed_policy(void *context,const ucn_i_security_candidate_t *candidate,
    const ucn_i_security_acl_rule_t **out,uint16_t *count)
{
    native_reauth_fixture_t *f=context;
    unsigned index=f->prior==&device?0U:1U;
    ucn_result_t r=fill_capability_policy(fresh_rules[index],candidate,out,count);
#ifndef UCN_NATIVE_SMALL_MTU_TEST
    if(r==UCN_OK && !reject_route_mtu && ((recover_expired && index==1U && candidate->session_generation==2U) ||
        (!recover_expired && index==0U && candidate->session_generation==4U))) {
        uint16_t i, kept=0U;
        for(i=0U;i<*count;++i) {
            const ucn_i_security_acl_rule_t *rule=&fresh_rules[index][i];
            if(rule->service_id==2U && rule->direction==UCN_I_SECURITY_ACCESS_OUTBOUND &&
                memcmp(rule->context_fingerprint,candidate->hop_fingerprint,16U)==0) {
                repaired_rules[*count-1U]=*rule;
                continue;
            }
            fresh_rules[index][kept++]=*rule;
        }
        *count=kept;
        repaired_prefix_count=kept;
        memcpy(repaired_rules,fresh_rules[index],kept*sizeof(*repaired_rules));
    }
#endif
    return r;
}

static void sample_received(void *ctx, const ucn_native_sample_t *sample)
{
    if(sample->payload_bytes != (sample->channel_id==2U ? UCN_TEST_SECOND_SERVICE_BYTES : 4U) ||
        sample->payload[0] != 0x55U) abort();
    if(sample->channel_id==1U) ++callbacks[(size_t)(uintptr_t)ctx];
    else if(sample->channel_id==2U) ++callbacks_second[(size_t)(uintptr_t)ctx];
    else abort();
}
static ucn_driver_submit_result_t network_submit(void *ctx, ucn_link_handle_t ignored,
    const uint8_t *bytes, size_t count, ucn_driver_token_t token)
{
    native_join_fixture_t *from = ctx;
    native_join_fixture_t *to = from == &device ? &authority : &device;
    ucn_rx_meta_t meta = {0}; ucn_link_handle_t link;
    (void)ignored; (void)token;
    meta.struct_size = sizeof(meta); meta.api_version = UCN_API_VERSION;
    meta.timestamp_us = clock_now; meta.sender_discriminator = 77U;
    if (bytes[0] == 0x61U) { business_bytes = count; ++business_packets; }
#ifndef UCN_NATIVE_SMALL_MTU_TEST
    if(hold_old_business && from==&device && bytes[0]==0x61U) {
        hold_old_business=false; old_business_token=token; old_business_bytes=count;
        memcpy(old_business,bytes,count);
        return UCN_DRIVER_SUBMITTED;
    }
#endif
    if(bytes[0]==0x60U) {
        ucn_i_c0_frame_t frame;
        if(ucn_i_c0_decode(bytes,count,2U,UCN_I_CONTROL_H1,&frame)==UCN_OK && frame.opcode>=0x201U) ++route_packets;
#ifndef UCN_NATIVE_SMALL_MTU_TEST
        if(hold_accept && from==&authority && ucn_i_c0_decode(bytes,count,2U,UCN_I_CONTROL_H0,&frame)==UCN_OK &&
            frame.opcode==0x14U) {
            hold_accept=false; accepted_token_live=true; accepted_token=token;
            return UCN_DRIVER_SUBMITTED; /* Exact physical token remains held by the driver. */
        }
#endif
    }
    if (ucn_i_adapter_link_handle(&to->adapter, 0U, &link) != UCN_OK ||
        ucn_i_adapter_rx_publish(&to->adapter, link, bytes, count, &meta) != UCN_OK)
        return UCN_DRIVER_NOT_SUBMITTED;
    return UCN_DRIVER_COMPLETE;
}
static int assemble(unsigned index, native_join_fixture_t *fixture,
    const ucn_i_native_join_current_t *current, ucn_i_native_capability_t *capability)
{
    REQUIRE(assemble_dynamic_root_services(index, fixture, current, capability, clock_now,
        sample_received, (void *)(uintptr_t)index, 2U) == 0);
    fixture->adapter.links[0].tx.submit = network_submit;
    return 0;
}
static int dynamic_roundtrip(void)
{
    const uint8_t payload[4] = {0x55, 2, 3, 4}; uint16_t delivered; unsigned i;
    const uint8_t second[UCN_TEST_SECOND_SERVICE_BYTES] = {0x55, 2, 3, 4};
    ucn_native_status_t status;
#ifndef UCN_NATIVE_SMALL_MTU_TEST
    if(expire_discovery_lease) REQUIRE(capability_ready_pair_with_peer_discovery_lease(5000U)==0);
    else
#endif
        REQUIRE(capability_ready_pair()==0);
    clock_now = capability_ready_now;
    REQUIRE(assemble(0U, &device, &current_device, &cap) == 0);
    REQUIRE(assemble(1U, &authority, &current_authority, &peer_cap) == 0);
    REQUIRE(backend[0].port.local_view(&backend[0],(ucn_node_view_t *)device.identity_rules)==UCN_ERR_ARGUMENT);
    REQUIRE(ucn_publish(application[0], publisher[0], payload, sizeof(payload)) == UCN_OK);
    for (i = 0U; i < 10U; ++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0], clock_now, 4U) == UCN_OK);
        REQUIRE(ucn_native_step(application[1], clock_now, 4U) == UCN_OK);
        REQUIRE(ucn_native_dispatch(application[1], clock_now, 4U, &delivered) == UCN_OK);
    }
    REQUIRE(callbacks[1] == 1U && business_bytes == 49U);
    /* Queue actual events for both old scopes; neither may leak to a
     * subscriber after the Session fence, even though its handle survives. */
    REQUIRE(ucn_publish(application[0],publisher[0],payload,sizeof(payload))==UCN_OK);
    for(i=0U;i<12U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
    }
    REQUIRE(ucn_publish(application[0],publisher_second[0],second,sizeof(second))==UCN_OK);
    for(i=0U;i<12U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
    }
    REQUIRE(ucn_native_status(application[1],&status)==UCN_OK && status.pending_events==2U);
    return 0;
}
static int exchange_successor(unsigned cycle)
{
    unsigned i;
    hot=&hot_banks[cycle];
    native_reauth_fixture_configure(&renewal_product[0],&device,&renewal[0],true,0x1234U+cycle,101U+cycle);
    native_reauth_fixture_configure(&renewal_product[1],&authority,&renewal[1],false,0x5678U+cycle,0U);
    for(i=0U;i<2U;++i) {
        renewal_product[i].config.configure_session_policy=renewed_policy;
#ifndef UCN_NATIVE_SMALL_MTU_TEST
        if(recover_reopened) renewal_product[i].config.link_generation=reopened_generations[i];
#endif
        REQUIRE(ucn_i_native_reauth_init(&renewal[i],&renewal_product[i].config,clock_now)==UCN_OK);
        REQUIRE(ucn_i_native_dynamic_attach_reauth(&dynamic[i],0U,&renewal[i],clock_now)==UCN_OK);
        REQUIRE(backend[i].port.local_view(&backend[i],(ucn_node_view_t *)&renewal[i])==UCN_ERR_ARGUMENT);
    }
    /* Sole Native Coordinator owns every RX, including four raw Reauth stages. */
    for(i=0U;i<10000U;++i) {
        ucn_persistence_step_result_t progress;
        ++clock_now;
        REQUIRE(ucn_i_persistence_step(device.persistence,clock_now,1U,&progress)==UCN_OK);
        REQUIRE(ucn_i_persistence_step(authority.persistence,clock_now,1U,&progress)==UCN_OK);
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
        if(ucn_i_native_reauth_session_current(&renewal[0],clock_now,&renewed[0])==UCN_OK &&
            ucn_i_native_reauth_session_current(&renewal[1],clock_now,&renewed[1])==UCN_OK) break;
    }
    REQUIRE(i<10000U && renewed[0].candidate.session_generation==2U+cycle && renewed[1].candidate.session_generation==2U+cycle);
    for(i=0U;i<2U;++i) {
        const ucn_i_native_capability_t *prior=dynamic[i].current[0];
        const uint32_t scope_generation=backend[i].endpoint_generation[0];
        successor_config[i]=prior->config; successor_config[i].session=renewed[i].session;
        successor_config[i].candidate=renewed[i].candidate; successor_config[i].has_predecessor=1U;
        successor_config[i].predecessor=dynamic[i].predecessor[0];
        successor_config[i].link_generation=renewed[i].candidate.link_generation;
        successor_config[i].local_record.link.link_instance_generation=renewed[i].candidate.link_generation;
        successor_config[i].local_record.capability_generation=2U+cycle;
#ifndef UCN_NATIVE_SMALL_MTU_TEST
        if(recover_reopened) successor_config[i].local_record.capability_generation=prior->config.local_record.capability_generation;
#endif
#ifdef UCN_NATIVE_SMALL_MTU_TEST
        /* An authenticated successor SELECT(T32) fits Service 1, but cannot
         * carry the already configured 33-byte shape of Service 2. */
        if(cycle==2U && !reject_route_mtu) successor_config[i].local_record.peer.max_message_class=UCN_I_MESSAGE_T32;
        if(cycle==2U && reject_route_mtu && i==0U) successor_config[i].local_record.link.processing_frame_mtu=126U;
#endif
        successor_config[i].deadline_us=clock_now+100000U;
#ifndef UCN_NATIVE_SMALL_MTU_TEST
        if(recover_reopened) {
            const uint32_t locator=successor_config[i].physical_peer;
            successor_config[i].physical_peer=locator+1U;
            REQUIRE(ucn_i_native_capability_init(&successor_cap[i],&successor_config[i],clock_now)==UCN_ERR_STATE);
            successor_config[i].physical_peer=locator;
        }
#endif
        REQUIRE(ucn_i_native_capability_init(&successor_cap[i],&successor_config[i],clock_now)==UCN_OK);
#ifndef UCN_NATIVE_SMALL_MTU_TEST
        if(recover_reopened) {
            ucn_i_native_capability_config_t *changed=&hot_banks[1].configs[i];
            ucn_i_native_capability_t *bad=&hot_banks[1].capabilities[i];
            *changed=successor_config[i];
            ++changed->local_record.capability_generation;
            REQUIRE(ucn_i_native_capability_init(bad,changed,clock_now)==UCN_OK);
            REQUIRE(ucn_i_native_dynamic_stage(&dynamic[i],0U,bad,clock_now)==UCN_ERR_ARGUMENT);
        }
#endif
        REQUIRE(ucn_i_native_dynamic_stage(&dynamic[i],0U,&successor_cap[i],clock_now)==UCN_OK);
        REQUIRE(backend[i].endpoint_generation[0]==scope_generation && backend[i].endpoint_fenced[0]);
        REQUIRE(ucn_i_native_dynamic_commit(&dynamic[i],0U,clock_now)!=UCN_OK);
    }
    for(i=0U;i<10000U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
        if(successor_cap[0].selected_ready && successor_cap[1].selected_ready && !successor_cap[0].tx_live && !successor_cap[1].tx_live) break;
    }
    REQUIRE(i<10000U);
    return 0;
}
#ifndef UCN_NATIVE_SMALL_MTU_TEST
static int resume_after_reopen(void)
{
    static const uint8_t payload[4]={0x55,2,3,4};
    static const uint8_t second[UCN_TEST_SECOND_SERVICE_BYTES]={0x55,2,3,4};
    native_join_fixture_t *fixtures[2]={&device,&authority};
    ucn_i_security_handle_t old[2]; ucn_i_security_session_view_t view;
    ucn_link_handle_t handle[2]; ucn_link_event_meta_t reopen={0}; ucn_rx_meta_t rx={0};
    ucn_i_adapter_tx_view_t token_view; ucn_tx_meta_t completion={0};
    uint64_t authority_deadline=device.authority.local_deadline_us;
    uint16_t delivered; unsigned i,j;
    reopen.struct_size=sizeof(reopen); reopen.api_version=UCN_API_VERSION;
    rx.struct_size=sizeof(rx); rx.api_version=UCN_API_VERSION;
    rx.timestamp_us=clock_now; rx.sender_discriminator=77U;
    completion.struct_size=sizeof(completion); completion.api_version=UCN_API_VERSION;
    device.cancel_result=UCN_ERR_IN_DOUBT;
    hold_old_business=true;
    REQUIRE(ucn_publish(application[0],publisher[0],payload,sizeof(payload))==UCN_OK);
    for(j=0U;j<24U && hold_old_business;++j)
        REQUIRE(ucn_native_step(application[0],++clock_now,4U)==UCN_OK);
    REQUIRE(!hold_old_business && old_business_bytes==49U);
    REQUIRE(ucn_i_adapter_tx_view(&device.adapter,&old_business_token,&token_view)==UCN_OK &&
        token_view.state==UCN_I_ADAPTER_TX_SUBMITTED);
    for(i=0U;i<2U;++i) {
        old[i]=backend[i].neighbors[0].session;
        REQUIRE(ucn_i_adapter_link_handle(&fixtures[i]->adapter,0U,&handle[i])==UCN_OK);
        REQUIRE(ucn_i_native_routed_fence_session(&backend[i],application[i],&fixtures[i]->security,old[i],clock_now)==UCN_OK);
    }
    REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK && delivered==0U);
    for(j=0U;j<24U;++j) {
        ++clock_now;
        for(i=0U;i<2U;++i) REQUIRE(ucn_native_step(application[i],clock_now,4U)==UCN_OK);
    }
    for(i=0U;i<2U;++i) {
        reopen.new_link_instance=reopened_generations[i];
        REQUIRE(ucn_i_adapter_link_event(&fixtures[i]->adapter,handle[i],UCN_DRIVER_LINK_DOWN,NULL)==UCN_OK);
        REQUIRE(ucn_i_adapter_link_event(&fixtures[i]->adapter,handle[i],UCN_DRIVER_LINK_REOPENED,&reopen)==UCN_OK);
        REQUIRE(ucn_i_adapter_rx_publish(&fixtures[i]->adapter,handle[i],payload,sizeof(payload),&rx)==UCN_ERR_STATE);
        REQUIRE(ucn_i_native_join_bindings_current(&fixtures[i]->join,clock_now,&renewed[i])==UCN_ERR_STATE);
        REQUIRE(backend[i].neighbors[0].facts.link_generation!=reopened_generations[i]);
    }
    /* The physical reopen cannot manufacture a terminal for the old TX. */
    REQUIRE(ucn_i_adapter_tx_view(&device.adapter,&old_business_token,&token_view)==UCN_OK &&
        token_view.state==UCN_I_ADAPTER_TX_IN_DOUBT);
    hot=&hot_banks[0];
    native_reauth_fixture_configure(&renewal_product[0],&device,&renewal[0],true,0x1234U,101U);
    renewal_product[0].config.link_generation=reopened_generations[0];
    REQUIRE(ucn_i_native_reauth_init(&renewal[0],&renewal_product[0].config,clock_now)==UCN_ERR_STATE);
    completion.timestamp_us=clock_now;
    REQUIRE(ucn_i_adapter_tx_complete(&device.adapter,old_business_token,UCN_OK,&completion)==UCN_OK);
    REQUIRE(ucn_i_native_reauth_init(&renewal[0],&renewal_product[0].config,clock_now)==UCN_ERR_STATE);
    for(j=0U;j<24U;++j) REQUIRE(ucn_native_step(application[0],++clock_now,4U)==UCN_OK);
    REQUIRE(ucn_i_adapter_tx_view(&device.adapter,&old_business_token,&token_view)==UCN_ERR_NOT_FOUND);
    REQUIRE(ucn_i_adapter_tx_complete(&device.adapter,old_business_token,UCN_OK,&completion)==UCN_ERR_STATE);
    renewal_product[0].config.link_generation=0U;
    REQUIRE(ucn_i_native_reauth_init(&renewal[0],&renewal_product[0].config,clock_now)==UCN_ERR_STATE);
    renewal_product[0].config.link_generation=reopened_generations[0]+1U;
    REQUIRE(ucn_i_native_reauth_init(&renewal[0],&renewal_product[0].config,clock_now)==UCN_ERR_STATE);
    renewal_product[0].config.link_generation=reopened_generations[0];
    device.authority.local_deadline_us=clock_now;
    REQUIRE(ucn_i_native_reauth_init(&renewal[0],&renewal_product[0].config,clock_now)==UCN_ERR_TIMEOUT);
    device.authority.local_deadline_us=authority_deadline;
    native_reauth_fixture_configure(&hot_banks[1].products[0],&device,&hot_banks[1].roots[0],true,0x7531U,181U);
    hot_banks[1].products[0].config.link_generation=reopened_generations[0];
    hot_banks[1].products[0].config.policy_generation=2U;
    REQUIRE(ucn_i_native_reauth_init(&hot_banks[1].roots[0],&hot_banks[1].products[0].config,clock_now)==UCN_OK);
    REQUIRE(ucn_i_native_dynamic_attach_reauth(&dynamic[0],0U,&hot_banks[1].roots[0],clock_now)==UCN_ERR_STATE);
    REQUIRE(exchange_successor(0U)==0);
    for(i=0U;i<2U;++i) {
        REQUIRE(renewed[i].candidate.link_generation==reopened_generations[i]);
        REQUIRE(backend[i].neighbors[0].facts.link_generation!=reopened_generations[i]);
        for(j=0U;j<2U;++j) REQUIRE(backend[i].endpoint_fenced[j] && backend[i].endpoint_generation[j]==1U);
        REQUIRE(ucn_i_native_dynamic_commit(&dynamic[i],0U,clock_now)==UCN_OK);
        REQUIRE(backend[i].neighbors[0].facts.link_generation==reopened_generations[i]);
        for(j=0U;j<2U;++j) REQUIRE(!backend[i].endpoint_fenced[j] && backend[i].endpoint_generation[j]==2U);
        REQUIRE(ucn_i_security_session_get(&fixtures[i]->security,old[i],&view)==UCN_OK && view.phase==UCN_I_SECURITY_SESSION_FENCED);
    }
    /* A captured authentic old frame delivered for the first time through
     * the new handle must not cross either application's old scope. */
    REQUIRE(ucn_i_adapter_link_handle(&authority.adapter,0U,&handle[1])==UCN_OK);
    rx.timestamp_us=clock_now;
    REQUIRE(ucn_i_adapter_rx_publish(&authority.adapter,handle[1],old_business,old_business_bytes,&rx)==UCN_OK);
    for(j=0U;j<12U;++j) {
        REQUIRE(ucn_native_step(application[1],++clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK && delivered==0U);
    }
    REQUIRE(callbacks[1]==1U && callbacks_second[1]==0U);
    REQUIRE(ucn_publish(application[0],publisher[0],payload,sizeof(payload))==UCN_OK);
    REQUIRE(ucn_publish(application[0],publisher_second[0],second,sizeof(second))==UCN_OK);
    for(j=0U;j<30U;++j) {
        ++clock_now;
        for(i=0U;i<2U;++i) REQUIRE(ucn_native_step(application[i],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK);
    }
    REQUIRE(callbacks[1]==2U && callbacks_second[1]==1U);
    return 0;
}
static int resume_after_expiry(void)
{
    const uint8_t payload[4]={0x55,2,3,4};
    const uint8_t second[UCN_TEST_SECOND_SERVICE_BYTES]={0x55,2,3,4};
    const unsigned first_before=callbacks[1], second_before=callbacks_second[1], packets_before=business_packets;
    const ucn_i_security_handle_t adopted_old=backend[0].neighbors[0].session;
    const ucn_i_security_handle_t lagging_old=backend[1].neighbors[0].session;
    ucn_i_security_handle_t stale, adopted; ucn_i_capability_ref_t stale_ref;
    ucn_i_security_session_view_t view; ucn_i_cached_capability_t cached;
    ucn_i_adapter_tx_view_t physical; ucn_tx_meta_t completion={0}; uint64_t deadline;
    uint16_t delivered; unsigned i;
    REQUIRE(ucn_i_native_routed_fence_session(&backend[0],application[0],&device.security,adopted_old,clock_now)==UCN_OK);
    REQUIRE(ucn_i_native_routed_fence_session(&backend[1],application[1],&authority.security,lagging_old,clock_now)==UCN_OK);
    REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK && delivered==0U);
    for(i=0U;i<12U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
    }
    REQUIRE(exchange_successor(0U)==0);
    adopted=renewed[0].session; stale=renewed[1].session;
    stale_ref=successor_cap[1].reference; deadline=successor_config[1].deadline_us;
    if(expire_discovery_lease) {
        REQUIRE(ucn_i_capability_get(successor_cap[1].config.capability_owner,&stale_ref,clock_now,&cached)==UCN_OK);
        REQUIRE(cached.discovery_deadline_us<deadline && cached.discovery_deadline_us<cached.capability_deadline_us &&
            cached.discovery_deadline_us<renewed[1].candidate.expires_at_us);
        deadline=cached.discovery_deadline_us;
    }
    REQUIRE(ucn_i_native_dynamic_commit(&dynamic[0],0U,clock_now)==UCN_OK);
    REQUIRE(ucn_i_native_dynamic_commit(&dynamic[1],0U,clock_now)==UCN_ERR_ACCESS);
    REQUIRE(ucn_i_native_dynamic_expire_pending(&dynamic[1],0U,deadline-1U)==UCN_ERR_STATE);
    REQUIRE(!successor_cap[1].stopped && !renewal[1].stopped);
    /* Retry the authority's actual authenticated ACCEPT, but do not report
     * driver completion yet. No test writes a production holder flag. */
    hold_accept=true;
    for(i=0U;i<400U && !accepted_token_live;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
    }
    REQUIRE(accepted_token_live && renewal[1].tx_live);
    clock_now=deadline;
    REQUIRE(ucn_i_native_dynamic_expire_pending(&dynamic[1],1U,clock_now)==UCN_ERR_STATE);
    REQUIRE(ucn_i_native_dynamic_expire_pending(&dynamic[0],0U,clock_now)==UCN_ERR_STATE);
    REQUIRE(ucn_i_native_dynamic_expire_pending(&dynamic[1],0U,clock_now)==UCN_ERR_STATE);
    REQUIRE(successor_cap[1].stopped && renewal[1].stopped && renewal[1].tx_live);
    REQUIRE(ucn_i_adapter_tx_view(&authority.adapter,&accepted_token,&physical)==UCN_OK &&
        physical.state==UCN_I_ADAPTER_TX_SUBMITTED);
    REQUIRE(ucn_i_security_session_get(&authority.security,stale,&view)==UCN_OK && view.phase==UCN_I_SECURITY_SESSION_FENCED);
    REQUIRE(ucn_i_capability_get(successor_cap[1].config.capability_owner,&stale_ref,clock_now,&cached)==UCN_ERR_STATE);
    REQUIRE(ucn_i_native_dynamic_commit(&dynamic[1],0U,clock_now)==UCN_ERR_STATE);
    REQUIRE(dynamic[1].pending[0]==&successor_cap[1] && dynamic[1].reauth[0]==&renewal[1]);
    completion.struct_size=sizeof(completion); completion.api_version=UCN_API_VERSION; completion.timestamp_us=clock_now;
    REQUIRE(ucn_i_adapter_tx_complete(&authority.adapter,accepted_token,UCN_OK,&completion)==UCN_OK);
    REQUIRE(ucn_i_native_dynamic_expire_pending(&dynamic[1],0U,clock_now)==UCN_ERR_STATE); /* Not retired yet. */
    for(i=0U;i<24U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
    }
    REQUIRE(ucn_i_native_dynamic_expire_pending(&dynamic[1],0U,clock_now)==UCN_OK);
    REQUIRE(ucn_i_adapter_tx_view(&authority.adapter,&accepted_token,&physical)==UCN_ERR_NOT_FOUND);
    REQUIRE(ucn_i_security_session_get(&authority.security,stale,&view)!=UCN_OK);
    REQUIRE(ucn_i_security_session_get(&authority.security,lagging_old,&view)==UCN_OK && view.phase==UCN_I_SECURITY_SESSION_FENCED);
    REQUIRE(!dynamic[1].pending[0] && !dynamic[1].reauth[0] && !dynamic[1].acl_blocked_service[0]);
    REQUIRE(backend[1].neighbor_fenced[0] && backend[1].endpoint_fenced[0] && backend[1].endpoint_fenced[1]);
    REQUIRE(backend[1].endpoint_generation[0]==1U && backend[1].endpoint_generation[1]==1U);
    REQUIRE(ucn_i_native_dynamic_detach_reauth(&dynamic[0],0U,clock_now)==UCN_OK);
    REQUIRE(ucn_i_security_retire_fenced(&device.security,adopted_old)==UCN_OK);
    REQUIRE(ucn_i_native_routed_fence_session(&backend[0],application[0],&device.security,adopted,clock_now)==UCN_OK);
    for(i=0U;i<24U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
    }
    REQUIRE(exchange_successor(1U)==0); /* Actual exchange and durable candidate: 3, never 2 again. */
    REQUIRE(ucn_publish(application[0],publisher[0],payload,sizeof(payload))==UCN_OK);
    REQUIRE(ucn_publish(application[0],publisher_second[0],second,sizeof(second))==UCN_OK);
    for(i=0U;i<2U;++i) {
        REQUIRE(ucn_i_native_dynamic_commit(&dynamic[i],0U,clock_now)==UCN_OK);
        REQUIRE(backend[i].endpoint_generation[0]==3U-i && backend[i].endpoint_generation[1]==3U-i);
        REQUIRE(!backend[i].neighbor_fenced[0] && !backend[i].endpoint_fenced[0] && !backend[i].endpoint_fenced[1]);
    }
    for(i=0U;i<24U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK);
    }
    REQUIRE(business_packets==packets_before && callbacks[1]==first_before && callbacks_second[1]==second_before);
    REQUIRE(ucn_publish(application[0],publisher[0],payload,sizeof(payload))==UCN_OK);
    for(i=0U;i<24U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK);
    }
    REQUIRE(business_packets==packets_before+1U && callbacks[1]==first_before+1U && callbacks_second[1]==second_before);
    REQUIRE(business_bytes==49U);
    REQUIRE(ucn_publish(application[0],publisher_second[0],second,sizeof(second))==UCN_OK);
    for(i=0U;i<24U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK);
    }
    REQUIRE(business_packets==packets_before+2U && callbacks[1]==first_before+1U && callbacks_second[1]==second_before+1U);
    REQUIRE(business_bytes==78U);
    REQUIRE(ucn_i_native_dynamic_detach_reauth(&dynamic[0],0U,clock_now)==UCN_OK);
    REQUIRE(ucn_i_native_dynamic_detach_reauth(&dynamic[1],0U,clock_now)==UCN_OK);
    REQUIRE(ucn_i_security_retire_fenced(&device.security,adopted)==UCN_OK);
    REQUIRE(ucn_i_security_retire_fenced(&authority.security,lagging_old)==UCN_OK);
    return 0;
}
#endif
static int hot_cycle(unsigned cycle)
{
    const uint8_t payload[4]={0x55,2,3,4}; uint16_t delivered; unsigned i;
    const uint8_t second_payload[UCN_TEST_SECOND_SERVICE_BYTES]={0x55,2,3,4};
    unsigned before_handoff;
    ucn_i_security_handle_t old_session[2]; ucn_i_security_session_view_t retired_view;
    old_session[0]=backend[0].neighbors[0].session; old_session[1]=backend[1].neighbors[0].session;
    /* Actual authenticated RREQ/RREP via the sole RX actor creates the old
     * reverse history; a direct-only test could not detect MTU-key mismatch. */
    REQUIRE(ucn_i_native_route_control_discover(&backend[1],backend[0].local.address,49U,clock_now+10000U)==UCN_ERR_NO_SPACE);
    for(i=0U;i<400U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
    }
    { uint16_t discoveries,reverse,routes,statics;
      REQUIRE(ucn_i_route_counts(&route_owner[0],&discoveries,&reverse,&routes,&statics)==UCN_OK);
      REQUIRE(reverse>0U && route_packets>=2U);
    }
    REQUIRE(ucn_i_native_routed_fence_session(&backend[0],application[0],&device.security,backend[0].neighbors[0].session,clock_now)==UCN_OK);
    REQUIRE(ucn_i_native_routed_fence_session(&backend[1],application[1],&authority.security,backend[1].neighbors[0].session,clock_now)==UCN_OK);
    REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK && delivered==0U);
    for(i=0U;i<12U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
    }
    REQUIRE(exchange_successor(cycle)==0);
    if(cycle==2U) {
        uint16_t discoveries,reverse,routes,statics;
        ucn_i_capability_ref_t prior=dynamic[0].predecessor[0];
#ifdef UCN_NATIVE_SMALL_MTU_TEST
        if(reject_route_mtu) {
            REQUIRE(successor_cap[0].profile.max_message_class==UCN_I_MESSAGE_T512 &&
                successor_cap[0].cached.record.link.processing_frame_mtu==128U &&
                successor_cap[1].cached.record.link.processing_frame_mtu==126U);
        }
        /* The authority retains both directions in its real successor policy. */
        REQUIRE(ucn_i_native_dynamic_commit(&dynamic[1],0U,clock_now)==UCN_ERR_NO_SPACE);
        REQUIRE(backend[1].endpoint_fenced[0] && backend[1].endpoint_fenced[1] &&
            backend[1].endpoint_generation[0]==3U && backend[1].endpoint_generation[1]==3U);
        REQUIRE(ucn_i_native_dynamic_commit(&dynamic[0],0U,clock_now)==UCN_ERR_NO_SPACE);
#else
        REQUIRE(ucn_i_native_dynamic_commit(&dynamic[1],0U,clock_now)==UCN_OK);
        REQUIRE(backend[1].endpoint_generation[0]==4U && !backend[1].endpoint_fenced[0] &&
            backend[1].endpoint_generation[1]==4U && !backend[1].endpoint_fenced[1]);
        REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,repaired_rules,
            (uint16_t)(repaired_prefix_count+1U),clock_now)==UCN_ERR_STATE);
        REQUIRE(ucn_i_native_dynamic_commit(&dynamic[0],0U,clock_now)==UCN_ERR_ACCESS);
#endif
        REQUIRE(dynamic[0].current[0]==&hot_banks[1].capabilities[0] &&
            dynamic[0].pending[0]==&successor_cap[0] && !renewal[0].handed_off &&
            !memcmp(&prior,&dynamic[0].predecessor[0],sizeof(prior)));
        REQUIRE(backend[0].neighbor_fenced[0] &&
            !memcmp(&backend[0].neighbors[0].session,&old_session[0],sizeof(old_session[0])));
        for(i=0U;i<2U;++i) {
            REQUIRE(backend[0].endpoint_fenced[i] && backend[0].endpoint_generation[i]==3U &&
                !memcmp(&backend[0].endpoints[i].session,&old_session[0],sizeof(old_session[0])));
        }
        REQUIRE(ucn_i_route_counts(&route_owner[0],&discoveries,&reverse,&routes,&statics)==UCN_OK && reverse>0U);
#ifdef UCN_NATIVE_SMALL_MTU_TEST
        return 0;
#else
        {
            ucn_i_security_acl_rule_t wrong[UCN_I_SECURITY_SESSION_ACL_MAX];
            const uint16_t count=(uint16_t)(repaired_prefix_count+1U);
            REQUIRE(ucn_i_security_session_get(&device.security,old_session[0],&retired_view)==UCN_OK &&
                retired_view.phase==UCN_I_SECURITY_SESSION_FENCED);
            if(reject_expired_repair) {
                const uint64_t deadline=successor_config[0].deadline_us;
                REQUIRE(deadline<backend[0].expires_at);
                REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,repaired_rules,count,deadline)==UCN_ERR_TIMEOUT);
                REQUIRE(ucn_i_native_dynamic_commit(&dynamic[0],0U,deadline)==UCN_ERR_TIMEOUT);
                REQUIRE(backend[0].neighbor_fenced[0] && backend[0].endpoint_fenced[0] && backend[0].endpoint_fenced[1]);
                REQUIRE(backend[0].endpoint_generation[0]==3U && backend[0].endpoint_generation[1]==3U &&
                    dynamic[0].pending[0]==&successor_cap[0] && !renewal[0].handed_off);
                REQUIRE(ucn_i_route_counts(&route_owner[0],&discoveries,&reverse,&routes,&statics)==UCN_OK && reverse>0U);
                return 0;
            }
            REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,repaired_rules,count,clock_now-1U)==UCN_ERR_STATE);
            memcpy(wrong,repaired_rules,count*sizeof(*wrong));
            wrong[0].direction=UCN_I_SECURITY_ACCESS_OUTBOUND; /* Can't change an existing control rule. */
            REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,wrong,count,clock_now)==UCN_ERR_ARGUMENT);
            wrong[0]=repaired_rules[0];
            wrong[repaired_prefix_count].service_id=1U; /* Even an enrolled Service cannot widen this repair. */
            REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,wrong,count,clock_now)==UCN_ERR_ARGUMENT);
            wrong[repaired_prefix_count]=repaired_rules[repaired_prefix_count];
            wrong[repaired_prefix_count].protocol_opcode=0x101U;
            REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,wrong,count,clock_now)==UCN_ERR_ARGUMENT);
            wrong[repaired_prefix_count]=repaired_rules[repaired_prefix_count];
            wrong[repaired_prefix_count].context_fingerprint[0]^=0x80U;
            REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,wrong,count,clock_now)==UCN_ERR_ARGUMENT);
            for(i=0U;i<repaired_prefix_count && repaired_rules[i].service_id!=2U;++i) {}
            REQUIRE(i<repaired_prefix_count);
            wrong[repaired_prefix_count]=repaired_rules[i];
            REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,wrong,count,clock_now)==UCN_ERR_ARGUMENT);
            REQUIRE(ucn_i_native_dynamic_commit(&dynamic[0],0U,clock_now)==UCN_ERR_ACCESS);
            REQUIRE(ucn_publish(application[0],publisher[0],payload,sizeof(payload))==UCN_OK);
            REQUIRE(ucn_publish(application[0],publisher_second[0],second_payload,sizeof(second_payload))==UCN_OK);
            REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,repaired_rules,count,clock_now)==UCN_OK);
            REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,repaired_rules,count,clock_now)==UCN_ERR_STATE);
            REQUIRE(memcmp(fresh_rules[0],repaired_rules,repaired_prefix_count*sizeof(*repaired_rules))==0);
            REQUIRE(repair_alias_denied(renewed[0].session,clock_now)==0);
            REQUIRE(backend[0].neighbor_fenced[0] && backend[0].endpoint_fenced[0] && backend[0].endpoint_fenced[1]);
            REQUIRE(backend[0].endpoint_generation[0]==3U && backend[0].endpoint_generation[1]==3U &&
                dynamic[0].pending[0]==&successor_cap[0] && !renewal[0].handed_off);
            REQUIRE(ucn_i_route_counts(&route_owner[0],&discoveries,&reverse,&routes,&statics)==UCN_OK && reverse>0U);
            REQUIRE(ucn_i_security_session_get(&device.security,old_session[0],&retired_view)==UCN_OK &&
                retired_view.phase==UCN_I_SECURITY_SESSION_FENCED);
            REQUIRE(ucn_i_security_session_get(&device.security,renewed[0].session,&retired_view)==UCN_OK &&
                retired_view.phase==UCN_I_SECURITY_SESSION_ACTIVE &&
                retired_view.expires_at_us==renewed[0].candidate.expires_at_us);
        }
#endif
    }
    before_handoff=business_packets;
    if(cycle!=2U) {
        REQUIRE(ucn_publish(application[0],publisher[0],payload,sizeof(payload))==UCN_OK);
        REQUIRE(ucn_publish(application[0],publisher_second[0],second_payload,sizeof(second_payload))==UCN_OK);
    }
    for(i=0U;i<2U;++i) {
        if(cycle!=2U || i==0U) REQUIRE(ucn_i_native_dynamic_commit(&dynamic[i],0U,clock_now)==UCN_OK);
        REQUIRE(backend[i].endpoint_generation[0]==2U+cycle && !backend[i].endpoint_fenced[0]);
        REQUIRE(backend[i].endpoint_generation[1]==2U+cycle && !backend[i].endpoint_fenced[1]);
    }
#ifndef UCN_NATIVE_SMALL_MTU_TEST
    if(cycle==2U) REQUIRE(repair_alias_denied(renewed[0].session,clock_now)==0);
#endif
    { uint16_t discoveries,reverse,routes,statics;
      REQUIRE(ucn_i_route_counts(&route_owner[0],&discoveries,&reverse,&routes,&statics)==UCN_OK);
      REQUIRE(reverse==0U);
    }
    for(i=0U;i<24U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK);
    }
    REQUIRE(business_packets==before_handoff && callbacks[1]==1U+cycle && callbacks_second[1]==cycle);
    REQUIRE(ucn_publish(application[0],publisher[0],payload,sizeof(payload))==UCN_OK);
    for(i=0U;i<16U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK);
    }
    if(callbacks[1]!=2U+cycle) fprintf(stderr,"hot delivery=%u bytes=%lu tx=%u/%u rx=%u gen=%lu/%lu cap=%u/%u\n",
        callbacks[1],(unsigned long)business_bytes,backend[0].tx_pending,backend[0].tx_prepared,backend[1].rx_ready,
        (unsigned long)backend[0].endpoint_generation[0],(unsigned long)backend[1].endpoint_generation[0],
        successor_cap[0].selected_ready,successor_cap[1].selected_ready);
    REQUIRE(callbacks[1]==2U+cycle && business_bytes==49U);
    REQUIRE(ucn_publish(application[0],publisher_second[0],second_payload,sizeof(second_payload))==UCN_OK);
    for(i=0U;i<16U;++i) {
        ++clock_now;
        REQUIRE(ucn_native_step(application[0],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_step(application[1],clock_now,4U)==UCN_OK);
        REQUIRE(ucn_native_dispatch(application[1],clock_now,4U,&delivered)==UCN_OK);
    }
    REQUIRE(callbacks_second[1]==1U+cycle);
    REQUIRE(ucn_i_native_dynamic_detach_reauth(&dynamic[0],0U,clock_now)==UCN_OK);
    REQUIRE(ucn_i_native_dynamic_detach_reauth(&dynamic[1],0U,clock_now)==UCN_OK);
    if(cycle!=2U) REQUIRE(backend[0].port.local_view(&backend[0],(ucn_node_view_t *)fresh_rules[0])==UCN_ERR_ARGUMENT);
#ifndef UCN_NATIVE_SMALL_MTU_TEST
    if(cycle==2U) {
        REQUIRE(ucn_i_native_dynamic_repair_acl(&dynamic[0],0U,repaired_rules,
            (uint16_t)(repaired_prefix_count+1U),clock_now)==UCN_ERR_STATE);
        REQUIRE(backend[0].port.local_view(&backend[0],&repaired_policy.node_view)==UCN_ERR_ARGUMENT);
    }
#endif
    /* Product Coordinator explicitly releases the proven-drained old slots;
     * the new ACTIVE Session never inherits those slots' policy pointers. */
    REQUIRE(ucn_i_security_retire_fenced(&device.security,old_session[0])==UCN_OK);
    REQUIRE(ucn_i_security_retire_fenced(&authority.security,old_session[1])==UCN_OK);
    REQUIRE(ucn_i_security_session_get(&device.security,old_session[0],&retired_view)!=UCN_OK);
    return 0;
}
#endif
int main(int argc,char **argv)
{
#if UCN_PERSIST_DOMAIN_COUNT >= 3U
#ifdef UCN_NATIVE_SMALL_MTU_TEST
    if(argc==2 && !strcmp(argv[1],"--route-mtu")) reject_route_mtu=true;
#else
    if(argc==2 && !strcmp(argv[1],"--repair-expired")) reject_expired_repair=true;
    else if(argc==2 && !strcmp(argv[1],"--recover-expired")) recover_expired=true;
    else if(argc==2 && !strcmp(argv[1],"--recover-expired-cache")) recover_expired=expire_discovery_lease=true;
    else if(argc==2 && !strcmp(argv[1],"--recover-reopened")) recover_reopened=true;
#endif
    else if(argc!=1) return 1;
    if (dynamic_roundtrip()) return 1;
#ifndef UCN_NATIVE_SMALL_MTU_TEST
    if(recover_expired) return resume_after_expiry();
    if(recover_reopened) return resume_after_reopen();
#endif
    if(hot_cycle(0U) || hot_cycle(1U) || hot_cycle(2U)) return 1;
    REQUIRE(ucn_native_stop(application[0])==UCN_OK);
    REQUIRE(ucn_i_native_dynamic_stage(&dynamic[0],0U,&cap,clock_now)==UCN_ERR_STATE);
    REQUIRE(ucn_i_native_dynamic_commit(&dynamic[0],0U,clock_now)==UCN_ERR_STATE);
    REQUIRE(ucn_i_native_dynamic_attach_reauth(&dynamic[0],0U,&renewal[0],clock_now)==UCN_ERR_STATE);
#ifdef UCN_NATIVE_SMALL_MTU_TEST
    REQUIRE(backend[0].endpoint_generation[0]==3U && backend[0].endpoint_fenced[0]);
#else
    REQUIRE(backend[0].endpoint_generation[0]==(reject_expired_repair?3U:4U) &&
        (bool)backend[0].endpoint_fenced[0]==reject_expired_repair);
#endif
#else
    puts("Dynamic first JOIN requires three Foundation domains: default Nano unsupported");
#endif
    return 0;
}
