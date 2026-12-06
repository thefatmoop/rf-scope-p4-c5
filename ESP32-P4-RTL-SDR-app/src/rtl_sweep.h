// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <algorithm>
#include <climits>
namespace RtlSweep {
constexpr unsigned BINS=2048,RATE=2048000,STEP=900000;
constexpr unsigned hops(uint32_t span){return (span+STEP-1)/STEP;}
// Relative to the left edge; integer-Hz tuning is supported by the RTL driver.
constexpr uint32_t offset(uint32_t span,unsigned hop){return uint64_t(span)*(2*hop+1)/(2*hops(span));}
struct Cell {uint16_t first,end;uint8_t hop;};
inline Cell map(uint32_t span,unsigned fft,unsigned x){
  const int64_t left=int64_t(x)*span,right=int64_t(x+1)*span;
  int64_t best=INT64_MAX;Cell cell{};
  for(unsigned h=0;h<hops(span);++h){
    const int64_t lo=int64_t(offset(span,h))*BINS;
    // Entire output cell must avoid DC and the outer anti-alias filter skirts.
    if(left<lo-int64_t(960000)*BINS||right>lo+int64_t(960000)*BINS)continue;
    const int64_t a=(left-lo+int64_t(RATE/2)*BINS)*fft;
    const int64_t b=(right-lo+int64_t(RATE/2)*BINS)*fft;
    const int64_t divisor=int64_t(RATE)*BINS;
    const unsigned first=a/divisor,end=(b+divisor-1)/divisor;
    if(first<fft/2+2&&end>fft/2-2)continue;
    const int64_t delta=std::abs((left+right)/2-lo);
    if(delta<best){best=delta;cell={uint16_t(first),uint16_t(end),uint8_t(h)};}
  }
  return cell;
}
}
