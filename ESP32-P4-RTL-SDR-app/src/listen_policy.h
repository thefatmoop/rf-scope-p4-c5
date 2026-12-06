// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>

namespace ListenPolicy {
constexpr uint32_t Rate=32000, Samples=224, Header=40, Packet=Header+Samples*4;
struct Bounds {uint64_t low,high;bool valid;};
// Requested RF is offset from the RTL tuner LO by -Fs/16. Leave room for the
// complete complex channel and the analog filter's edge while selecting it.
inline constexpr Bounds bounds(uint64_t center,uint32_t span,uint32_t rate,uint64_t minimum=24000000,uint64_t maximum=1765000000){
  if(!center||!span||(rate!=256000&&rate!=1024000&&rate!=2048000))return {0,0,false};
  const int64_t lo=int64_t(center)+rate/16,half=int64_t(rate)*9/20-Rate/2;
  const int64_t first=std::max<int64_t>({int64_t(minimum),int64_t(center)-span/2,lo-half});
  const int64_t last=std::min<int64_t>({int64_t(maximum),int64_t(center)+span/2,lo+half});
  return {uint64_t(first),uint64_t(std::max(first,last)),first<=last};
}
static_assert(Packet==936&&Packet<=1000,"Listening packets must fit one bounded RTC message");
static_assert(bounds(100000000,500000,1024000).low==99750000,"Selection uses RF, not tuner LO");
static_assert(bounds(100000000,500000,1024000).high==100250000,"Selection stays inside the view");
static_assert(!bounds(100000000,500000,0).valid,"No channel before the receiver is configured");
}
