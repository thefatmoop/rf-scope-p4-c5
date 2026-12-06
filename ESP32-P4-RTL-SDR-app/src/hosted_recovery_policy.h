// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstdint>

// Pure coordination policy. No networking, flash writes, restart, clock, RTOS,
// or device-side effects: the owner rechecks live guards before acting.
namespace HostedRecovery {
enum class Owner : uint32_t {Idle,Ota,Recovery};

class Gate {
  static_assert(std::atomic<Owner>::is_always_lock_free,"Recovery gate must not block the HTTP/network tasks");
  std::atomic<Owner> owner{Owner::Idle};
public:
  // Not recursive. Claim before any OTA preparation or recovery side effect.
  bool claim(Owner requested){
    if(requested==Owner::Idle)return false;
    Owner expected=Owner::Idle;
    return owner.compare_exchange_strong(expected,requested,std::memory_order_acq_rel,std::memory_order_acquire);
  }
  // A late OTA cleanup must never release a recovery claim (or vice versa).
  void release(Owner expected){
    if(expected!=Owner::Idle)owner.compare_exchange_strong(expected,Owner::Idle,std::memory_order_release,std::memory_order_relaxed);
  }
  Owner current()const{return owner.load(std::memory_order_acquire);}
};

class Monitor {
  unsigned faults=0;
public:
  // 'transportFault' is verified by the adapter, not inferred from RSSI==0.
  // Any success, ordinary disconnect or excluded operation breaks the streak.
  bool observe(bool eligible,bool transportFault){
    if(!eligible||!transportFault){faults=0;return false;}
    if(faults<3)++faults;
    return faults>=3;
  }
  unsigned count()const{return faults;}
};
}
