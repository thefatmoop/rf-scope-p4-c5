// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

namespace ListenTransport {
constexpr uint32_t MaxPendingMs=60,StateRetryMs=50,StateIntervalMs=500;
constexpr unsigned MaxBatch=3;
constexpr uint32_t age(uint32_t now,uint32_t stamp){const uint32_t elapsed=now-stamp;return int32_t(elapsed)<0?0:elapsed;}
enum class Action {Empty,Cancelled,Expired,Send};
// Payload stays in the single worker-owned listenBuffer. This holds only its
// bounded retry state; a blocked SDK attempt never dequeues the next packet.
struct Pending {
  size_t bytes=0;
  uint32_t session=0,generation=0,flags=0,loadedAt=0,attempts=0;
  uint32_t carrySession=0,carryGeneration=0,carryFlags=0;
  constexpr bool present()const{return bytes!=0;}
  constexpr void clear(){bytes=0;session=generation=flags=loadedAt=attempts=0;}
  constexpr void cancel(){clear();carrySession=carryGeneration=carryFlags=0;}
  constexpr void load(size_t size,uint32_t sid,uint32_t gen,uint32_t packetFlags,uint32_t now){
    if(carrySession!=sid||carryGeneration!=gen)carryFlags=0;
    carrySession=sid;carryGeneration=gen;bytes=size;session=sid;generation=gen;
    flags=packetFlags|carryFlags;loadedAt=now;attempts=0;
  }
  constexpr Action action(uint32_t now,uint32_t sid,bool current)const{
    if(!present())return Action::Empty;
    // Cancellation is not radio loss, even if the old packet also expired.
    if(session!=sid||!current)return Action::Cancelled;
    return age(now,loadedAt)>=MaxPendingMs?Action::Expired:Action::Send;
  }
  constexpr bool attempt(){return attempts++!=0;}
  constexpr void lost(){carrySession=session;carryGeneration=generation;carryFlags=1U|(flags&2U);clear();}
  constexpr void accepted(){carryFlags=0;clear();}
};
}
