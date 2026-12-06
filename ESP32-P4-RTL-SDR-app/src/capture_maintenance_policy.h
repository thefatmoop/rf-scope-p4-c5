// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

namespace CaptureMaintenancePolicy {
struct State {
  static constexpr uint32_t LeaseMs=15000;
  enum Reason : uint32_t {Local=1,Remote=2,Upload=4};
  struct Lease {uint32_t id=0,at=0;};
  Lease leases[4]{};
  uint32_t reasons=0;
  void reason(uint32_t bit,bool on){reasons=on?reasons|bit:reasons&~bit;}
  bool active()const{return reasons!=0;}
  bool settingsOpen()const{return reasons&(Local|Remote);}
  void tick(uint32_t now){
    bool any=false;
    for(auto &lease:leases){
      // A caller may have sampled millis just before another core acquired or
      // renewed the lease. A slightly older now is not a 49-day-old lease.
      if(lease.id&&int32_t(now-(lease.at+LeaseMs))>=0)lease.id=0;
      any|=lease.id!=0;
    }
    reason(Remote,any);
  }
  uint32_t menuLease(uint32_t id,bool open,uint32_t now,uint32_t candidate=1){
    tick(now);uint32_t result=0;
    if(id){
      for(auto &lease:leases)if(lease.id==id){
        if(open){if(int32_t(now-lease.at)>=0)lease.at=now;}
        else lease.id=0;
        result=id;break;
      }
    }else if(open){
      Lease *slot=nullptr;for(auto &lease:leases)if(!lease.id){slot=&lease;break;}
      if(slot){
        if(!candidate)candidate=1;
        // Random candidates are generated outside the critical section. Even
        // an RNG collision must not give two browsers the same ownership ID.
        for(;;){bool collision=false;for(const auto &lease:leases)collision|=lease.id==candidate;
          if(!collision)break;if(++candidate==0)candidate=1;}
        *slot={candidate,now};result=candidate;
      }
    }
    tick(now);return result;
  }
};

// Exact production policy with deterministic timestamps/IDs; no global state,
// radio, clock, random-number generator or platform lock is touched.
inline bool selfTest(){
  State s;
  if(s.active()||s.settingsOpen())return false;
  if(s.menuLease(0,true,100,11)!=11||!s.active()||!s.settingsOpen())return false;
  if(s.menuLease(123,false,101)!=0||!s.active())return false;
  const uint32_t second=s.menuLease(0,true,102,11);
  if(second!=12||s.menuLease(11,false,103)!=11||!s.active())return false;
  s.reason(State::Local,true);s.reason(State::Upload,true);
  s.menuLease(second,false,104);s.reason(State::Local,false);
  if(!s.active()||s.settingsOpen())return false;
  s.reason(State::Upload,false);if(s.active())return false;

  s={};for(uint32_t i=1;i<=4;++i)if(s.menuLease(0,true,0,i)!=i)return false;
  if(s.menuLease(0,true,1,5)!=0)return false; // Capacity never evicts an owner.
  if(s.menuLease(1,true,14999)!=1)return false;
  s.tick(15000);if(!s.active()||s.menuLease(2,true,15000)!=0)return false;
  s.tick(29998);if(!s.active())return false;
  s.tick(29999);if(s.active())return false;

  s={};s.menuLease(0,true,1001,7);s.tick(1000);
  if(!s.active()||s.menuLease(7,true,999)!=7)return false;
  s.tick(16000);if(!s.active())return false;
  s.tick(16001);if(s.active())return false;

  s={};s.menuLease(0,true,0xffffec78u,0xffffffffu); // UINT32_MAX-4999.
  s.tick(9999);if(!s.active())return false;
  s.reason(State::Upload,true);s.tick(10000);
  if(!s.active()||s.settingsOpen())return false; // OTA outlives menu expiry.
  s.reason(State::Upload,false);if(s.active())return false;
  s.menuLease(0,true,10001,0xffffffffu);
  if(s.menuLease(0,true,10001,0xffffffffu)!=1)return false; // ID wrap skips zero.
  return true;
}
}
