// SPDX-License-Identifier: GPL-3.0-or-later
#include "decode_capture.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <cstring>

namespace DecodeCapture {
namespace {
constexpr uint32_t Capacity=3072;
static portMUX_TYPE mux=portMUX_INITIALIZER_UNLOCKED;
static uint8_t *storage=nullptr;
static unsigned readers=0;
static Status live;
static void complete(bool aborted){live.recording=false;live.aborted=aborted;live.ready=live.records!=0;}
static void expire(){if(live.recording&&uint32_t(millis()-live.startedAt)>live.requestedMs+2500)complete(true);}
}
const char *arm(unsigned seconds,uint32_t generation,uint64_t frequency){
  if(!generation||!frequency||seconds<1||seconds>20)return "Use1..20 seconds with an active selected channel";
  portENTER_CRITICAL(&mux);expire();
  if(live.recording||live.preparing||readers){portEXIT_CRITICAL(&mux);return "Capture is busy";}
  live.preparing=true;const bool allocate=!storage;portEXIT_CRITICAL(&mux);
  auto *memory=allocate?static_cast<uint8_t*>(heap_caps_malloc(size_t(Capacity)*RecordBytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)):nullptr;
  portENTER_CRITICAL(&mux);
  if(allocate&&!memory){live.preparing=false;portEXIT_CRITICAL(&mux);return "Capture memory unavailable";}
  if(allocate)storage=memory;
  live=Status{};live.generation=generation;live.frequencyHz=frequency;live.requestedMs=seconds*1000;live.target=(seconds*32000+223)/224;live.startedAt=millis();live.recording=true;
  portEXIT_CRITICAL(&mux);return nullptr;
}
void append(const uint8_t *packet,size_t bytes,uint32_t generation){
  if(!packet||bytes!=RecordBytes)return;
  portENTER_CRITICAL(&mux);expire();
  if(live.recording){
    if(generation==live.generation){memcpy(storage+size_t(live.records)*RecordBytes,packet,RecordBytes);if(++live.records>=live.target||live.records>=Capacity)complete(false);}
  }
  portEXIT_CRITICAL(&mux);
}
void finish(bool aborted,uint32_t generation){portENTER_CRITICAL(&mux);if(live.recording&&(!generation||generation==live.generation))complete(aborted);portEXIT_CRITICAL(&mux);}
Status status(){portENTER_CRITICAL(&mux);expire();const auto value=live;portEXIT_CRITICAL(&mux);return value;}
bool acquire(View &view){
  if(view.data)return false;
  portENTER_CRITICAL(&mux);expire();
  const bool ready=storage&&live.ready&&!live.recording&&!live.preparing;
  if(ready){++readers;view.data=storage;view.bytes=size_t(live.records)*RecordBytes;view.status=live;}
  portEXIT_CRITICAL(&mux);return ready;
}
void release(View &view){portENTER_CRITICAL(&mux);if(view.data&&readers)--readers;view=View{};portEXIT_CRITICAL(&mux);}
bool clear(){
  portENTER_CRITICAL(&mux);expire();
  if(readers||live.recording||live.preparing){portEXIT_CRITICAL(&mux);return false;}
  auto *memory=storage;storage=nullptr;live=Status{};portEXIT_CRITICAL(&mux);heap_caps_free(memory);return true;
}
void encodeHeader(const Status &s,uint8_t (&out)[HeaderBytes]){
  memset(out,0,sizeof(out));auto put=[&](unsigned at,uint32_t v){for(unsigned n=0;n<4;++n)out[at+n]=uint8_t(v>>(n*8));};
  put(0,0x31434652);put(4,1);put(8,RecordBytes);put(12,s.records);put(16,s.generation);put(20,32000);put(24,uint32_t(s.frequencyHz));put(28,uint32_t(s.frequencyHz>>32));put(32,s.aborted?1:0);put(36,s.startedAt);put(40,s.requestedMs);
}
}
