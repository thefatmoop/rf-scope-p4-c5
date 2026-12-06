// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <cmath>
namespace WaterfallLevels {
struct Histogram {
  uint32_t counts[256]{};uint32_t total=0;
  void add(uint8_t value){if(value){++counts[value];++total;}}
  float percentile(unsigned perMille) const {
    if(!total)return -120;
    uint32_t target=std::max<uint32_t>(1,uint32_t((uint64_t(total)*std::min(perMille,1000u)+999)/1000)),seen=0;
    for(int i=1;i<256;++i){seen+=counts[i];if(seen>=target)return i*0.5f-120;}
    return 7.5f;
  }
};
struct Scale {int floor,range;};
inline Scale fit(const Histogram &levels){
  // One-shot fit: put background near black, reserve the bright endpoint for
  // strong signals, and never turn a noise-only band into a full-bright image.
  int floor=std::clamp(int(std::floor(levels.percentile(200)))-3,-115,-20);
  int ceiling=std::min(0,int(std::ceil(levels.percentile(995)))+2);
  return {floor,std::clamp(ceiling-floor,25,100)};
}
}
