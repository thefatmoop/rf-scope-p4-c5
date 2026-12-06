// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include "receiver_config.h"

// A bounded preamble candidate tap, not a second receiver or a Mode S decoder.
// The low-priority native DecodeService validates PPM/CRC and interprets ADS-B
// messages. The RTL reader alone owns USB and supplies each contiguous block.
namespace DecodeAdsb {
constexpr uint32_t InputRate=2048000, FrequencyHz=1090000000;
constexpr size_t SamplesPerFrame=264,HeaderBytes=40,FrameBytes=HeaderBytes+SamplesPerFrame*2;
constexpr unsigned CandidateLimit=20,CheckLimit=1024,OutputSlots=8;
constexpr unsigned InputSlots=8,MaxInputSamples=4096;
static_assert((InputSlots&(InputSlots-1))==0,"Raw queue indexing must survive32-bit cursor wrap");
constexpr uint32_t MaxRawAgeMs=30,ScanBlockBudgetUs=2000,ScanWindowUs=100000,ScanWindowBudgetUs=20000;
enum Flag:uint32_t {Gap=1,HardGap=2};
struct Stats {
  bool enabled=false,ready=false,sourceValid=false;
  uint32_t generation=0,receiverRevision=0,inputRate=0,frequencyHz=FrequencyHz;
  uint32_t samples=0,candidates=0,preambleChecks=0,throttled=0,outputDrops=0,gaps=0;
  uint32_t queuedFrames=0,lastInputAt=0,lastOutputAt=0,processUs=0,maxProcessUs=0;
  uint32_t inputSamples=0,inputDrops=0,skippedSamples=0,budgetDrops=0,inputQueued=0,maxInputQueued=0;
  uint32_t ingestUs=0,maxIngestUs=0;
  uint32_t partialPumps=0,inputOffset=0;
  char reason[64]="Disabled";
};
bool begin();
bool active();
bool configure(bool enabled,uint32_t generation=0,uint32_t receiverRevision=0,int source=0);
void invalidate(const char *reason);
bool invalidateIfGeneration(uint32_t expected,const char *reason);
bool generationCurrent(uint32_t generation);
// Nonblocking raw copy only: no per-sample DSP on the receiver/FFT core. Eight
// fixed PSRAM slots; a full queue drops ADS-B analysis rather than RF capture.
// One SDR reader only. Never allocates or waits for the consumer.
void ingest(const uint8_t *iq,size_t complexSamples,const RxConfig &cfg,uint32_t actualRate,bool gap=false);
// Call ONLY from the low-priority native decode worker: each call scans at
// most one queued raw block, with a2ms pump budget and20ms per100ms window.
// A partial block resumes on the next call with contiguous extractor history;
// the scheduling boundary alone never creates a gap or drops its remainder.
// May return0 while processing valid input with no completed candidate. Raw
// blocks older than30ms, budget exhaustion and queue overflow skip analysis;
// inputDrops/skippedSamples report that omitted coverage. Never claims a
// continuously observed ADS-B channel. Cursor resets for a new owner.
// Stale >200 ms records are discarded. RFA1 little endian:
// u32 magic0x31414652,u16version1,u16header40; u32generation,sequence,rate,count,
// first input sample counter,flags,requestedRFcenter,receiverRevision;
// 264 unsigned16 magnitude-squared samples (I-128)^2+(Q-128)^2. The preamble
// begins roughly4 samples into the record; native-core timing search is needed.
size_t copyFrame(uint8_t *destination,size_t capacity,uint32_t &cursor,uint32_t requiredGeneration=0);
Stats snapshot();

// Portable extraction core, also exercised by the host validation. Powers are
// sample-bin energies: no expensive square root, oscillator or whole-band FIR.
// All history belongs exclusively to the one candidate-worker caller. Wall time gates
// processing and output separately, so noise cannot create unbounded work.
class CandidateExtractor {
public:
  void reset(uint64_t firstSample=0);
  bool pushPower(uint16_t power,uint32_t nowMs);
  bool canScan(uint32_t nowMs);
  const uint16_t *power() const{return frame_;}
  uint64_t firstSample() const{return frameFirst_;}
  uint32_t checks() const{return checks_;}
  uint32_t throttled() const{return throttled_;}
private:
  uint16_t ring_[512]{},frame_[SamplesPerFrame]{};
  uint32_t next_=0,first_=0,pendingFirst_=0,frameFirst_=0;
  uint32_t windowAt_=0,windowChecks_=0,windowCandidates_=0,checks_=0,throttled_=0;
  uint32_t noiseQ8_=0;
  bool pending_=false,windowStarted_=false,noiseStarted_=false;
  uint16_t at(uint32_t index) const{return ring_[index&511];}
  uint32_t integrate(uint32_t base,uint32_t startQ10,uint32_t lengthQ10) const;
  bool preamble(uint32_t base) const;
};
}
