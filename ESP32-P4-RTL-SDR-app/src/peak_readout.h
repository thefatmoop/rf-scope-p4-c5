// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>

// Numeric PEAK text only. The spectrum graph always draws the newest raw row.
struct PeakReadout {
  float value=-120;
  bool valid=false;
  uint32_t at=0,sequence=0;

  void clear(){value=-120;valid=false;}
  void update(float inputDb,uint32_t now,uint32_t seq,bool gap,uint32_t maxInterval=200){
    const uint32_t elapsed=now-at;
    const bool reset=!valid||gap||elapsed>maxInterval||uint32_t(seq-sequence)!=1;
    value=reset?inputDb:std::max(inputDb,value-elapsed*0.012f);
    at=now;sequence=seq;valid=true;
  }
};
