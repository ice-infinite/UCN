#include <stdio.h>
#include <string.h>
#include "internal/ucn_routed_reauth.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"Routed Reauth line %d: %s\n",__LINE__,#x); return 1; } } while (0)

/* Independently authored canonical C/Rust vector; do not generate with encoder. */
static const uint8_t golden_record[144] = {
    1,0,2,1, 0x01,0x02,0x03,0x04, 0x12,0x34, 0x23,0x45, 0x67,0x89,0,0,
    0,0,0x12,0x34,0x11,0x22,0x33,0x44, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
    0,0,0x56,0x78,0x55,0x66,0x77,0x88, 17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,
    0x01,0x02,0x03,0x04,0x11,0x12,0x13,0x14,
    32,31,30,29,28,27,26,25,24,23,22,21,20,19,18,17,16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1,
    0x01,0x02,0x03,0x05,0x11,0x12,0x13,0x15,
    1,2,3,4,5,6,7,8, 0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18, 0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0x03,0xe8
};

static int record_contract(void)
{
    static const size_t positions[] = {0,1,2,3,14,22,36,46,60,67,71,107,111,127,135};
    static const uint8_t mutations[] = {2,4,1,0,1,0,0xff,0,0xff,5,0x15,4,0x14,0x19,1};
    ucn_i_routed_reauth_record_t record, original;
    uint8_t encoded[145];
    CHECK(ucn_i_routed_reauth_record_decode(golden_record,sizeof(golden_record),&record)==UCN_OK);
    CHECK(ucn_i_routed_reauth_record_encode(&record,encoded,144)==UCN_OK);
    CHECK(memcmp(encoded,golden_record,sizeof(golden_record))==0);
    original=record;
    CHECK(ucn_i_routed_reauth_record_decode(golden_record,143,&record)==UCN_ERR_MALFORMED);
    memcpy(encoded,golden_record,144); encoded[144]=0;
    CHECK(ucn_i_routed_reauth_record_decode(encoded,145,&record)==UCN_ERR_MALFORMED);
    for(size_t i=0;i<sizeof(positions)/sizeof(positions[0]);++i) {
        /* Partial address/digest edits can be valid except for fields validated
         * in exact binding/history context. Use dedicated structural variants. */
        if(i==5 || i==6 || i==7 || i==8 || i==13) continue;
        memcpy(encoded,golden_record,144); encoded[positions[i]]=mutations[i];
        CHECK(ucn_i_routed_reauth_record_decode(encoded,144,&record)==UCN_ERR_MALFORMED);
        CHECK(!memcmp(&record,&original,sizeof(record)));
    }
    memcpy(encoded,golden_record,144); memset(encoded+72,0,32);
    CHECK(ucn_i_routed_reauth_record_decode(encoded,144,&record)==UCN_ERR_MALFORMED);
    memcpy(encoded,golden_record,144); memset(encoded+64,255,4); memset(encoded+104,0,4);
    CHECK(ucn_i_routed_reauth_record_decode(encoded,144,&record)==UCN_ERR_MALFORMED);
    memcpy(encoded,golden_record,144); memcpy(encoded+40,encoded+16,24);
    CHECK(ucn_i_routed_reauth_record_decode(encoded,144,&record)==UCN_ERR_MALFORMED);
    memcpy(encoded,golden_record,144); encoded[1]=1;
    CHECK(ucn_i_routed_reauth_record_decode(encoded,144,&record)==UCN_ERR_MALFORMED);
    encoded[135]=1;
    CHECK(ucn_i_routed_reauth_record_decode(encoded,144,&record)==UCN_OK);
    record.canonical[3]=0; memset(encoded,0xa5,sizeof(encoded));
    CHECK(ucn_i_routed_reauth_record_encode(&record,encoded,144)!=UCN_OK);
    for (size_t i=0;i<sizeof(encoded);++i) CHECK(encoded[i]==0xa5);
    CHECK(ucn_i_routed_reauth_record_encode(&original,original.canonical,144)==UCN_ERR_ARGUMENT);
    return 0;
}

static int fragment_contract(void)
{
    /* Stage 1, index 3, exact tail of a 209-byte record+signature. */
    static const uint8_t golden[] = {
        0x00,0x18,1,1,3,4,0,209,0,192,64,0,1,2,3,4,5,6,7,8,
        1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17
    };
    ucn_i_routed_reauth_fragment_t f, original;
    uint8_t encoded[84]; size_t written;
    CHECK(ucn_i_routed_reauth_fragment_decode(golden,sizeof(golden),&f)==UCN_OK);
    CHECK(f.stage==1 && f.index==3 && f.total_bytes==209 && f.data_bytes==17 &&
        f.transaction==UINT64_C(0x0102030405060708) && !memcmp(f.data,golden+20,17));
    CHECK(ucn_i_routed_reauth_fragment_encode(&f,encoded,sizeof(encoded),&written)==UCN_OK);
    CHECK(written==sizeof(golden) && !memcmp(encoded,golden,sizeof(golden)));
    original=f;
    CHECK(ucn_i_routed_reauth_fragment_decode(golden,sizeof(golden)-1,&f)==UCN_ERR_MALFORMED);
    for(size_t i=1;i<12;++i) {
        if(i==6 || i==8) continue;
        memcpy(encoded,golden,sizeof(golden)); encoded[i]^=1U;
        CHECK(ucn_i_routed_reauth_fragment_decode(encoded,sizeof(golden),&f)==UCN_ERR_MALFORMED);
        CHECK(!memcmp(&original,&f,sizeof(f)));
    }
    f.data_bytes=16; written=99; memset(encoded,0xaa,sizeof(encoded));
    CHECK(ucn_i_routed_reauth_fragment_encode(&f,encoded,sizeof(encoded),&written)!=UCN_OK && written==99);
    for(size_t i=0;i<sizeof(encoded);++i) CHECK(encoded[i]==0xaa);
    return 0;
}

static int recovery_contract(void)
{
    static const uint8_t low_tail[40]={
        0x01,0x02,0x03,0x03,0x11,0x12,0x13,0x13,
        0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f,0x90,
        0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f,0xa0};
    static const uint8_t last_v2_frag[]={
        0,0x19,1,2,3,4,0,201,0,192,64,0,1,2,3,4,5,6,7,8, 1,2,3,4,5,6,7,8,9};
    uint8_t input[184],output[184],short_frag[sizeof(last_v2_frag)];
    ucn_i_routed_reauth_v2_record_t record,original;
    ucn_i_routed_reauth_record_t v1;
    ucn_i_routed_reauth_fragment_t fragment;
    memcpy(input,golden_record,144U); memcpy(input+144U,low_tail,40U);
    input[0]=2U; input[1]=2U; input[135]=0xa5U;
    CHECK(ucn_i_routed_reauth_v2_record_decode(input,sizeof(input),&record)==UCN_OK);
    CHECK(ucn_i_routed_reauth_v2_record_encode(&record,output,sizeof(output))==UCN_OK);
    CHECK(!memcmp(input,output,sizeof(input)));
    original=record;
    CHECK(ucn_i_routed_reauth_record_decode(input,144U,&v1)==UCN_ERR_MALFORMED);
    CHECK(ucn_i_routed_reauth_v2_record_decode(input,183U,&record)==UCN_ERR_MALFORMED);
    input[147]=4U; CHECK(ucn_i_routed_reauth_v2_record_decode(input,sizeof(input),&record)==UCN_ERR_MALFORMED);
    input[147]=2U; CHECK(ucn_i_routed_reauth_v2_record_decode(input,sizeof(input),&record)==UCN_ERR_MALFORMED);
    input[147]=3U; input[151]=0x14U;
    CHECK(ucn_i_routed_reauth_v2_record_decode(input,sizeof(input),&record)==UCN_ERR_MALFORMED);
    input[151]=0x13U; input[0]=1U; CHECK(ucn_i_routed_reauth_v2_record_decode(input,sizeof(input),&record)==UCN_ERR_MALFORMED);
    input[0]=2U; input[1]=0U; input[135]=0U;
    CHECK(ucn_i_routed_reauth_v2_record_decode(input,sizeof(input),&record)==UCN_ERR_MALFORMED);
    CHECK(!memcmp(&record,&original,sizeof(record)));
    memset(input+144U,0,40U); CHECK(ucn_i_routed_reauth_v2_record_decode(input,sizeof(input),&record)==UCN_OK);
    record.canonical[148]=1U; memset(output,0x5a,sizeof(output));
    CHECK(ucn_i_routed_reauth_v2_record_encode(&record,output,sizeof(output))==UCN_ERR_ARGUMENT);
    for(size_t i=0;i<sizeof(output);++i) CHECK(output[i]==0x5a);
    CHECK(ucn_i_routed_reauth_fragment_decode(last_v2_frag,sizeof(last_v2_frag),&fragment)==UCN_OK &&
        fragment.total_bytes==201U && fragment.index==3U && fragment.data_bytes==9U);
    memcpy(short_frag,last_v2_frag,sizeof(short_frag)); short_frag[7]=250U;
    CHECK(ucn_i_routed_reauth_fragment_decode(short_frag,sizeof(short_frag),&fragment)==UCN_ERR_MALFORMED);
    return 0;
}

int main(void)
{
    CHECK(record_contract()==0);
    CHECK(fragment_contract()==0);
    CHECK(recovery_contract()==0);
    {
        uint8_t body[368]={0};
        ucn_i_routed_reauth_capsule_t decoded,before;
        memcpy(body,"ORC1",4); body[4]=1; body[5]=1; body[6]=16;
        body[15]=0x61; body[23]=2; body[31]=2;
        memset(body+32,0x33,16); memset(body+48,0x48,16); memset(body+64,0x51,16); body[83]=1;
        memcpy(body+96,golden_record,144); body[97]=2; body[231]=1;
        memset(body+240,0x73,16); memset(body+304,0x45,16);
        CHECK(ucn_i_routed_reauth_capsule_decode(body,sizeof(body),&decoded)==UCN_OK);
        CHECK(!memcmp(body,decoded.body,sizeof(body))); before=decoded;
        CHECK(ucn_i_routed_reauth_capsule_decode(body,367,&decoded)==UCN_ERR_MALFORMED);
        body[256]=1; CHECK(ucn_i_routed_reauth_capsule_decode(body,sizeof(body),&decoded)==UCN_ERR_MALFORMED);
        body[256]=0; body[84]=1; CHECK(ucn_i_routed_reauth_capsule_decode(body,sizeof(body),&decoded)==UCN_ERR_MALFORMED);
        body[84]=0; body[5]=2;
        CHECK(ucn_i_routed_reauth_capsule_decode(body,sizeof(body),&decoded)==UCN_ERR_MALFORMED);
        CHECK(!memcmp(&decoded,&before,sizeof(decoded)));
        memcpy(body+88,body+208,8); body[95]++;
        CHECK(ucn_i_routed_reauth_capsule_decode(body,sizeof(body),&decoded)==UCN_OK);
    }
    puts("Routed Origin Reauth record/fragment golden and negative contract: OK");
    return 0;
}
