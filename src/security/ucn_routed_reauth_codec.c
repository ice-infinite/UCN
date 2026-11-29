#include "internal/ucn_routed_reauth.h"
#include "internal/ucn_checked.h"
#include <string.h>

static uint16_t read16(const uint8_t *b)
{ return (uint16_t)((uint16_t)b[0] << 8U | b[1]); }
static uint32_t read32(const uint8_t *b)
{ return (uint32_t)b[0] << 24U | (uint32_t)b[1] << 16U | (uint32_t)b[2] << 8U | b[3]; }
static uint64_t read64(const uint8_t *b)
{ return (uint64_t)read32(b) << 32U | read32(b + 4U); }
static void write16(uint8_t *b, uint16_t v)
{ b[0]=(uint8_t)(v >> 8U); b[1]=(uint8_t)v; }
static void write64(uint8_t *b, uint64_t v)
{ for (size_t i=0U;i<8U;++i) { b[7U-i]=(uint8_t)v; v>>=8U; } }
static bool all(const uint8_t *p, size_t n, uint8_t v)
{ while(n) if(p[--n]!=v) return false; return true; }
static bool assigned16(uint16_t v)
{ return v!=0U && v!=UINT16_MAX; }

static bool binding_valid(const uint8_t *p, uint32_t limit)
{
    uint32_t address=read32(p);
    return address && address<limit && read32(p+4U) &&
        !all(p+8U,16U,0U) && !all(p+8U,16U,255U);
}

static bool record_valid(const uint8_t *b,uint8_t version)
{
    uint32_t limit, previous, key_generation, realm=read32(b+4U);
    uint32_t next=read32(b+104U), next_key=read32(b+108U);
    uint64_t lifetime=read64(b+136U);
    uint16_t key_forward=read16(b+10U), key_reverse=read16(b+12U);
    if (b[0]!=version || b[1]>3U || b[2]<1U || b[2]>4U || b[3]<1U || b[3]>3U ||
        !realm || realm==UINT32_MAX || !assigned16(read16(b+8U)) ||
        !assigned16(key_forward) || !assigned16(key_reverse) || key_forward==key_reverse ||
        read16(b+14U) || !lifetime || lifetime>INT64_MAX) return false;
    limit=b[2]==4U?UINT32_MAX:(UINT32_C(1)<<(8U*b[2]))-1U;
    previous=read32(b+64U); key_generation=read32(b+68U);
    return binding_valid(b+16U,limit) && binding_valid(b+40U,limit) &&
        read32(b+16U)!=read32(b+40U) && memcmp(b+24U,b+48U,16U)!=0 &&
        previous && previous!=UINT32_MAX && next==previous+1U &&
        key_generation && key_generation!=UINT32_MAX && next_key==key_generation+1U &&
        !all(b+72U,32U,0U) && read64(b+112U) && read64(b+120U) &&
        (!!read64(b+128U)==(b[1]!=0U));
}

ucn_result_t ucn_i_routed_reauth_record_decode(const uint8_t *input, size_t bytes,
    ucn_i_routed_reauth_record_t *out)
{
    if(!input || !out || ucn_i_ranges_overlap(input,bytes,out,sizeof(*out))) return UCN_ERR_ARGUMENT;
    if(bytes!=UCN_I_ROUTED_REAUTH_RECORD_BYTES || !record_valid(input,1U)) return UCN_ERR_MALFORMED;
    memcpy(out->canonical,input,bytes);
    return UCN_OK;
}

ucn_result_t ucn_i_routed_reauth_record_encode(const ucn_i_routed_reauth_record_t *in,
    uint8_t *out, size_t bytes)
{
    if(!in || !out || ucn_i_ranges_overlap(in,sizeof(*in),out,bytes) || !record_valid(in->canonical,1U))
        return UCN_ERR_ARGUMENT;
    if(bytes!=UCN_I_ROUTED_REAUTH_RECORD_BYTES) return UCN_ERR_NO_SPACE;
    memcpy(out,in->canonical,bytes);
    return UCN_OK;
}

static bool v2_record_valid(const uint8_t *b)
{
    const uint32_t high_session=read32(b+64U),high_key=read32(b+68U);
    if(!record_valid(b,2U) || high_session<2U || high_key<2U) return false;
    if(!b[1]) return all(b+144U,40U,0U);
    return read32(b+144U)==high_session-1U && read32(b+148U)==high_key-1U &&
        !all(b+152U,32U,0U);
}

ucn_result_t ucn_i_routed_reauth_v2_record_decode(const uint8_t *input,size_t bytes,
    ucn_i_routed_reauth_v2_record_t *out)
{
    if(!input || !out || ucn_i_ranges_overlap(input,bytes,out,sizeof(*out))) return UCN_ERR_ARGUMENT;
    if(bytes!=UCN_I_ROUTED_REAUTH_V2_RECORD_BYTES || !v2_record_valid(input)) return UCN_ERR_MALFORMED;
    memcpy(out->canonical,input,bytes);
    return UCN_OK;
}

ucn_result_t ucn_i_routed_reauth_v2_record_encode(const ucn_i_routed_reauth_v2_record_t *in,
    uint8_t *out,size_t bytes)
{
    if(!in || !out || ucn_i_ranges_overlap(in,sizeof(*in),out,bytes) || !v2_record_valid(in->canonical))
        return UCN_ERR_ARGUMENT;
    if(bytes!=UCN_I_ROUTED_REAUTH_V2_RECORD_BYTES) return UCN_ERR_NO_SPACE;
    memcpy(out,in->canonical,bytes);
    return UCN_OK;
}

ucn_result_t ucn_i_routed_reauth_capsule_decode(const uint8_t *in,size_t bytes,
    ucn_i_routed_reauth_capsule_t *out)
{
    uint8_t proof;
    uint64_t recovery;
    if(!in || !out || ucn_i_ranges_overlap(in,bytes,out,sizeof(*out))) return UCN_ERR_ARGUMENT;
    if(bytes!=UCN_I_ROUTED_REAUTH_CAPSULE_BYTES) return UCN_ERR_MALFORMED;
    proof=in[6U]; recovery=read64(in+88U);
    if(memcmp(in,"ORC1",4U) || in[4U]!=1U || (in[5U]!=1U && in[5U]!=2U) ||
       proof<16U || proof>64U || in[7U] || !read64(in+8U) || !read64(in+16U) || !read64(in+24U) ||
       all(in+32U,16U,0U) || all(in+48U,16U,0U) || all(in+64U,16U,0U) ||
       !read32(in+80U) || !all(in+84U,4U,0U) || !record_valid(in+96U,1U) || in[97U]!=2U ||
       !all(in+240U+proof,64U-proof,0U) || !all(in+304U+proof,64U-proof,0U) ||
       (in[5U]==1U?recovery!=0U:recovery<=read64(in+208U))) return UCN_ERR_MALFORMED;
    memcpy(out->body,in,bytes);
    return UCN_OK;
}

static bool fragment_valid(uint16_t total, uint8_t index, uint8_t stage, uint64_t transaction,
    size_t data_bytes)
{
    uint16_t offset=(uint16_t)((uint16_t)index * UCN_I_ROUTED_REAUTH_CHUNK_BYTES);
    size_t expected;
    if(total<161U || total>UCN_I_ROUTED_REAUTH_MAX_LOGICAL_BYTES || offset>=total || stage>3U || !transaction)
        return false;
    expected=(size_t)(total-offset);
    return data_bytes==(expected>UCN_I_ROUTED_REAUTH_CHUNK_BYTES?UCN_I_ROUTED_REAUTH_CHUNK_BYTES:expected);
}

ucn_result_t ucn_i_routed_reauth_fragment_decode(const uint8_t *input, size_t bytes,
    ucn_i_routed_reauth_fragment_t *out)
{
    uint16_t total;
    uint8_t index,stage;
    uint64_t transaction;
    size_t data_bytes;
    if(!input || !out || ucn_i_ranges_overlap(input,bytes,out,sizeof(*out))) return UCN_ERR_ARGUMENT;
    if(bytes<=UCN_I_ROUTED_REAUTH_PREFIX_BYTES || bytes>UCN_I_ROUTED_REAUTH_MAX_PAYLOAD_BYTES)
        return UCN_ERR_MALFORMED;
    total=read16(input+6U); index=input[4U]; stage=input[3U]; transaction=read64(input+12U);
    data_bytes=bytes-UCN_I_ROUTED_REAUTH_PREFIX_BYTES;
    if(input[2U]!=1U || input[10U]!=64U || input[11U] ||
        !fragment_valid(total,index,stage,transaction,data_bytes) ||
        read16(input)!=UCN_I_ROUTED_REAUTH_FIRST_OPCODE+stage ||
        input[5U]!=(total+63U)/64U || read16(input+8U)!=(uint16_t)index*64U)
        return UCN_ERR_MALFORMED;
    memset(out,0,sizeof(*out)); out->transaction=transaction; out->total_bytes=total; out->stage=stage;
    out->index=index; out->data_bytes=(uint8_t)data_bytes;
    memcpy(out->data,input+UCN_I_ROUTED_REAUTH_PREFIX_BYTES,data_bytes);
    return UCN_OK;
}

ucn_result_t ucn_i_routed_reauth_fragment_encode(const ucn_i_routed_reauth_fragment_t *in,
    uint8_t *out, size_t capacity, size_t *written)
{
    size_t bytes;
    if(!in || !out || !written || ucn_i_ranges_overlap(in,sizeof(*in),out,capacity) ||
        ucn_i_ranges_overlap(in,sizeof(*in),written,sizeof(*written)) ||
        ucn_i_ranges_overlap(out,capacity,written,sizeof(*written)) ||
        !fragment_valid(in->total_bytes,in->index,in->stage,in->transaction,in->data_bytes))
        return UCN_ERR_ARGUMENT;
    bytes=UCN_I_ROUTED_REAUTH_PREFIX_BYTES+in->data_bytes;
    if(capacity<bytes) return UCN_ERR_NO_SPACE;
    write16(out,(uint16_t)(UCN_I_ROUTED_REAUTH_FIRST_OPCODE+in->stage));
    out[2U]=1U; out[3U]=in->stage; out[4U]=in->index; out[5U]=(uint8_t)((in->total_bytes+63U)/64U);
    write16(out+6U,in->total_bytes); write16(out+8U,(uint16_t)((uint16_t)in->index*64U));
    out[10U]=64U; out[11U]=0U; write64(out+12U,in->transaction);
    memcpy(out+UCN_I_ROUTED_REAUTH_PREFIX_BYTES,in->data,in->data_bytes); *written=bytes;
    return UCN_OK;
}
