// SPDX-License-Identifier: GPL-3.0-or-later
#include "decode_adsb.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#ifdef DECODE_ADSB_HOST_TEST
#include <cstdlib>
#include <mutex>
extern uint32_t decodeAdsbTestMillis();
extern uint32_t decodeAdsbTestMicros();
#else
#include <Arduino.h>
#include <esp_heap_caps.h>
#endif

namespace DecodeAdsb {
void CandidateExtractor::reset(uint64_t firstSample){
  next_=first_=uint32_t(firstSample);pending_=false;noiseQ8_=0;noiseStarted_=false;
  // Preserve the per-second budget across USB gaps. A noisy/lossy USB source
  // must not obtain a fresh1024 checks/20 records each time it drops samples.
}
uint32_t CandidateExtractor::integrate(uint32_t base,uint32_t start,uint32_t length) const{
  uint32_t total=0;
  while(length){const uint32_t part=std::min(length,1024-(start&1023));
    total+=uint32_t(at(base+(start>>10)))*part;start+=part;length-=part;}
  return total;
}
bool CandidateExtractor::preamble(uint32_t base) const{
  // 2.048 samples/us, half-us pulses at0,1,3.5,4.5us. Q10 intervals retain
  // the actual RTL rate rather than silently treating it as2.000 MS/s. This
  // refinement runs only after the cheap four-pulse/quiet gate passes.
  constexpr uint32_t half=1049; // round(0.5us*2.048MS/s*1024)
  constexpr uint32_t pulse[]={0,2097,7340,9437};
  for(uint32_t phase=0;phase<1024;phase+=128){
    uint32_t high=0,minimum=UINT32_MAX;
    for(uint32_t t:pulse){const uint32_t p=integrate(base,phase+t,half);high+=p;minimum=std::min(minimum,p);}
    const uint32_t low=integrate(base,phase+half,half)+integrate(base,phase+3146,4194)+
                       integrate(base,phase+8389,half)+integrate(base,phase+10486,6291);
    // Average of each of the four pulses must exceed the average quiet
    // intervals; reject a single large spike/constant carrier/noise floor.
    if(uint64_t(high)*3>uint64_t(low)*2+uint64_t(2)*half*12&&
       uint64_t(minimum)*6>uint64_t(low)+uint64_t(1)*half*6)return true;
  }
  return false;
}
bool CandidateExtractor::canScan(uint32_t now){
  if(!windowStarted_||uint32_t(now-windowAt_)>=1000){windowAt_=now;windowChecks_=windowCandidates_=0;windowStarted_=true;}
  return pending_||(windowCandidates_<CandidateLimit&&windowChecks_<CheckLimit);
}
bool CandidateExtractor::pushPower(uint16_t power,uint32_t now){
  canScan(now);
  if(!noiseStarted_){noiseQ8_=uint32_t(power)<<8;noiseStarted_=true;}
  else noiseQ8_+=uint32_t(power)-(noiseQ8_>>8);
  ring_[unsigned(next_)&511]=power;++next_;
  if(pending_){
    if(uint32_t(next_-pendingFirst_)>=SamplesPerFrame){
      frameFirst_=pendingFirst_;
      for(unsigned i=0;i<SamplesPerFrame;++i)frame_[i]=at(frameFirst_+i);
      pending_=false;return true;
    }
    return false;
  }
  if(next_-first_<24)return false;
  const uint32_t base=next_-18;
  const uint32_t quiet=std::max((uint32_t(at(base+4))+at(base+5)+at(base+12)+at(base+13)+at(base+14)+at(base+15))/6,noiseQ8_>>8);
  const uint32_t minimum=std::min({std::max(at(base),at(base+1)),std::max(at(base+2),at(base+3)),
                                  std::max(at(base+7),at(base+8)),std::max(at(base+9),at(base+10))});
  // Four separated pulses still need6dB over the quiet/running-noise mean.
  // The additive margin is only two1-LSB I/Q squares, not an uncalibrated
  // ~10-ADC-count absolute sensitivity floor. Relative SNR admission is intact.
  if(minimum<=quiet*4+2)return false;
  if(windowCandidates_>=CandidateLimit||windowChecks_>=CheckLimit){++throttled_;return false;}
  ++windowChecks_;++checks_;
  if(!preamble(base))return false;
  ++windowCandidates_;pendingFirst_=base-4;pending_=true;return false;
}

namespace {
struct Output {uint32_t at,generation;uint8_t bytes[FrameBytes];};
struct RawInput {uint32_t generation,revision,at,center,first,count;bool hardGap;alignas(16) uint8_t iq[MaxInputSamples*2];};
static Output *outputs=nullptr;
static RawInput *inputs=nullptr;
// Single receiver producer / single native decode consumer. Configure never
// rewinds queue cursors: a canceled consumer cannot free a new owner's slot.
static std::atomic<uint32_t> rawHead{0},rawTail{0};
static std::atomic<bool> initialized{false},enabledFast{false};
static std::atomic<uint32_t> generationFast{0};
#ifdef DECODE_ADSB_HOST_TEST
static std::mutex mux;
struct Lock {Lock(){mux.lock();}~Lock(){mux.unlock();}};
static uint32_t nowMs(){return decodeAdsbTestMillis();}
static uint32_t nowUs(){return decodeAdsbTestMicros();}
#else
static portMUX_TYPE mux=portMUX_INITIALIZER_UNLOCKED;
struct Lock {Lock(){portENTER_CRITICAL(&mux);}~Lock(){portEXIT_CRITICAL(&mux);}};
static uint32_t nowMs(){return millis();}
static uint32_t nowUs(){return micros();}
#endif
static Stats stats;
static uint32_t expectedRevision=0,outputHead=0,outputCount=0,sequence=0;
static uint32_t ownedGeneration=0,ownedRevision=0,ownedCenter=0;
static uint32_t producerGeneration=0,inputCounter=0,expectedInput=0;
static uint32_t progressTail=0,progressGeneration=0,rawOffset=0;
static bool producerHardGap=false;
static uint32_t scanWindowAt=0,scanSpentUs=0;static bool scanWindowStarted=false;
static bool pendingGap=true,pendingHard=false;
static CandidateExtractor extractor;
static void reason(const char *text){std::strncpy(stats.reason,text?text:"Disabled",sizeof(stats.reason)-1);stats.reason[sizeof(stats.reason)-1]=0;}
static uint32_t nextGeneration(uint32_t requested=0){
  const uint32_t next=requested&&int32_t(requested-stats.generation)>0?requested:stats.generation+1;return next?next:1;
}
static void disableLocked(const char *text){
  enabledFast.store(false,std::memory_order_release);stats.enabled=stats.ready=stats.sourceValid=false;
  stats.generation=nextGeneration();generationFast.store(stats.generation,std::memory_order_release);
  outputHead=outputCount=stats.queuedFrames=0;reason(text);
}
static void put16(uint8_t *p,uint16_t v){p[0]=uint8_t(v);p[1]=uint8_t(v>>8);}
static void put32(uint8_t *p,uint32_t v){put16(p,uint16_t(v));put16(p+2,uint16_t(v>>16));}
static uint32_t get32(const uint8_t *p){return uint32_t(p[0])|(uint32_t(p[1])<<8)|(uint32_t(p[2])<<16)|(uint32_t(p[3])<<24);}
static void publish(uint32_t generation,uint32_t center,uint32_t revision,uint32_t now){
  // Only568 bytes are copied under the mux, never the sample-by-sample scan.
  Lock lock;if(!stats.enabled||generation!=stats.generation)return;
  if(outputCount==OutputSlots){outputHead=(outputHead+1)%OutputSlots;--outputCount;++stats.outputDrops;}
  auto &out=outputs[(outputHead+outputCount)%OutputSlots];out.at=now;out.generation=generation;
  auto *p=out.bytes;put32(p,0x31414652);put16(p+4,1);put16(p+6,HeaderBytes);
  put32(p+8,generation);put32(p+12,++sequence);put32(p+16,InputRate);put32(p+20,SamplesPerFrame);
  put32(p+24,uint32_t(extractor.firstSample()));put32(p+28,(pendingGap?Gap:0)|(pendingHard?HardGap:0));
  put32(p+32,center);put32(p+36,revision);
  for(unsigned i=0;i<SamplesPerFrame;++i)put16(p+HeaderBytes+i*2,extractor.power()[i]);
  pendingGap=pendingHard=false;++outputCount;++stats.candidates;stats.ready=stats.sourceValid=true;
  stats.lastOutputAt=now;stats.queuedFrames=outputCount;reason("ADS-B candidates / native decoder");
}
static void pumpRaw(uint32_t generation){
  // Discard at most eight previous-generation slots, then handle one current
  // block. All per-sample work runs on the existing low-priority decode task.
  for(unsigned skipped=0;skipped<InputSlots;++skipped){
    const uint32_t tail=rawTail.load(std::memory_order_relaxed);
    if(tail==rawHead.load(std::memory_order_acquire))return;
    const auto &in=inputs[tail&(InputSlots-1)];
    {Lock lock;if(!stats.enabled||stats.generation!=generation)return;
      if(in.generation!=generation){rawOffset=0;progressGeneration=0;stats.inputOffset=0;rawTail.store(tail+1,std::memory_order_release);continue;}}
    if(progressTail!=tail||progressGeneration!=generation){progressTail=tail;progressGeneration=generation;rawOffset=0;}
    const uint32_t now=nowMs(),began=nowUs();
    if(!scanWindowStarted||uint32_t(began-scanWindowAt)>=ScanWindowUs){scanWindowStarted=true;scanWindowAt=began;scanSpentUs=0;}
    if(ownedGeneration!=generation||ownedRevision!=in.revision||ownedCenter!=in.center){
      ownedGeneration=generation;ownedRevision=in.revision;ownedCenter=in.center;expectedInput=in.first;
      extractor.reset(in.first);pendingGap=true;pendingHard=false;
    }
    const uint32_t sliceFirst=in.first+rawOffset;
    const bool gap=(rawOffset==0&&in.hardGap)||sliceFirst!=expectedInput;
    if(gap){extractor.reset(sliceFirst);pendingGap=true;pendingHard|=in.hardGap;}
    const bool budget=scanSpentUs>=ScanWindowBudgetUs||!extractor.canScan(now);
    const bool stale=uint32_t(now-in.at)>MaxRawAgeMs;
    const uint32_t checksBefore=extractor.checks(),throttledBefore=extractor.throttled();
    const uint32_t startingOffset=rawOffset;uint32_t offset=startingOffset;
    if(!budget&&!stale)for(;offset<in.count;++offset){
      if(!((offset-startingOffset)&255)){
        if(!enabledFast.load(std::memory_order_relaxed)||generationFast.load(std::memory_order_relaxed)!=generation)break;
        if(uint32_t(nowUs()-began)>=ScanBlockBudgetUs)break;
      }
      const int i=int(in.iq[offset*2])-128,q=int(in.iq[offset*2+1])-128;
      if(extractor.pushPower(uint16_t(i*i+q*q),now))publish(generation,in.center,in.revision,now);
    }
    const uint32_t processed=offset-startingOffset;
    const bool discard=budget||stale,finished=offset==in.count;
    expectedInput=in.first+(discard?in.count:offset);
    // A2ms pump boundary is a yield, not a sample gap. Keep the same raw slot
    // and extractor history so even a264-sample burst can cross256-sample
    // scheduling slices. Only real skips invalidate an incomplete candidate.
    if(discard){extractor.reset(expectedInput);pendingGap=true;pendingHard|=in.hardGap;}
    const uint32_t elapsed=nowUs()-began;
    scanSpentUs+=std::min(elapsed,ScanWindowUs);
    {Lock lock;
      if(!stats.enabled||stats.generation!=generation)return;
      stats.samples+=processed;stats.preambleChecks+=extractor.checks()-checksBefore;stats.throttled+=extractor.throttled()-throttledBefore;
      stats.processUs+=elapsed;stats.maxProcessUs=std::max(stats.maxProcessUs,elapsed);if(gap)++stats.gaps;
      if(discard){++stats.inputDrops;stats.skippedSamples+=in.count-offset;if(budget)++stats.budgetDrops;}
      // This recheck is deliberately under the same lock as configure: an
      // old-generation consumer must not dequeue the new owner's raw input.
      if(finished||discard){rawOffset=0;progressGeneration=0;stats.inputOffset=0;rawTail.store(tail+1,std::memory_order_release);}
      else{rawOffset=offset;stats.inputOffset=offset;++stats.partialPumps;}
    }
    return;
  }
}
}
bool begin(){
  if(initialized.load(std::memory_order_acquire))return true;
#ifdef DECODE_ADSB_HOST_TEST
  auto *pool=static_cast<Output*>(std::calloc(OutputSlots,sizeof(Output)));
  auto *rawPool=static_cast<RawInput*>(std::calloc(InputSlots,sizeof(RawInput)));
#else
  auto *pool=static_cast<Output*>(heap_caps_calloc(OutputSlots,sizeof(Output),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  auto *rawPool=static_cast<RawInput*>(heap_caps_calloc(InputSlots,sizeof(RawInput),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
#endif
  Lock lock;
  if(!pool||!rawPool||initialized.load(std::memory_order_relaxed)){
#ifdef DECODE_ADSB_HOST_TEST
    std::free(pool);std::free(rawPool);
#else
    if(pool)heap_caps_free(pool);if(rawPool)heap_caps_free(rawPool);
#endif
    if(initialized.load(std::memory_order_relaxed))return true;
    disableLocked("ADS-B memory unavailable");return false;
  }
  outputs=pool;inputs=rawPool;initialized.store(true,std::memory_order_release);return true;
}
bool active(){return enabledFast.load(std::memory_order_relaxed);}
bool configure(bool enable,uint32_t generation,uint32_t revision,int source){
  Lock lock;enabledFast.store(false,std::memory_order_release);
  const uint32_t next=nextGeneration(generation);stats=Stats{};stats.generation=next;generationFast.store(stats.generation,std::memory_order_release);
  stats.enabled=stats.ready=stats.sourceValid=false;stats.receiverRevision=expectedRevision=revision;
  outputHead=outputCount=stats.queuedFrames=0;stats.inputRate=0;
  if(!enable){reason("Disabled");return true;}
  if(!initialized.load(std::memory_order_acquire)){reason("ADS-B memory unavailable");return false;}
  if(source!=0){reason("ADS-B requires Nooelec at 1090 MHz");return false;}
  stats.enabled=true;reason("Waiting for 1090 MHz / 2.048 MS/s");enabledFast.store(true,std::memory_order_release);return true;
}
void invalidate(const char *text){Lock lock;disableLocked(text);}
bool invalidateIfGeneration(uint32_t expected,const char *text){Lock lock;const bool owned=expected&&stats.enabled&&stats.generation==expected;if(owned)disableLocked(text);return owned;}
bool generationCurrent(uint32_t generation){Lock lock;return stats.enabled&&stats.sourceValid&&stats.generation==generation;}
void ingest(const uint8_t *iq,size_t count,const RxConfig &cfg,uint32_t rate,bool gap){
  if(!enabledFast.load(std::memory_order_acquire)||!iq||!count)return;
  const uint32_t generation=generationFast.load(std::memory_order_acquire),now=nowMs(),began=nowUs();
  {Lock lock;
    if(!stats.enabled||stats.generation!=generation)return;
    if(expectedRevision&&cfg.revision!=expectedRevision){disableLocked("Receiver changed / enable decode again");return;}
    if(cfg.source!=0||Sources::sweeping(cfg)||rate!=InputRate||cfg.center!=FrequencyHz||cfg.span!=1600000){
      disableLocked("Use Nooelec 1090 MHz / 1.6 MHz view");return;
    }
    stats.inputRate=rate;stats.sourceValid=true;stats.lastInputAt=now;stats.inputSamples+=count;
  }
  if(producerGeneration!=generation){producerGeneration=generation;inputCounter=0;producerHardGap=false;}
  const uint32_t first=inputCounter;inputCounter+=uint32_t(count);producerHardGap|=gap;
  const uint32_t head=rawHead.load(std::memory_order_relaxed),tail=rawTail.load(std::memory_order_acquire);
  if(count>MaxInputSamples||uint32_t(head-tail)>=InputSlots){
    Lock lock;if(stats.generation==generation){++stats.inputDrops;stats.skippedSamples+=count;}return;
  }
  auto &slot=inputs[head&(InputSlots-1)];slot.generation=generation;slot.revision=cfg.revision;slot.at=now;slot.center=uint32_t(cfg.center);
  slot.first=first;slot.count=uint32_t(count);slot.hardGap=producerHardGap;
  std::memcpy(slot.iq,iq,count*2);producerHardGap=false;
  // Only this producer writes head, and tail is not released until scanning
  // finishes, so no payload can be overwritten while the consumer uses it.
  rawHead.store(head+1,std::memory_order_release);
  const uint32_t queued=head+1-rawTail.load(std::memory_order_acquire),elapsed=nowUs()-began;
  {Lock lock;if(stats.generation==generation){
    stats.ingestUs+=elapsed;stats.maxIngestUs=std::max(stats.maxIngestUs,elapsed);
    stats.maxInputQueued=std::max(stats.maxInputQueued,queued);
  }
  }
}
size_t copyFrame(uint8_t *destination,size_t capacity,uint32_t &cursor,uint32_t requiredGeneration){
  if(!destination||capacity<FrameBytes)return 0;
  uint32_t generation=0;
  {Lock lock;if(!stats.enabled||!outputs||(requiredGeneration&&stats.generation!=requiredGeneration))return 0;generation=stats.generation;}
  pumpRaw(generation);
  Lock lock;if(!stats.enabled||stats.generation!=generation)return 0;
  const uint32_t now=nowMs();
  while(outputCount){
    auto &out=outputs[outputHead];const uint32_t seq=get32(out.bytes+12);
    outputHead=(outputHead+1)%OutputSlots;--outputCount;stats.queuedFrames=outputCount;
    if(out.generation!=stats.generation||uint32_t(now-out.at)>200||
       (cursor&&int32_t(seq-cursor)<=0)){++stats.outputDrops;continue;}
    std::memcpy(destination,out.bytes,FrameBytes);cursor=seq;return FrameBytes;
  }
  return 0;
}
Stats snapshot(){Lock lock;Stats value=stats;const uint32_t tail=rawTail.load(std::memory_order_acquire);value.inputQueued=rawHead.load(std::memory_order_acquire)-tail;return value;}
}
