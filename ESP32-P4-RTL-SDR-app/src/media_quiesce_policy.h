// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
namespace MediaQuiesce {
// Worker-owned resource lifetime. Claim BEFORE checking maintenance, so a
// concurrently observed idle state cannot authorize new SDK work after the
// maintenance owner has blocked admission. No SDK resource is touched on veto.
struct WorkerResource {
  std::atomic<bool> busy{false};
  template<class Blocked> bool begin(Blocked blocked){
    busy.store(true,std::memory_order_seq_cst);
    if(blocked()){busy.store(false,std::memory_order_seq_cst);return false;}
    return true;
  }
  bool idle()const{return !busy.load(std::memory_order_seq_cst);}
  void finish(){busy.store(false,std::memory_order_seq_cst);}
  template<class Close> void close(Close closeResource){closeResource();finish();}
};
template<class Unpin> bool cancelPendingInput(std::atomic<int> &stage,Unpin unpin){
  int pending=3;if(!stage.compare_exchange_strong(pending,0,std::memory_order_acq_rel))return false;
  unpin();return true;
}
template<class Discard> bool discardOutput(std::atomic<int> &stage,Discard discard){
  int complete=5;if(!stage.compare_exchange_strong(complete,0,std::memory_order_acq_rel))return false;
  discard();return true;
}
// Publish before the admission recheck: closePeer may have retired while the
// producer was copying. A peerless worker can already be asleep on its queue.
template<class Current> bool publishRtcCopy(std::atomic<int> &slot,Current current){
  slot.store(2);
  if(current())return true;
  int ready=2;slot.compare_exchange_strong(ready,0); // Never reclaim an in-flight send (3).
  return false;
}
// Adversarial admission and close interleavings against the production guard,
// not a hardware/network mock. Safe to run on target without touching a peer.
inline bool selfTest(){
  WorkerResource r;bool upload=false,claimedBeforeCheck=false;
  if(!r.idle())return false;
  const bool accepted=r.begin([&](){claimedBeforeCheck=!r.idle();upload=true;return upload;});
  if(accepted||!claimedBeforeCheck||!r.idle())return false;
  upload=false;if(!r.begin([&](){return upload;})||r.idle())return false;
  upload=true;bool busyDuringClose=false;
  r.close([&](){busyDuringClose=!r.idle();});
  if(!busyDuringClose||!r.idle())return false;
  if(r.begin([&](){return upload;})||!r.idle())return false;
  std::atomic<int> stage{3};bool pinned=true;
  if(!cancelPendingInput(stage,[&](){pinned=false;})||pinned||stage!=0)return false;
  stage=3;pinned=true;
  int queued=3;if(!stage.compare_exchange_strong(queued,4))return false;
  // Encoder won ownership: maintenance may not unpin or bypass the operation.
  if(cancelPendingInput(stage,[&](){pinned=false;})||!pinned||stage!=4)return false;
  unsigned discarded=0;if(discardOutput(stage,[&](){++discarded;})||discarded)return false;
  pinned=false;stage=5;
  if(!discardOutput(stage,[&](){++discarded;})||discarded!=1||stage!=0)return false;
  stage=2;if(cancelPendingInput(stage,[&](){pinned=false;})||stage!=2)return false;
  return true;
}
}
