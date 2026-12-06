// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <atomic>

// Portable transaction admission shared by the firmware and loss tests.
namespace OtaPolicy {
enum class Chunk {Append,Duplicate,OutOfOrder,Invalid};
inline Chunk classify(uint32_t total,uint32_t committed,uint32_t offset,size_t bytes,uint32_t chunkBytes){
  if(!total||committed>total||!chunkBytes||offset>=total||offset%chunkBytes||
     !bytes||bytes>chunkBytes||uint64_t(offset)+bytes>total)return Chunk::Invalid;
  const uint32_t expected=(total-offset)<chunkBytes?(total-offset):chunkBytes;
  if(bytes!=expected)return Chunk::Invalid;
  if(offset==committed)return Chunk::Append;
  if(uint64_t(offset)+bytes<=committed)return Chunk::Duplicate;
  return Chunk::OutOfOrder;
}
// Durations are below 2^31 ms. A timestamp published one tick after a caller's
// clock snapshot is future activity, not 49 days of inactivity.
inline bool elapsed(uint32_t now,uint32_t then,uint32_t duration){const uint32_t age=now-then;return int32_t(age)>=0&&age>=duration;}
class ProgressLease {
  std::atomic<uint32_t> activity{0};
public:
  void feed(uint32_t now){activity.store(now?now:1,std::memory_order_release);}
  void stop(){activity.store(0,std::memory_order_release);}
  uint32_t snapshot()const{return activity.load(std::memory_order_acquire);}
  // Claim only the exact observed lease. A feed, cancellation or new session
  // between the timer's observation and this CAS invalidates that observation.
  bool claimExpired(uint32_t observed,uint32_t now,uint32_t duration){
    return observed&&elapsed(now,observed,duration)&&activity.compare_exchange_strong(observed,0,std::memory_order_acq_rel);
  }
};
inline bool hex256(const char *value){
  if(!value)return false;
  for(unsigned i=0;i<64;++i){const char c=value[i];if(!c||!((c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F')))return false;}
  return value[64]==0;
}
}
