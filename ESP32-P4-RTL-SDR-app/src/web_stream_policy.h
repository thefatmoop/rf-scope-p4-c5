// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

// Pure selection/credit policy. The HTTP owner supplies a stable ring snapshot
// under its mutex; no sockets, allocation, or display state are involved here.
namespace WebStreamPolicy {
constexpr unsigned PacketRows=3,HistoryRows=2,MaxPending=180,MaxBins=4096;
constexpr uint32_t MaxHistoryAgeMs=3000,MinPacketPeriodMs=16;
constexpr uint32_t PublicationRate=30;
// The receiver is the sole writer. Keep fractional slots across genuine source
// arrivals so a 16 ms source publishes 30 rows/s rather than one every 48 ms.
class PublicationClock {
  static constexpr uint32_t RowsPerSecond=PublicationRate, Scale=1000;
  static constexpr uint32_t MillisecondBias=RowsPerSecond-1;
  uint32_t lastAt=0, phase=0;
  bool started=false;
public:
  constexpr void reset(){started=false;}
  constexpr bool due(uint32_t at){
    const uint32_t elapsed=at-lastAt;
    lastAt=at;
    if(!started || elapsed>=(2*Scale+RowsPerSecond-1)/RowsPerSecond){
      started=true;
      phase=MillisecondBias; // row.at is truncated to whole milliseconds.
      return true;
    }
    phase+=elapsed*RowsPerSecond;
    if(phase<Scale)return false;
    // A late source provides one current row. Never save an overdue slot.
    phase=phase>=2*Scale?MillisecondBias:phase-Scale;
    return true;
  }
};
enum RowFlag:uint16_t {Gap=1,Live=2,History=4};
struct Selection {
  uint32_t sequence[PacketRows]{};
  uint16_t roles[PacketRows]{};
  unsigned count=0,historyCount=0;
  uint32_t cursor=0,skipped=0;
};
constexpr bool due(uint32_t now,uint32_t last,bool sent){
  return !sent||uint32_t(now-last)>=MinPacketPeriodMs;
}
constexpr unsigned creditMessage(const uint8_t *data,size_t size){
  return size>=4&&data[0]=='n'&&data[1]=='e'&&data[2]=='x'&&data[3]=='t'?
    (size==4?1:size==6&&data[4]==' '&&data[5]>='1'&&data[5]<='8'?unsigned(data[5]-'0'):0):0;
}
template<class Frame> constexpr bool sameConfig(const Frame &a,const Frame &b){
  return a.epoch==b.epoch&&a.revision==b.revision&&a.center==b.center&&
    a.span==b.span&&a.rate==b.rate&&a.fft==b.fft&&a.bins==b.bins;
}
template<class Lookup>
constexpr Selection select(uint32_t written,uint32_t cursor,uint32_t lastLive,
                           bool liveSent,Lookup lookup,bool interactiveTcp=false){
  Selection out{};out.cursor=cursor;
  const auto &newest=lookup(written);
  if(newest.sequence!=written||!newest.bins||newest.bins>MaxBins)return out;
  const uint32_t pending=written-cursor;
  if(!pending&&liveSent&&lastLive==written)return out;
  // Sending two old rows plus a separate live row after Wi-Fi has fallen
  // behind can consume three times the bandwidth of sending the current row.
  // Keep short bursts of real history; beyond 300 ms resume at a genuine
  // current sample and explicitly tell the browser where history was lost.
  if(interactiveTcp && pending>PacketRows){
    const auto &first=lookup(cursor+1);
    if(pending>MaxPending||first.sequence!=cursor+1||uint32_t(newest.at-first.at)>300){
      out.sequence[0]=written;out.roles[0]=History|Live;out.count=out.historyCount=1;
      out.cursor=written;out.skipped=pending-1;return out;
    }
  }
  const uint32_t retained=pending<MaxPending?pending:MaxPending;
  const uint32_t start=written-retained+1;
  // Iterate by a bounded count, rather than seq<=written: sequence zero is a
  // valid row when the 32-bit sequence counter wraps.
  for(uint32_t i=0;i<retained&&out.historyCount<HistoryRows;++i){
    const uint32_t seq=start+i;const auto &frame=lookup(seq);
    if(frame.sequence!=seq||uint32_t(newest.at-frame.at)>MaxHistoryAgeMs||
       !sameConfig(frame,newest))continue;
    out.sequence[out.count]=seq;out.roles[out.count]=History;
    ++out.count;++out.historyCount;out.cursor=seq;
  }
  if(out.historyCount)out.skipped=uint32_t(out.cursor-cursor)-out.historyCount;
  if(out.count&&out.sequence[out.count-1]==written)out.roles[out.count-1]|=Live;
  else{out.sequence[out.count]=written;out.roles[out.count]=Live;++out.count;}
  return out;
}
}
