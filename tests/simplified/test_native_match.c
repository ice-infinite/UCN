#include <string.h>
#include <stdio.h>
#include "internal/ucn_native_match.h"
#include "internal/ucn_native_routed_reauth.h"
#define UCN_ROUTED_FIXTURE_ONLY
#include "test_native_routed.c"
#undef CHECK
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"M6 check failed line %d: %s\n",__LINE__,#x); return 1; } } while(0)
#include "native_match_mesh.h"

static int routed_signed_control_hop_only(void)
{
    static const uint8_t request[] = {
        0x61,0x85,0x02,0x01,0x03,0x12,0x39,0,0,0,1,
        0,0x17,1,0,2,3,0,161,0,128,64,0,0,0,0,0,0,0,0,1,
        1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33
    };
    static ucn_i_security_packet_workspace_t work_storage;
    static session_fixture_t sender, receiver;
    static uint8_t frame[sizeof(request)+16U];
    ucn_i_security_acl_rule_t send_rule, receive_rule;
    ucn_i_security_binding_t ia, relay;
    ucn_i_security_candidate_t candidate;
    ucn_i_security_hop_replay_handle_t replay;
    size_t n=99;
    binding_set(&ia,1U,101U,0x10U); binding_set(&relay,2U,102U,0x30U);
    make_h1_candidate(&candidate,&ia,&relay,1,1,31,32,0x90);
    fixture_pair(&sender,&receiver,&candidate,2);
    send_rule=sender.owner.acl_rules[1]; send_rule.service_id=0x1239; send_rule.protocol_opcode=0x17;
    receive_rule=receiver.owner.acl_rules[1]; receive_rule.service_id=0x1239; receive_rule.protocol_opcode=0x17;
    sender.owner.acl_rules=&send_rule; sender.owner.acl_rule_count=1;
    receiver.owner.acl_rules=&receive_rule; receiver.owner.acl_rule_count=1;
    CHECK(ucn_i_security_c1_hop_wrap(&sender.owner,sender.handle,&sender.facts,
        request,sizeof(request),&work_storage,frame,sizeof(frame),&n)==UCN_ERR_MALFORMED && n==99);
    CHECK(ucn_i_security_c1_origin_control_wrap(&sender.owner,sender.handle,&sender.facts,0x1238,
        request,sizeof(request),&work_storage,frame,sizeof(frame),&n)!=UCN_OK && n==99);
    send_rule.protocol_opcode=0;
    CHECK(ucn_i_security_c1_origin_control_wrap(&sender.owner,sender.handle,&sender.facts,0x1239,
        request,sizeof(request),&work_storage,frame,sizeof(frame),&n)!=UCN_OK && n==99);
    send_rule.protocol_opcode=0x17;
    CHECK(ucn_i_security_c1_origin_control_wrap(&sender.owner,sender.handle,&sender.facts,0x1239,
        request,sizeof(request),&work_storage,frame,sizeof(frame),&n)==UCN_OK && n==sizeof(frame));
    CHECK(!memcmp(frame,request,sizeof(request)) && frame[sizeof(request)+3U]==1U);
    frame[1]=0x89; /* wrong role for Hello, does not reach H1 verification */
    CHECK(ucn_i_security_c1_origin_control_open(&receiver.owner,receiver.handle,&receiver.facts,0x1239,
        frame,n,&work_storage,&replay)==UCN_ERR_MALFORMED);
    frame[1]=0x80; /* no generic O0 Data admission */
    CHECK(ucn_i_security_c1_origin_control_open(&receiver.owner,receiver.handle,&receiver.facts,0x1239,
        frame,n,&work_storage,&replay)==UCN_ERR_MALFORMED);
    frame[1]=0x85; frame[sizeof(request)-1U]^=1U;
    CHECK(ucn_i_security_c1_origin_control_open(&receiver.owner,receiver.handle,&receiver.facts,0x1239,
        frame,n,&work_storage,&replay)!=UCN_OK);
    frame[sizeof(request)-1U]^=1U;
    CHECK(ucn_i_security_c1_origin_control_open(&receiver.owner,receiver.handle,&receiver.facts,0x1239,
        frame,n,&work_storage,&replay)==UCN_OK);
    CHECK(ucn_i_security_hop_replay_commit(&receiver.owner,&replay,&receiver.facts)==UCN_OK);
    CHECK(ucn_i_security_c1_origin_control_open(&receiver.owner,receiver.handle,&receiver.facts,0x1239,
        frame,n,&work_storage,&replay)==UCN_ERR_REPLAY);
    return 0;
}

static int routed_match_without_direct_session(void)
{
    (void)routed_roundtrip; (void)independent_hop;
    ucn_i_security_candidate_t sc;
    ucn_i_security_binding_t a,b,c;
    static ucn_i_security_acl_rule_t acl[4];
    static ucn_i_native_match_t match;
    ucn_i_native_routed_config_t cfg={0};
    ucn_i_native_match_config_t relation={0};
    binding_set(&a,1,101,0x10); binding_set(&b,2,102,0x30); binding_set(&c,3,103,0x50);
    make_h1_candidate(&sc,&a,&c,1,1,21,22,0x80); fixture_pair(&ac,&ca,&sc,0);
    make_h1_candidate(&sc,&a,&b,2,1,31,32,0x90); fixture_pair(&ab,&ba,&sc,2);
    ab.owner.provider_gate=ac.owner.provider_gate;
    for(unsigned i=0;i<4;i++) {
        acl[i]=ac.acl; acl[i].service_id=i<2?0x1201:0x1202;
        acl[i].direction=(uint8_t)(i%2+1U);
    }
    ac.owner.acl_rules=acl; ac.owner.acl_rule_count=4;
    endpoint(0,0,&ac); endpoint(0,1,&ac); eps[0][1].service=0x1202;
    neighbor(0,0,&ab); setup_node(0,&a);
    cfg.adapter=&adapters[0]; cfg.routes=&routes[0]; cfg.gate=ac.owner.provider_gate;
    cfg.local=(ucn_native_source_t){.address=1,.binding_generation=101,.principal_digest=1};
    cfg.now_us=1500; cfg.expires_at_us=3000; cfg.relay_lifetime_us=200;
    cfg.endpoints=eps[0]; cfg.endpoint_count=2; cfg.neighbors=neighbors[0]; cfg.neighbor_count=1; cfg.hop_limit=4;
    CHECK(ucn_i_native_routed_init(&nodes[0],&cfg)==UCN_OK);
    relation.control_slot=1; relation.tx_enabled=1; relation.rx_enabled=1;
    relation.origin_payload_limit=64;
    relation.retry_us=10; relation.window_us=100; relation.max_attempts=2;
    relation.type.schema_id=1; relation.type.revision=1; relation.type.payload_bytes=4;
    CHECK(ucn_i_native_match_attach(&nodes[0],&match,&relation,1)==UCN_OK);
    ucn_i_security_binding_t pair[2]={a,c};
    CHECK(ucn_i_routed_reauth_carrier_enable(&nodes[0],0x1239U,pair,false,false)==UCN_ERR_CONFIG);
    CHECK(ucn_i_routed_reauth_carrier_enable(&nodes[0],0x1239U,pair,true,true)==UCN_ERR_CONFIG);
    CHECK(ucn_i_routed_reauth_carrier_enable(&nodes[0],0x1202U,pair,true,false)==UCN_ERR_CONFIG);
    ++pair[0].binding_generation;
    CHECK(ucn_i_routed_reauth_carrier_enable(&nodes[0],0x1239U,pair,true,false)==UCN_ERR_SECURITY);
    pair[0]=a;
    CHECK(ucn_i_routed_reauth_carrier_enable(&nodes[0],0x1239U,pair,true,false)==UCN_OK);
    CHECK(ucn_i_routed_reauth_carrier_enable(&nodes[0],0x1238U,pair,true,false)==UCN_ERR_STATE);
    CHECK(nodes[0].port.start(&nodes[0],1500)==UCN_OK);
    CHECK(match.relations[0].generation==1 && !match.gates[0].generation);
    /* Neither a Route hint nor an active Origin alone authorizes data. */
    CHECK(!ucn_i_match_data_ok(&nodes[0],0,true,1500,4));
    return 0;
}

int main(int argc,char **argv)
{
    if(argc==2 && (!strcmp(argv[1],"mesh-reauth-init") || !strcmp(argv[1],"mesh-reauth-resp") ||
       !strcmp(argv[1],"mesh-reauth-init-cold-silent") ||
       !strcmp(argv[1],"mesh-reauth-resp-silent"))) {
        mesh_cold_enabled=!strcmp(argv[1],"mesh-reauth-init-cold-silent");
        mesh_silent_enabled=strstr(argv[1],"-silent")!=NULL;
        reauth_mode=!strncmp(argv[1],"mesh-reauth-resp",16U)?2:1;
        return mixed_mesh(false,1U,false,true);
    }
    if(argc==2 && !strncmp(argv[1],"mesh",4))
        return mixed_mesh(!strcmp(argv[1],"mesh-mismatch"),!strcmp(argv[1],"mesh-successor")?2U:1U,
            !strcmp(argv[1],"mesh-small-route"),!strcmp(argv[1],"mesh-hot"));
    static const uint8_t golden[56] = {
        1,1,0x12,0x34,1,2,3,4,0,1,0,4,0,0,0,7,0,0,0,0,0,0,0,1,
        0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31};
    uint8_t bytes[57], out[56]; ucn_i_match_body_t body={0},saved;
    ucn_i_match_relation_t r={0}; unsigned kind;
    for(kind=1;kind<=3;++kind) {
        memcpy(bytes,golden,56); bytes[1]=(uint8_t)kind;
        CHECK(ucn_i_match_decode(bytes,56,&body)); CHECK(body.kind==kind && body.service==0x1234 &&
            body.type.schema_id==0x01020304 && body.type.revision==1 && body.type.payload_bytes==4 &&
            body.generation==7 && body.transaction==1 && !memcmp(body.type.fingerprint,golden+24,32));
        CHECK(ucn_i_match_encode(&body,out,56) && !memcmp(bytes,out,56));
    }
    saved=body; CHECK(!ucn_i_match_decode(bytes,55,&body)); CHECK(!ucn_i_match_decode(bytes,57,&body));
    for(unsigned i=0;i<8;++i) {
        const unsigned at[]={0,1,2,4,8,10,12,16}, n[]={1,1,2,4,2,2,4,8};
        memcpy(bytes,golden,56); memset(bytes+at[i],0,n[i]);
        CHECK(!ucn_i_match_decode(bytes,56,&body) && !memcmp(&body,&saved,sizeof(body)));
    }
    memcpy(bytes,golden,56); bytes[2]=bytes[3]=255; CHECK(!ucn_i_match_decode(bytes,56,&body));
    memcpy(bytes,golden,56); bytes[11]=65; CHECK(!ucn_i_match_decode(bytes,56,&body));
    memcpy(bytes,golden,56); bytes[1]=4; CHECK(!ucn_i_match_decode(bytes,56,&body));
    memset(out,0xaa,sizeof(out)); saved.transaction=0; CHECK(!ucn_i_match_encode(&saved,out,sizeof(out)));
    for(unsigned i=0;i<56;++i) CHECK(out[i]==0xaa);
    CHECK(ucn_i_match_decode(golden,56,&body));
    saved=body;
    CHECK(!ucn_i_match_encode(&body,(uint8_t *)&body,56) && !memcmp(&saved,&body,sizeof(body)));
    CHECK(!ucn_i_match_decode((const uint8_t *)&body,56,&body) && !memcmp(&saved,&body,sizeof(body)));
    CHECK(ucn_i_match_frame_budget(2,&body.type)==101U);
    body.type.payload_bytes=64; CHECK(ucn_i_match_frame_budget(2,&body.type)==109U);
    body.type.payload_bytes=4;
    r.config.type=body.type; r.config.rx_enabled=r.config.tx_enabled=1; r.config.window_us=10;
    r.generation=7; r.until=100; r.tx.phase=UCN_I_MATCH_WAIT; r.tx.deadline=15; r.tx.transaction=1;
    body.kind=2; body.generation=6; ucn_i_match_accept(&r,&body,10); CHECK(r.tx.phase==UCN_I_MATCH_WAIT);
    body.generation=7; body.type.fingerprint[31]^=1; ucn_i_match_accept(&r,&body,10); CHECK(r.tx.phase==UCN_I_MATCH_WAIT);
    body.type.fingerprint[31]^=1; body.transaction=2; ucn_i_match_accept(&r,&body,10); CHECK(r.tx.phase==UCN_I_MATCH_WAIT);
    body.transaction=1; ucn_i_match_accept(&r,&body,15); CHECK(r.tx.phase!=UCN_I_MATCH_READY);
    body.kind=1; body.type.fingerprint[31]^=1; ucn_i_match_accept(&r,&body,15); CHECK(r.rx.phase==UCN_I_MATCH_CLOSED);
    body.type.fingerprint[31]^=1; ucn_i_match_accept(&r,&body,16); CHECK(r.rx.phase==UCN_I_MATCH_CLOSED);
    memset(&r.rx,0,sizeof(r.rx)); ucn_i_match_accept(&r,&body,20); CHECK(r.rx.phase==UCN_I_MATCH_READY && r.rx.deadline==30);
    r.reply=0; body.transaction=2; ucn_i_match_accept(&r,&body,21); CHECK(!r.reply && r.rx.deadline==30);
    body.transaction=1; body.type.fingerprint[31]^=1; ucn_i_match_accept(&r,&body,22); CHECK(!r.reply && r.rx.deadline==30);
    body.type.fingerprint[31]^=1; ucn_i_match_accept(&r,&body,23); CHECK(r.reply==2 && r.rx.deadline==30);
    /* Exercise the coordinator boundary AFTER authenticated RX. Until a real
     * Driver submission, even the exact current confirmation cannot arm TX. */
    static ucn_i_native_routed_t root;
    static ucn_i_native_match_t m;
    root.match=&m; root.endpoint_count=2; root.endpoints[0].service=0x1234; root.endpoints[1].service=2;
    root.endpoint_generation[0]=root.endpoint_generation[1]=1; root.now=10;
    m.count=1; m.relations[0]=r; m.relations[0].config.control_slot=1;
    m.relations[0].data_epoch=m.relations[0].control_epoch=1;
    static const uint8_t hdr[]={0x61,0x80}; root.rx.frame=hdr;
    memcpy(root.plaintext,golden,56); root.plaintext[1]=2; root.plaintext_bytes=56;
    CHECK(ucn_i_match_receive(&root,1) && m.relations[0].tx.phase==UCN_I_MATCH_WAIT && !m.gates[0].generation);
    m.relations[0].tx.sent=1; root.plaintext[55]^=1;
    CHECK(ucn_i_match_receive(&root,1) && !m.gates[0].generation);
    root.plaintext[55]^=1; CHECK(ucn_i_match_receive(&root,1) && m.gates[0].generation==1);
    CHECK(ucn_i_match_data_ok(&root,0,true,99,4) && !ucn_i_match_data_ok(&root,0,true,100,4));
    CHECK(!ucn_i_match_data_ok(&root,0,true,99,0));
    CHECK(!ucn_i_match_data_ok(&root,1,true,10,56));
    root.endpoint_generation[0]=2; CHECK(!ucn_i_match_data_ok(&root,0,true,10,4));
    /* Without a usable Route even a valid local match context is not sent.
     * Retries respect the interval and hard attempt cap, with no fake Driver
     * acceptance. Actual holder/backpressure is tested by the Native peers. */
    static ucn_i_security_owner_t scheduler_owner;
    static ucn_i_route_owner_t scheduler_route;
    root.routes=&scheduler_route;
    root.endpoints[1].security=&scheduler_owner;
    root.endpoint_generation[0]=1; root.now=20; memset(&m.relations[0].tx,0,sizeof(m.relations[0].tx));
    m.relations[0].config.max_attempts=2; m.relations[0].config.retry_us=4; m.relations[0].reply=0;
    ucn_i_match_drive(&root); CHECK(!root.tx_pending && !m.holder_kind && m.relations[0].tx.attempts==1);
    CHECK(m.relations[0].tx.deadline==30 && m.relations[0].tx.next==24 && !m.relations[0].tx.sent);
    root.now=25; ucn_i_match_drive(&root); CHECK(m.relations[0].tx.attempts==2 && !m.relations[0].tx.sent);
    root.tx_pending=0; root.now=29; ucn_i_match_drive(&root); CHECK(!root.tx_pending && m.relations[0].tx.attempts==2);
    CHECK(routed_match_without_direct_session()==0);
    CHECK(routed_signed_control_hop_only()==0);
    puts("M6 Golden x3, malformed/no-write, exact digest, pre-submit and stale transaction: OK"); return 0;
}
