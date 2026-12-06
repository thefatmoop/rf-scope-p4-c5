// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <stdint.h>
namespace CapturePausePolicy {
// Low bit is the requested state; the rest is a transition epoch. An old
// stopped acknowledgment can never authorize a later maintenance request.
struct Gate {
  std::atomic<uint32_t> requested{0},stopped{0};
  void set(bool paused){
    uint32_t old=requested.load(std::memory_order_acquire);
    while(bool(old&1)!=paused){
      const uint32_t next=((old+2)&~uint32_t(1))|uint32_t(paused);
      if(requested.compare_exchange_weak(old,next,std::memory_order_acq_rel,std::memory_order_acquire))break;
    }
  }
  uint32_t request()const{return requested.load(std::memory_order_acquire);}
  bool paused()const{return request()&1;}
  bool applied()const{
    const uint32_t current=request();
    return (current&1)&&stopped.load(std::memory_order_acquire)==current&&request()==current;
  }
  void acknowledge(uint32_t current){
    if((current&1)&&request()==current)stopped.store(current,std::memory_order_release);
  }
  bool clearAcknowledgment(){return stopped.exchange(0,std::memory_order_acq_rel)!=0;}
};
inline bool selfTest(){
  Gate g;if(g.paused()||g.applied())return false;
  g.set(true);const uint32_t first=g.request();if(g.applied())return false;
  g.acknowledge(first);if(!g.applied())return false;
  g.set(true);if(g.request()!=first||!g.applied())return false;
  g.set(false);if(g.applied())return false;
  // Worker saw resume, but a new owner arrives before it clears the old ACK.
  g.set(true);const uint32_t second=g.request();
  if(second==first||g.applied())return false;
  g.acknowledge(first);if(g.applied())return false;
  if(!g.clearAcknowledgment()||g.applied())return false;
  g.acknowledge(second);if(!g.applied())return false;
  // Wrap the epoch: zero is never a stopped acknowledgment for a true request.
  g.requested.store(0xfffffffeu);g.stopped.store(0);
  g.set(true);if(g.request()!=1||g.applied())return false;
  g.acknowledge(1);return g.applied();
}
}
