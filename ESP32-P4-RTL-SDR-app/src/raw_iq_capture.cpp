// SPDX-License-Identifier: GPL-3.0-or-later
#include "raw_iq_capture.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace RawIqCapture {
namespace {
static portMUX_TYPE mux=portMUX_INITIALIZER_UNLOCKED;
static std::atomic<uint32_t> enabled{0};
static Status live;
static uint8_t *storage=nullptr;
static size_t capacity=0,writeAt=0,history=0,firstAt=0;
static unsigned readers=0;
static uint32_t generation=0;
static bool haveInput=false;
static uint64_t nextInput=0;
static void reason(const char *text){size_t i=0;for(;i<sizeof(live.reason)-1&&text&&text[i];++i)live.reason[i]=text[i];live.reason[i]=0;}
static bool recording(){return live.phase==Phase::Armed||live.phase==Phase::Recording;}
static void finish(Phase phase,const char *why,uint32_t now){enabled.store(0,std::memory_order_release);live.phase=phase;live.completedAtMs=now;reason(why);}
static void expire(uint32_t now){
  // A caller can sample its clock before a concurrent HTTP arm obtains mux.
  // Treat a slightly older observation as zero elapsed, not a UINT32 timeout.
  const int32_t elapsed=int32_t(now-live.armedAtMs);
  if(recording()&&elapsed>=0&&uint32_t(elapsed)>=live.request.timeoutMs)finish(Phase::Aborted,"Trigger/capture timed out",now);
}
static void append(const uint8_t *iq,size_t samples){
  const size_t first=std::min(samples,capacity-writeAt);memcpy(storage+writeAt*2,iq,first*2);
  if(samples>first)memcpy(storage,iq+first*2,(samples-first)*2);
  writeAt=(writeAt+samples)%capacity;
}
}
const char *phaseName(Phase phase){switch(phase){case Phase::Idle:return "idle";case Phase::Preparing:return "preparing";case Phase::Armed:return "armed";case Phase::Recording:return "recording";case Phase::Complete:return "complete";case Phase::Aborted:return "aborted";}return "invalid";}
bool active(){return enabled.load(std::memory_order_acquire);}
uint32_t token(){return enabled.load(std::memory_order_acquire);}
const char *arm(const Request &request,const RxConfig &cfg,uint32_t rate,uint32_t now){
  if(!Sources::rtl(cfg.source)||Sources::sweeping(cfg)||!rate||rate!=Sources::rate(cfg))return "Choose continuous Nooelec reception";
  if(rate>MaxRate)return "I/Q recording needs 1.6 MHz or narrower";
  if(request.durationMs<10||request.durationMs>MaxDurationMs||request.pretriggerMs>MaxPretriggerMs||request.pretriggerMs>=request.durationMs||request.timeoutMs<1000||request.timeoutMs>120000||(!request.immediate&&(!std::isfinite(request.triggerDb)||request.triggerDb< -120||request.triggerDb>0)))return "Invalid bounded capture settings";
  const size_t samples=uint64_t(rate)*request.durationMs/1000;
  if(!samples||samples*2>MaxBytes)return "Capture exceeds memory limit";
  portENTER_CRITICAL(&mux);
  if(recording()||live.phase==Phase::Preparing||readers){portEXIT_CRITICAL(&mux);return "Capture is busy or being downloaded";}
  const auto previousPhase=live.phase;live.phase=Phase::Preparing;portEXIT_CRITICAL(&mux);
  // Allocation/free never run in an interrupt-disabled critical section.
  auto *memory=static_cast<uint8_t*>(heap_caps_malloc(samples*2,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  portENTER_CRITICAL(&mux);
  if(!memory){live.phase=previousPhase;portEXIT_CRITICAL(&mux);return "Capture PSRAM unavailable";}
  auto *old=storage;storage=memory;capacity=samples;writeAt=history=firstAt=0;haveInput=false;nextInput=0;
  live=Status{};live.phase=Phase::Armed;live.request=request;live.generation=++generation;if(!live.generation)live.generation=++generation;
  live.receiverRevision=cfg.revision;live.source=cfg.source;live.gain=cfg.gain;live.ifGain=cfg.ifGain;live.rtlAgc=cfg.rtlAgc;live.fft=cfg.fftSize;live.span=cfg.span;live.rate=rate;
  live.nominalCenterHz=cfg.center;live.rfCenterHz=cfg.center+rate/16;live.hardwareCenterHz=Sources::hardwareCenter(cfg)+rate/16;
  live.targetSamples=uint32_t(samples);live.armedAtMs=now;reason(request.immediate?"Waiting for first sample block":"Waiting for FFT peak trigger");enabled.store(live.generation,std::memory_order_release);
  portEXIT_CRITICAL(&mux);heap_caps_free(old);return nullptr;
}
void tick(uint32_t now){if(!active())return;portENTER_CRITICAL(&mux);expire(now);portEXIT_CRITICAL(&mux);}
void abort(const char *why){if(!active())return;portENTER_CRITICAL(&mux);if(recording())finish(Phase::Aborted,why,millis());portEXIT_CRITICAL(&mux);}
bool cancel(){portENTER_CRITICAL(&mux);const bool was=recording();if(was)finish(Phase::Aborted,"Cancelled",millis());portEXIT_CRITICAL(&mux);return was;}
bool clear(){
  portENTER_CRITICAL(&mux);if(recording()||live.phase==Phase::Preparing||readers){portEXIT_CRITICAL(&mux);return false;}
  auto *old=storage;storage=nullptr;capacity=writeAt=history=firstAt=0;live=Status{};portEXIT_CRITICAL(&mux);heap_caps_free(old);return true;
}
Status status(uint32_t now){portENTER_CRITICAL(&mux);expire(now);const auto value=live;portEXIT_CRITICAL(&mux);return value;}
void ingest(const uint8_t *iq,size_t samples,const RxConfig &cfg,uint32_t rate,uint64_t firstSample,uint64_t dropped,bool gap,float peakDb,uint32_t at,uint32_t requiredGeneration){
  if(!active())return;
  portENTER_CRITICAL(&mux);
  if(!requiredGeneration||requiredGeneration!=live.generation){portEXIT_CRITICAL(&mux);return;}
  expire(at);
  if(!recording()){portEXIT_CRITICAL(&mux);return;}
  if(!iq||!samples||samples>4096||rate!=live.rate||cfg.revision!=live.receiverRevision||cfg.source!=live.source||cfg.center!=live.nominalCenterHz||cfg.span!=live.span||cfg.gain!=live.gain||cfg.ifGain!=live.ifGain||cfg.rtlAgc!=live.rtlAgc||cfg.fftSize!=live.fft){finish(Phase::Aborted,"Receiver configuration changed",at);portEXIT_CRITICAL(&mux);return;}
  if(gap||(haveInput&&(firstSample!=nextInput||dropped!=live.usbDropped))){finish(Phase::Aborted,"Sample gap; capture discarded",at);portEXIT_CRITICAL(&mux);return;}
  haveInput=true;nextInput=firstSample+samples;live.usbDropped=dropped;
  if(live.phase==Phase::Armed&&(live.request.immediate||(std::isfinite(peakDb)&&peakDb>=live.request.triggerDb))){
    const size_t pre=std::min(history,size_t(uint64_t(rate)*live.request.pretriggerMs/1000));
    firstAt=(writeAt+capacity-pre)%capacity;live.pretriggerSamples=uint32_t(pre);live.capturedSamples=uint32_t(pre);
    live.firstSample=firstSample-pre;live.triggerSample=firstSample;live.triggerPeakDb=std::isfinite(peakDb)?peakDb:-120;
    live.firstSampleAtMs=at-uint32_t(uint64_t(samples+pre)*1000/rate);live.triggerAtMs=at-uint32_t(uint64_t(samples)*1000/rate);
    live.phase=Phase::Recording;reason("Recording contiguous raw I/Q");
  }
  if(live.phase==Phase::Recording){
    const size_t take=std::min(samples,size_t(live.targetSamples-live.capturedSamples));append(iq,take);live.capturedSamples+=uint32_t(take);
    if(live.capturedSamples==live.targetSamples)finish(Phase::Complete,"Complete",at);
  }else{
    // At unusually narrow rates a requested recording can be shorter than one
    // FFT block. Retain only the newest capacity-sized part of that block.
    const size_t take=std::min(samples,capacity);append(iq+(samples-take)*2,take);history=std::min(capacity,history+take);
  }
  portEXIT_CRITICAL(&mux);
}
bool acquire(View &view){
  if(view.first)return false;portENTER_CRITICAL(&mux);
  const bool ready=storage&&live.phase==Phase::Complete&&live.capturedSamples==live.targetSamples;
  if(ready){++readers;const size_t first=std::min(size_t(live.capturedSamples),capacity-firstAt);view.first=storage+firstAt*2;view.firstBytes=first*2;view.second=storage;view.secondBytes=(live.capturedSamples-first)*2;view.status=live;}
  portEXIT_CRITICAL(&mux);return ready;
}
void release(View &view){portENTER_CRITICAL(&mux);if(view.first&&readers)--readers;view=View{};portEXIT_CRITICAL(&mux);}
}
