// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "spectrum_row_codec.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace RawSpectrum {
constexpr size_t Header=64,ChunkHeader=16,ChunkPayload=984,WidePayload=1152;
// esp_peer 1.5.8 sctp_outgoing_data splits application writes at 1172 bytes.
static_assert(ChunkHeader+WidePayload<=1172);
constexpr size_t selectPayload(bool rowCodec,double requested){return rowCodec&&requested==WidePayload?WidePayload:ChunkPayload;}
constexpr size_t chunks(size_t size,size_t payload=ChunkPayload){return (size+payload-1)/payload;}
struct Packet {uint8_t *data;size_t size,rawSize;};
inline void put16(uint8_t *p,uint16_t n){p[0]=uint8_t(n);p[1]=uint8_t(n>>8);}
inline void put32(uint8_t *p,uint32_t n){put16(p,uint16_t(n));put16(p+2,uint16_t(n>>16));}

// The provider already copied exactly one RFSv3 row into worker-owned storage.
// Encode into its unused tail, outside the producer's lock. Only move the 64
// bytes of metadata on success; the compressed payload stays where it landed.
inline Packet prepare(uint8_t *row,size_t capacity,size_t bytes,bool negotiateV4){
    if(!row||bytes<Header+1||bytes>capacity||bytes>Header+4096)return {};
    if(!negotiateV4)return {row,bytes,bytes};
    const size_t bins=bytes-Header;
    size_t stored=SpectrumRowCodec::encode(row+Header,bins,row+bytes,capacity-bytes);
    if(stored){
        uint8_t *header=row+bytes-Header;
        memmove(header,row,Header);row=header;
    }else stored=bins;
    put16(row+4,4);put16(row+Header-2,uint16_t(stored));
    return {row,Header+stored,bytes};
}

// Caller reserves ChunkHeader bytes before row. Send strictly in index order:
// the next prefix overwrites only bytes consumed by the previous SDK call.
inline uint8_t *chunk(Packet row,uint32_t sequence,size_t index,size_t &length,size_t payload=ChunkPayload){
    size_t count=chunks(row.size,payload);
    length=0;if(!row.data||index>=count)return nullptr;
    size_t offset=index*payload,remaining=row.size-offset;
    uint8_t *prefix=row.data+offset-ChunkHeader;
    put32(prefix,0x31434652);put32(prefix+4,sequence);
    put16(prefix+8,uint16_t(offset));put16(prefix+10,uint16_t(row.size));
    put16(prefix+12,uint16_t(index));put16(prefix+14,uint16_t(count));
    length=ChunkHeader+(remaining<payload?remaining:payload);return prefix;
}
}
