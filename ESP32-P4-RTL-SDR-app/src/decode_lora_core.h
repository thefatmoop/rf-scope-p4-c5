// SPDX-License-Identifier: MIT
// Portable narrow LoRa PHY. Supply work memory externally (PSRAM on the P4).
// Call only from the low-priority decoder task; push() can analyze a packet.
#pragma once
#include <cstddef>
#include <cstdint>

namespace DecodeLoRa {
constexpr size_t MaxSamples=128000,WorkBytes=4000000;
struct Config {uint32_t generation=0,configId=0;float bandwidth=15625;uint8_t sf=7;};
struct Result {
  uint8_t payload[255]{};uint16_t payloadLength=0;
  char text[513]{},hex[768]{};
  uint8_t sf=7,cr=0;float bandwidth=15625,cfoHz=0,snrDb=0;
};
enum class Outcome:uint8_t {NoSignal,NoSync,Truncated,HeaderRejected,CRCRejected,Frame,Unsupported};
struct SymbolInfo {bool headerOK=false,hasCRC=false,crcOK=false;uint16_t expectedSymbols=0,usedSymbols=0;Outcome outcome=Outcome::NoSync;};
struct Stats {uint64_t samples=0;uint32_t gaps=0,resets=0,decoded=0,candidates=0;bool receiving=false;Outcome last=Outcome::NoSignal;};
using ResultCallback=void(*)(const Result&,void*);
using CooperateCallback=void(*)();
uint16_t crc16(const uint8_t*,size_t);
uint8_t headerChecksum(const uint8_t*);
uint8_t hamming(uint16_t,uint8_t cr);
bool decodeSymbols(const uint16_t*,size_t,uint8_t sf,Result&,SymbolInfo* =nullptr);

class Engine {
public:
  // Arena is ~3.8 MiB. All sample/FFT/cache/FIR arrays live here; no heap or
  // platform allocator is called by this core. Engine itself holds ~1.7 KiB.
  // Worst nested DSP scratch is ~3.5 KiB; use an >=8 KiB worker stack and
  // measure its watermark with the caller/callback included. Never call in
  // the USB/DDC/UI task, ISR or while holding a service mutex.
  static constexpr size_t WorkBytes=DecodeLoRa::WorkBytes;
  static constexpr size_t workBytes(){return WorkBytes;}
  bool begin(void *memory,size_t bytes,ResultCallback callback=nullptr,void *context=nullptr);
  // Worker-owned setup only. A P4 hook may yield a tick; portable host callers
  // default to no hook. Long analysis cooperates every64 FFTs/4096 FIR outputs.
  void setCallback(ResultCallback callback,void *context=nullptr){callback_=callback;context_=context;}
  void setCooperate(CooperateCallback callback){cooperate_=callback;fftSinceCooperate_=0;}
  ResultCallback callback()const{return callback_;}void *callbackContext()const{return context_;}
  CooperateCallback cooperateCallback()const{return cooperate_;}
  bool configure(const Config&);
  void reset();void stop();
  bool push(const int16_t *interleaved,size_t count,uint32_t sampleCounter,uint64_t carrier,bool gap=false);
  bool analyzeCapture(const float *i,const float *q,size_t count,Result&);
  const Stats &stats()const{return stats_;}bool enabled()const{return enabled_;}
  const Config &config()const{return config_;}
private:
  struct Metric {float power=0;uint16_t peak=0xffff;uint16_t reserved=0;};
  struct Candidate {uint32_t grid=0;uint16_t bin=0;uint8_t count=0;};
  struct Spectrum {float power=0,total=0;uint16_t peak=0;};
  Config config_{};Stats stats_{};bool ready_=false,enabled_=false,haveCounter_=false,haveCarrier_=false;
  uint32_t expectedCounter_=0;uint64_t carrier_=0,total_=0,nextScan_=0,streakStart_=0;
  unsigned n_=128,streak_=0;float symbolSamples_=0,lastBin_=0;bool haveBin_=false;
  bool candidate_=false,syncSeen_=false;uint64_t candidateAt_=0,nextAttempt_=0;unsigned attempts_=0;
  float *ringI_=nullptr,*ringQ_=nullptr,*fourI_=nullptr,*fourQ_=nullptr,*power_=nullptr;
  float *fftR_=nullptr,*fftI_=nullptr,*refR_=nullptr,*refI_=nullptr,*twR_=nullptr,*twI_=nullptr,*weights_=nullptr,*detI_=nullptr,*detQ_=nullptr;
  Metric *metrics_=nullptr;uint16_t *gatedBin_=nullptr;uint8_t *gatedCount_=nullptr;
  unsigned fourCount_=0,chipCount_=0;int metricBase_=0;unsigned metricCount_=0;
  const float *externalI_=nullptr,*externalQ_=nullptr;uint64_t sourceStart_=0;uint32_t sourceOffset_=0;size_t sourceCount_=0;
  ResultCallback callback_=nullptr;void *context_=nullptr;Result result_{};
  CooperateCallback cooperate_=nullptr;unsigned fftSinceCooperate_=0;
  void initializeTables();void clearPartial();void scan();void attempt();
  float source(bool imaginary,int index)const;
  void resample();void fft();Spectrum peak();
  Spectrum spectrum(int start,bool up=false,float correction=0,unsigned phase=0);
  Metric metric(int start,bool up=false);unsigned walk(int start,uint16_t tail[2]);
  bool analyze(Result&);void finishResult(Result&);
};
}
