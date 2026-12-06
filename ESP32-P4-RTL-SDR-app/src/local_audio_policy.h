// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
namespace LocalAudioPolicy {
constexpr uint32_t OutputDeadlineMs=40,DropWindowMs=2000,DropLimit=40;
constexpr uint32_t InputDeadlineMs=120,PcmDeadlineMs=240;
constexpr unsigned PcmBlockMs=10,PcmSlots=16,PrefillBlocks=6;
constexpr uint32_t elapsed(uint32_t now,uint32_t then){
  const uint32_t age=now-then;return int32_t(age)<0?0:age;
}
// PCM writes, rather than RF arrivals, prove that the speaker is being fed.
constexpr bool outputStalled(uint32_t now,uint32_t lastPcmWrite,bool playing,bool enabled){
  return playing&&enabled&&elapsed(now,lastPcmWrite)>=OutputDeadlineMs;
}
// A real PCM reserve absorbs display/network scheduling bursts. Never unmute
// simply because two silence blocks have been written to the I2S driver.
constexpr bool canStart(unsigned blocks){return blocks>=PrefillBlocks;}
struct DropBudget {
  uint32_t began=0,count=0;bool started=false;
  constexpr void reset(){began=count=0;started=false;}
  constexpr bool record(uint32_t now){
    if(!started||elapsed(now,began)>DropWindowMs){began=now;count=0;started=true;}
    return ++count>DropLimit;
  }
};
}
