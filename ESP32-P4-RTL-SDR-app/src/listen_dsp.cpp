// SPDX-License-Identifier: GPL-3.0-or-later
#include "listen_dsp.h"
#include "listen_dsp_core.h"
#include <Arduino.h>
#include <atomic>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

namespace ListenCore {alignas(16) DRAM_ATTR uint32_t OscillatorTable[4096];}

namespace ListenDsp {
namespace {
constexpr unsigned InputSlots=6,OutputSlots=512,AudioOutputLimit=16,MaxInputSamples=4096;
constexpr uint32_t MaxInputAgeMs=35,AudioMaxOutputAgeMs=140,DecoderMaxOutputAgeMs=4000;
struct Input {
  uint64_t carrier,center,firstInput;
  uint32_t generation,revision,rate,at,samples;
  bool gap,unknownGap;
  uint8_t iq[MaxInputSamples*2];
};
struct Output {uint32_t generation,sequence,at;uint8_t packet[PacketBytes];};
static Input *inputs=nullptr;
static Output *outputs=nullptr;
static QueueHandle_t available=nullptr,pending=nullptr;
static StaticQueue_t availableState,pendingState;
static uint8_t availableStorage[InputSlots],pendingStorage[InputSlots];
static TaskHandle_t workerTask=nullptr;
static std::atomic<bool> initialized{false},enabledFast{false};
static std::atomic<uint32_t> generationFast{0};
static portMUX_TYPE stateMux=portMUX_INITIALIZER_UNLOCKED;
static Stats stats;
static uint32_t expectedRevision=0;
static uint32_t dropWindowAt=0,dropWindowCount=0;
static bool pendingInputGap=true,pendingUnknownGap=false,outputUnknownGap=false;
static ListenCore::InputTimeline inputTimeline;
static unsigned outputHead=0,outputCount=0;
// Backing storage is shared, but longer retention must be explicitly leased
// by the current native decoder generation. Audio always starts low-latency.
static unsigned outputLimit=AudioOutputLimit;
static uint32_t maxOutputAgeMs=AudioMaxOutputAgeMs;
static uint32_t sequence=0;
// SRAM delay lines, not a large PSRAM allocation in the inner FIR loop.
static ListenCore::Channelizer channelizer;
static uint8_t building[PacketBytes];

static void reason(const char *text){
  if(!text)text="Disabled";
  size_t i=0;for(;i<sizeof(stats.reason)-1&&text[i];++i)stats.reason[i]=text[i];stats.reason[i]=0;
}
static uint32_t nextGeneration(uint32_t requested=0){
  uint32_t next=requested&&int32_t(requested-stats.generation)>0?requested:stats.generation+1;
  return next?next:1;
}
static void disableLocked(const char *message){
  enabledFast.store(false,std::memory_order_release);
  stats.enabled=stats.ready=stats.sourceValid=false;stats.generation=nextGeneration();
  generationFast.store(stats.generation,std::memory_order_release);
  outputHead=outputCount=0;stats.queuedFrames=0;pendingInputGap=true;pendingUnknownGap=outputUnknownGap=false;reason(message);
}
static void dropInputLocked(){
  // Per-slot input positions expose known local losses. A later queued block
  // need not inherit a second reset after the worker already skipped a stale
  // prefix; the first actual position discontinuity is sufficient.
  ++stats.inputDrops;
  const uint32_t now=millis();
  if(!dropWindowAt||uint32_t(now-dropWindowAt)>2000){dropWindowAt=now;dropWindowCount=0;}
  if(++dropWindowCount>20)disableLocked("Listening overloaded; use 100 kHz view");
}
static void put16(uint8_t *p,uint16_t value){p[0]=uint8_t(value);p[1]=uint8_t(value>>8);}
static void put32(uint8_t *p,uint32_t value){put16(p,uint16_t(value));put16(p+2,uint16_t(value>>16));}
static uint32_t packetFlags(const uint8_t *p){return uint32_t(p[28])|(uint32_t(p[29])<<8)|(uint32_t(p[30])<<16)|(uint32_t(p[31])<<24);}
static void discardOutputLocked(){
  const auto &front=outputs[outputHead];
  if(front.generation==stats.generation&&(packetFlags(front.packet)&HardGap))outputUnknownGap=true;
  outputHead=(outputHead+1)%OutputSlots;--outputCount;++stats.outputDrops;
}
static void header(uint8_t *p,uint32_t generation,uint32_t seq,uint32_t first,uint32_t flags,uint64_t carrier){
  put32(p,0x31494652);put16(p+4,1);put16(p+6,HeaderBytes);
  put32(p+8,generation);put32(p+12,seq);put32(p+16,OutputRate);put32(p+20,SamplesPerPacket);
  put32(p+24,first);put32(p+28,flags);put32(p+32,uint32_t(carrier));put32(p+36,uint32_t(carrier>>32));
}
static void publish(uint32_t generation,uint64_t carrier,uint32_t first,bool gap,bool hardUnknown){
  portENTER_CRITICAL(&stateMux);
  if(!stats.enabled||stats.generation!=generation){portEXIT_CRITICAL(&stateMux);return;}
  if(outputCount==outputLimit)discardOutputLocked();
  const unsigned index=(outputHead+outputCount)%OutputSlots;
  auto &out=outputs[index];out.generation=generation;out.sequence=++sequence;out.at=millis();
  header(building,generation,out.sequence,first,ListenCore::gapFlags(0,gap,hardUnknown),carrier);
  memcpy(out.packet,building,PacketBytes);++outputCount;
  stats.ready=true;stats.sourceValid=true;stats.lastOutputAt=out.at;stats.queuedFrames=outputCount;
  if(outputCount>stats.maxQueuedFrames)stats.maxQueuedFrames=outputCount;
  ++stats.packets;if(gap||hardUnknown)++stats.gaps;reason("Listening");
  portEXIT_CRITICAL(&stateMux);
}
static void IRAM_ATTR worker(void *){
  uint32_t ownedGeneration=0,ownedRate=0,sampleCounter=0;
  uint32_t pendingHardGeneration=0;
  uint64_t ownedCarrier=0,ownedCenter=0,expectedInput=0;
  unsigned collected=0,blocksSinceYield=0;bool packetGap=true,packetHard=false,resetNeeded=false;uint32_t busySince=0;
  for(;;){
    uint8_t index=0;
    if(xQueueReceive(pending,&index,0)!=pdTRUE){
      blocksSinceYield=0;busySince=0;
      if(xQueueReceive(pending,&index,portMAX_DELAY)!=pdTRUE)continue;
    }
    if(!busySince)busySince=micros();
    auto &in=inputs[index];
    const uint32_t began=micros();bool process=enabledFast.load(std::memory_order_acquire)&&generationFast.load(std::memory_order_acquire)==in.generation;
    if(process&&uint32_t(millis()-in.at)>MaxInputAgeMs){
      portENTER_CRITICAL(&stateMux);if(stats.generation==in.generation)dropInputLocked();portEXIT_CRITICAL(&stateMux);
      if(in.unknownGap)pendingHardGeneration=in.generation;
      process=false;collected=0;packetGap=true;resetNeeded=true;
    }
    if(process){
      const bool newGeneration=ownedGeneration!=in.generation;
      const bool changed=newGeneration||ownedRate!=in.rate||ownedCarrier!=in.carrier||ownedCenter!=in.center;
      if(changed||in.gap||resetNeeded||in.firstInput!=expectedInput){
        const int64_t offset=int64_t(in.carrier)-int64_t(in.center+in.rate/16);
        process=channelizer.reset(in.rate,int32_t(offset));collected=0;packetGap=true;
        // Position was reserved for every original input block, including
        // software queue losses. Keep known missing time and discarded partial
        // packets visible instead of compressing their timeline to zero.
        sampleCounter=ListenCore::outputPosition(in.firstInput,in.rate);
        packetHard=(!newGeneration&&packetHard)||in.unknownGap||pendingHardGeneration==in.generation||
                   in.firstInput%(in.rate/OutputRate)!=0;
        pendingHardGeneration=0;resetNeeded=false;
        ownedGeneration=in.generation;ownedRate=in.rate;ownedCarrier=in.carrier;ownedCenter=in.center;
      }
      uint32_t made=0;
      for(unsigned n=0;process&&n<in.samples;++n){
        if(!(n&127)&&(!enabledFast.load(std::memory_order_relaxed)||generationFast.load(std::memory_order_relaxed)!=in.generation))break;
        int16_t i,q;if(!channelizer.push(in.iq[n*2],in.iq[n*2+1],i,q))continue;
        put16(building+HeaderBytes+collected*4,uint16_t(i));put16(building+HeaderBytes+collected*4+2,uint16_t(q));
        ++collected;++sampleCounter;++made;
        if(collected==SamplesPerPacket){publish(in.generation,in.carrier,sampleCounter-SamplesPerPacket,packetGap,packetHard);collected=0;packetGap=packetHard=false;}
      }
      expectedInput=in.firstInput+in.samples;
      const uint32_t elapsed=micros()-began;
      portENTER_CRITICAL(&stateMux);
      if(stats.generation==in.generation){stats.samples+=made;stats.processUs+=elapsed;if(elapsed>stats.maxProcessUs)stats.maxProcessUs=elapsed;}
      portEXIT_CRITICAL(&stateMux);
    }
    xQueueSend(available,&index,0);
    // A continuously populated queue must not starve IDLE0/watchdog. Ordinary
    // queue waits reset this budget; high-rate processing yields after4blocks
    // or8ms of uninterrupted work, never once per2ms IQ block.
    if(++blocksSinceYield>=4||uint32_t(micros()-busySince)>=8000){vTaskDelay(1);blocksSinceYield=0;busySince=0;}
  }
}
}

bool begin(){
  if(initialized.load(std::memory_order_acquire))return true;
  for(unsigned i=0;i<4096;++i)ListenCore::OscillatorTable[i]=ListenCore::packedOscillatorPoint(i);
  inputs=static_cast<Input*>(heap_caps_calloc(InputSlots,sizeof(Input),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  outputs=static_cast<Output*>(heap_caps_calloc(OutputSlots,sizeof(Output),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  if(inputs&&outputs){
    available=xQueueCreateStatic(InputSlots,sizeof(uint8_t),availableStorage,&availableState);
    pending=xQueueCreateStatic(InputSlots,sizeof(uint8_t),pendingStorage,&pendingState);
    if(available&&pending){
      for(uint8_t i=0;i<InputSlots;++i)xQueueSend(available,&i,0);
      if(xTaskCreatePinnedToCore(worker,"listen-ddc",4096,nullptr,5,&workerTask,0)==pdPASS){initialized.store(true,std::memory_order_release);return true;}
    }
  }
  if(available)vQueueDelete(available);if(pending)vQueueDelete(pending);available=pending=nullptr;
  if(inputs)heap_caps_free(inputs);if(outputs)heap_caps_free(outputs);inputs=nullptr;outputs=nullptr;
  portENTER_CRITICAL(&stateMux);disableLocked("Listening allocation failed");portEXIT_CRITICAL(&stateMux);return false;
}
bool active(){return enabledFast.load(std::memory_order_relaxed);}
bool generationCurrent(uint32_t generation){
  portENTER_CRITICAL(&stateMux);
  const bool current=stats.enabled&&stats.sourceValid&&stats.generation==generation;
  portEXIT_CRITICAL(&stateMux);return current;
}
bool configure(bool enabled,uint64_t carrierHz,uint32_t generation,uint32_t receiverRevision,int source){
  portENTER_CRITICAL(&stateMux);
  enabledFast.store(false,std::memory_order_release);
  stats.generation=nextGeneration(generation);generationFast.store(stats.generation,std::memory_order_release);
  stats.frequencyHz=carrierHz;expectedRevision=receiverRevision;stats.receiverRevision=receiverRevision;
  stats.enabled=stats.ready=stats.sourceValid=false;stats.inputRate=0;
  stats.packets=stats.samples=stats.inputDrops=stats.outputDrops=stats.gaps=0;
  stats.lastInputAt=stats.lastOutputAt=stats.queuedFrames=stats.inputQueued=0;
  stats.maxProcessUs=stats.processUs=stats.maxInputQueued=stats.maxQueuedFrames=0;
  outputHead=outputCount=0;pendingInputGap=true;pendingUnknownGap=outputUnknownGap=false;inputTimeline.reset();
  outputLimit=AudioOutputLimit;maxOutputAgeMs=AudioMaxOutputAgeMs;
  dropWindowAt=dropWindowCount=0;
  const bool valid=!enabled||(initialized.load(std::memory_order_acquire)&&Sources::rtl(source)&&Sources::validCenter(source,carrierHz));
  if(enabled&&valid){stats.enabled=true;reason("Waiting for I/Q");enabledFast.store(true,std::memory_order_release);}
  else reason(!enabled?"Disabled":!initialized.load()?"Listening unavailable":"Invalid listening frequency");
  portEXIT_CRITICAL(&stateMux);return valid;
}
bool enableDecoderRetention(uint32_t requiredGeneration){
  portENTER_CRITICAL(&stateMux);
  const bool owned=requiredGeneration&&stats.enabled&&stats.generation==requiredGeneration;
  if(owned){outputLimit=OutputSlots;maxOutputAgeMs=DecoderMaxOutputAgeMs;}
  portEXIT_CRITICAL(&stateMux);return owned;
}
void invalidate(const char *message){
  portENTER_CRITICAL(&stateMux);disableLocked(message);portEXIT_CRITICAL(&stateMux);
}
bool invalidateIfGeneration(uint32_t expected,const char *message){
  portENTER_CRITICAL(&stateMux);
  const bool owned=expected&&stats.enabled&&stats.generation==expected;
  if(owned)disableLocked(message);
  portEXIT_CRITICAL(&stateMux);return owned;
}
void ingest(const uint8_t *iq,size_t complexSamples,const RxConfig &cfg,uint32_t actualRate,bool gap){
  if(!enabledFast.load(std::memory_order_relaxed))return;
  if(!iq||!complexSamples)return;
  uint32_t generation=0;uint64_t carrier=0,firstInput=0;
  portENTER_CRITICAL(&stateMux);
  if(!stats.enabled){portEXIT_CRITICAL(&stateMux);return;}
  const char *invalid=nullptr;
  const uint64_t half=cfg.span/2,lo=cfg.center+actualRate/16;
  if(!Sources::rtl(cfg.source)||Sources::sweeping(cfg))invalid="Continuous Nooelec required";
  else if(expectedRevision&&cfg.revision!=expectedRevision)invalid="Receiver configuration changed";
  else if(!ListenCore::validRate(actualRate))invalid="Unsupported I/Q sample rate";
  else if(stats.frequencyHz+half<cfg.center||stats.frequencyHz>cfg.center+half)invalid="Outside displayed spectrum";
  else if(stats.frequencyHz+actualRate/2<lo+12500||stats.frequencyHz+12500>lo+actualRate/2)invalid="Channel outside capture bandwidth";
  if(invalid){disableLocked(invalid);portEXIT_CRITICAL(&stateMux);return;}
  firstInput=inputTimeline.reserve(uint32_t(complexSamples));pendingUnknownGap|=gap;
  if(complexSamples>MaxInputSamples){dropInputLocked();portEXIT_CRITICAL(&stateMux);return;}
  generation=stats.generation;carrier=stats.frequencyHz;stats.sourceValid=true;stats.inputRate=actualRate;stats.receiverRevision=cfg.revision;stats.lastInputAt=millis();
  portEXIT_CRITICAL(&stateMux);
  uint8_t index;
  if(xQueueReceive(available,&index,0)!=pdTRUE){portENTER_CRITICAL(&stateMux);if(stats.generation==generation)dropInputLocked();portEXIT_CRITICAL(&stateMux);return;}
  auto &slot=inputs[index];slot.generation=generation;slot.carrier=carrier;slot.center=cfg.center;slot.firstInput=firstInput;slot.rate=actualRate;slot.revision=cfg.revision;slot.at=millis();slot.samples=complexSamples;
  memcpy(slot.iq,iq,complexSamples*2);
  portENTER_CRITICAL(&stateMux);slot.gap=pendingInputGap||pendingUnknownGap;slot.unknownGap=pendingUnknownGap;if(stats.generation==generation){pendingInputGap=false;pendingUnknownGap=false;}portEXIT_CRITICAL(&stateMux);
  if(xQueueSend(pending,&index,0)!=pdTRUE){xQueueSend(available,&index,0);portENTER_CRITICAL(&stateMux);if(stats.generation==generation){pendingUnknownGap|=slot.unknownGap;dropInputLocked();}portEXIT_CRITICAL(&stateMux);return;}
  const uint32_t queued=uxQueueMessagesWaiting(pending);portENTER_CRITICAL(&stateMux);if(stats.generation==generation&&queued>stats.maxInputQueued)stats.maxInputQueued=queued;portEXIT_CRITICAL(&stateMux);
}
size_t copyFrame(uint8_t *destination,size_t capacity,uint32_t &cursor,uint32_t requiredGeneration){
  if(!destination||capacity<PacketBytes||!enabledFast.load(std::memory_order_acquire))return 0;
  portENTER_CRITICAL(&stateMux);
  // A retiring device decoder must not consume a fresh browser-audio packet
  // if ownership changes between its fast-path check and this queue lock.
  if(!stats.enabled||(requiredGeneration&&requiredGeneration!=stats.generation)){portEXIT_CRITICAL(&stateMux);return 0;}
  bool skipped=false;const uint32_t now=millis();
  while(outputCount){const auto &front=outputs[outputHead];
    if(front.generation==stats.generation&&uint32_t(now-front.at)<=maxOutputAgeMs)break;
    discardOutputLocked();skipped=true;
  }
  if(!outputCount){stats.queuedFrames=0;portEXIT_CRITICAL(&stateMux);return 0;}
  const auto &front=outputs[outputHead];memcpy(destination,front.packet,PacketBytes);
  if(skipped||outputUnknownGap||front.sequence!=uint32_t(cursor+1)){
    const uint32_t flags=packetFlags(front.packet);
    put32(destination+28,ListenCore::gapFlags(flags,true,outputUnknownGap));if(!(flags&Gap))++stats.gaps;
  }
  outputUnknownGap=false;
  cursor=front.sequence;outputHead=(outputHead+1)%OutputSlots;--outputCount;stats.queuedFrames=outputCount;
  portEXIT_CRITICAL(&stateMux);return PacketBytes;
}
Stats snapshot(){
  portENTER_CRITICAL(&stateMux);Stats value=stats;value.queuedFrames=outputCount;portEXIT_CRITICAL(&stateMux);
  if(initialized.load(std::memory_order_acquire))value.inputQueued=uxQueueMessagesWaiting(pending);
  return value;
}
}
