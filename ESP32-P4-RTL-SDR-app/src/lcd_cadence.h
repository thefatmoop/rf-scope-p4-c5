// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace LcdCadence {
// Small task-owned histograms retain the tail, rather than hiding a long
// freeze in an average FPS. The last bucket is overflow; max remains exact.
struct Histogram {
  static constexpr unsigned Bins=256;
  uint32_t bins[Bins]{},count=0,maximum=0;
  uint64_t total=0;
  void add(uint32_t us){
    unsigned bucket=us/1000;if(bucket>=Bins)bucket=Bins-1;
    ++bins[bucket];++count;total+=us;if(us>maximum)maximum=us;
  }
  uint32_t percentile(unsigned percent)const{
    if(!count)return 0;
    const uint64_t target=(uint64_t(count)*percent+99)/100;
    uint64_t seen=0;
    for(unsigned i=0;i<Bins;++i){seen+=bins[i];if(seen>=target)return i==Bins-1?maximum:(i+1)*1000;}
    return maximum;
  }
};

// Reserve exactly one application frame per two physical refreshes. The panel
// keeps its known-good timing. In particular, a nominal 30 Hz wall-clock timer
// against a ~55 Hz panel creates a visible one/two-refresh beat pattern.
// Call only when there is something to render; this function never waits.
struct Pacer {
  bool initialized=false,physical=false;
  uint32_t nextFrame=0,lastUs=0,missedSlots=0;
  void reset(){initialized=false;}
  bool due(bool onPanel,uint32_t completed,uint32_t nowUs,uint32_t minimumUs=0){
    if(!initialized||physical!=onPanel){
      initialized=true;physical=onPanel;nextFrame=completed;lastUs=nowUs-minimumUs;
    }
    if(uint32_t(nowUs-lastUs)<minimumUs)return false;
    if(onPanel){
      const int32_t late=int32_t(completed-nextFrame);
      if(late<0)return false;
      const uint32_t skipped=uint32_t(late)/2;
      missedSlots+=skipped;
      // Re-anchor after late service. Keeping the old parity when one refresh
      // late would schedule another render just one refresh later: a visible
      // short catch-up frame followed by a long hold.
      nextFrame=completed+2;
    }else if(uint32_t(nowUs-lastUs)<(minimumUs>33333?minimumUs:33333))return false;
    lastUs=nowUs;return true;
  }
};
// Runs against the actual gate on target as well as in the host fixture. It
// uses local state, no clock/hardware access and no allocations.
inline bool selfTest(){
  Pacer p;uint32_t previous=0,renders=0;
  for(uint32_t us=0;us<18190u*1000;us+=1000){
    const uint32_t frame=us/18190;
    if(p.due(true,frame,us)){
      if(renders&&frame-previous!=2)return false;
      previous=frame;++renders;
      if(p.due(true,frame,us+1))return false;
    }
  }
  if(renders!=500||p.missedSlots)return false;
  if(!p.due(true,1008,18190u*1008)||p.missedSlots!=4||p.due(true,1008,18190u*1008+1))return false;
  if(!p.due(true,1011,18190u*1011)||p.due(true,1012,18190u*1012)||!p.due(true,1013,18190u*1013))return false;
  p.reset();
  if(!p.due(true,0xfffffffeu,0xfffff000u)||p.due(true,0xffffffffu,0xfffffff0u)||!p.due(true,0,0x1000))return false;
  if(p.due(false,0,100000)||!p.due(false,0,133333)||!p.due(true,0,140000))return false;
  return true;
}
}
