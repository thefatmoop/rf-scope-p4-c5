// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace RtcPacket {
enum class Kind { Other,Original,FreshRtx,StaleRtx };

// SRTP encrypts the payload, leaving these fixed RTP header fields readable.
// One worker owns this history. Cached NACK resends retain the original RTP
// sequence/SSRC/timestamp; new access units are sent synchronously by the SDK.
struct History {
  bool seen=false;
  uint16_t highest=0;
  uint32_t ssrc=0;
  // H.264 timestamp is an opaque identifier; it need not share our millis epoch.
  // Keep actual successful wire times by AU, not a second cache of RTP payloads.
  struct Stamp {uint32_t timestamp=0,wireMs=0;};
  static constexpr unsigned Count=64;
  static constexpr uint32_t RepairMs=1000;
  Stamp frames[Count]{};
  unsigned head=0,count=0;

  static constexpr bool valid(const uint8_t *p,size_t bytes) {
    return p&&bytes>=12&&(p[0]&0xc0)==0x80&&!(p[1]>=192&&p[1]<=223);
  }
  static constexpr uint16_t sequence(const uint8_t *p) {
    return uint16_t((uint16_t(p[2])<<8)|p[3]);
  }
  static constexpr uint32_t word(const uint8_t *p) {
    return (uint32_t(p[0])<<24)|(uint32_t(p[1])<<16)|(uint32_t(p[2])<<8)|p[3];
  }
  constexpr void reset() { seen=false;highest=0;ssrc=0;head=count=0; }
  constexpr Kind classify(const uint8_t *p,size_t bytes,uint32_t nowMs,bool sendingAccessUnit) const {
    if(!valid(p,bytes))return Kind::Other;
    // Never truncate a new AU, including an IDR taking >300ms to finish.
    if(sendingAccessUnit||!seen||word(p+8)!=ssrc||int16_t(uint16_t(sequence(p)-highest))>0)return Kind::Original;
    const uint32_t ts=word(p+4);
    for(unsigned i=0;i<count;++i){
      const Stamp &f=frames[(head+Count-1-i)%Count];
      if(f.timestamp==ts)return uint32_t(nowMs-f.wireMs)<=RepairMs?Kind::FreshRtx:Kind::StaleRtx;
    }
    return Kind::StaleRtx;
  }
  constexpr void sent(const uint8_t *p,size_t bytes,uint32_t nowMs,Kind kind) {
    if(kind!=Kind::Original||!valid(p,bytes))return;
    const uint16_t seq=sequence(p);const uint32_t source=word(p+8);
    if(!seen||source!=ssrc){seen=true;ssrc=source;highest=seq;head=count=0;}
    else if(int16_t(uint16_t(seq-highest))>0)highest=seq;
    const uint32_t ts=word(p+4);
    if(count&&frames[(head+Count-1)%Count].timestamp==ts){frames[(head+Count-1)%Count].wireMs=nowMs;return;}
    frames[head]={ts,nowMs};head=(head+1)%Count;if(count<Count)++count;
  }
};
}
