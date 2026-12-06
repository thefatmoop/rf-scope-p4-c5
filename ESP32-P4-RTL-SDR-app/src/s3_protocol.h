// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <algorithm>
namespace S3Protocol {
inline constexpr uint16_t u16(const uint8_t *p){return uint16_t(p[0])|(uint16_t(p[1])<<8);}
inline constexpr uint32_t u32(const uint8_t *p){return uint32_t(u16(p))|(uint32_t(u16(p+2))<<16);}
inline constexpr unsigned lrBoost(uint32_t hz,int boost){return boost==8?(hz>=1500000000u?4:0):boost;}
inline constexpr uint8_t lrRfState(uint32_t hz,int gain=-1,int boost=8){return 0xc0|(hz>=1500000000u?0x20:0)|(gain<0?0x10:0)|lrBoost(hz,boost);}
inline constexpr bool lrMetadata(const uint8_t *p,uint32_t hz,unsigned fft,int gain=-1,int boost=8){
  return p[26]>=8&&p[26]<=11&&(1u<<p[26])==fft&&p[27]==3&&
    u32(p+12)==hz&&u32(p+16)==125000&&p[23]==lrRfState(hz,gain,boost)&&
    (p[22]>>4)==(gain<0?0:gain);
}
// ESP-SDR I+jQ has LO-RF orientation. Shift and conjugate the bin indices,
// retaining DC at N/2 and never reversing the byte array off by one bin.
inline unsigned rfBin(unsigned x,unsigned n){return (n/2+n-x)&(n-1);}
// Wire code = 20 log10(Q15 power). Hann coherent gain is 1/2.
// Convert to our half-dBFS units: code - 2*20log10(32768/2) + 240.
inline uint8_t intensity(uint8_t code){return uint8_t(std::clamp(int(code)+71,0,255));}
}
