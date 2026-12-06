// SPDX-License-Identifier: GPL-3.0-or-later
#include "decode_service.h"
#include "capture_maintenance.h"
#include "media_quiesce_policy.h"
#include "decode_narrow_core.h"
#include "decode_lora_core.h"
#include "decode_flex_core.h"
#include "decode_data_core.h"
#include "decode_adsb.h"
#include "decode_adsb_core.h"
#include "decode_capture.h"
#include "listen_dsp.h"
#include "listen_policy.h"
#include "receiver.h"
#include "../validation/check_decode_adsb_native_selftest.h"
#include "../validation/check_decode_narrow_native_selftest.h"
#include "../validation/check_decode_lora_native_selftest.h"
#include "../validation/check_decode_flex_native_selftest.h"
#include "../validation/data-20261107/native_selftest.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <new>
#include <algorithm>
#include <freertos/semphr.h>
#include <ctime>

namespace DecodeService {
namespace {
constexpr unsigned LogCapacity=200;
struct Command {Settings settings;RxConfig receiver;uint32_t generation=0,tapGeneration=0,inputDropBase=0,outputDropBase=0;};
static portMUX_TYPE mux=portMUX_INITIALIZER_UNLOCKED;
static Stats live;
static std::atomic<bool> active{false},selfTestRequested{false};
static MediaQuiesce::WorkerResource workerWork,configurationWork;
static std::atomic<uint32_t> observedGeneration{0};
struct WorkScope {
  MediaQuiesce::WorkerResource &resource;bool held=true;
  explicit WorkScope(MediaQuiesce::WorkerResource &r):resource(r){}
  ~WorkScope(){release();}
  void release(){if(held){resource.finish();held=false;}}
};
static std::atomic<void(*)()> audioStop{nullptr};
static SemaphoreHandle_t configurationMutex=nullptr;
static std::atomic<uint32_t> serviceGeneration{1},receiverRevision{0};
static uint32_t cancelEpoch=0;
static Command requested;
static TaskHandle_t task=nullptr;
static Message *messages=nullptr,*building=nullptr;
static unsigned logHead=0,logCount=0;
static uint32_t nextSequence=0,ownedTap=0;
static bool ownedAdsb=false;
static DecodeNarrow::Engine *narrow=nullptr;
static DecodeLoRa::Engine *lora=nullptr;
static DecodeFlex::Engine *flex=nullptr;
static DecodeData::Engine *data=nullptr;
static void *loraMemory=nullptr;
static uint8_t *frame=nullptr;
static Command workerConfig;
static bool initialized=false;
static bool dataMode(Mode mode){return mode==Mode::Aprs||mode==Mode::Same||mode==Mode::Dtmf;}
template<size_t N> void copy(char(&to)[N],const char *from){snprintf(to,N,"%s",from?from:"");}
static uint32_t u32(const uint8_t*p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
static void reason(const char *text){copy(live.reason,text);}
static bool current(){return active.load(std::memory_order_acquire)&&serviceGeneration.load(std::memory_order_acquire)==workerConfig.generation&&Receiver::state==2&&Receiver::configApplied==workerConfig.receiver.revision;}
static void prepare(){*building=Message{};building->mode=workerConfig.settings.mode;building->generation=workerConfig.generation;building->frequencyHz=workerConfig.settings.frequencyHz;building->bandwidth=workerConfig.settings.bandwidth;building->baud=workerConfig.settings.baud;}
static void publish(){
  if(!current())return;
  building->at=millis();const time_t seconds=time(nullptr);if(seconds>=1609459200)building->unixMs=uint64_t(seconds)*1000;
  portENTER_CRITICAL(&mux);
  if(!active.load(std::memory_order_relaxed)||live.generation!=workerConfig.generation){portEXIT_CRITICAL(&mux);return;}
  if(++nextSequence==0)++nextSequence;building->sequence=nextSequence;
  if(logCount==LogCapacity){logHead=(logHead+1)%LogCapacity;--logCount;++live.evictedMessages;}
  messages[(logHead+logCount)%LogCapacity]=*building;++logCount;++live.decoded;live.lastResultAt=building->at;
  portEXIT_CRITICAL(&mux);
}
static void narrowResult(const DecodeNarrow::Result&r,void*){prepare();copy(building->text,r.text);copy(building->hex,r.hex);copy(building->integrity,r.integrity);building->baud=r.baud;building->correctedBits=r.correctedBits;building->truncated=r.truncated;building->verified=r.framed;if(r.framed){building->address=r.address;building->function=r.function;}publish();}
static void loraResult(const DecodeLoRa::Result&r,void*){prepare();copy(building->text,r.text);copy(building->hex,r.hex);copy(building->integrity,"CRC16 OK");building->verified=true;building->payloadLength=r.payloadLength;building->sf=r.sf;building->cr=r.cr;building->bandwidth=r.bandwidth;building->hasSnr=std::isfinite(r.snrDb)&&std::isfinite(r.cfoHz);building->snrDb=r.snrDb;building->cfoHz=r.cfoHz;publish();}
static void flexResult(const DecodeFlex::Result&r,void*){
  prepare();copy(building->text,r.text);copy(building->hex,r.hex);copy(building->integrity,r.integrity);
  if(r.address)snprintf(building->addressText,sizeof(building->addressText),"%llu",(unsigned long long)r.address);
  building->baud=r.baud;building->symbolRate=r.symbolRate;building->fiw=r.fiw;building->biw=r.biw;building->vector=r.vector;
  building->correctedBits=r.correctedBits;building->codewords=r.codewords;building->levels=r.levels;building->phase=r.phase;
  building->cycle=r.cycle;building->frame=r.frame;building->messageType=r.messageType;building->truncated=r.truncated;
  building->verified=r.framed&&r.supported;building->supported=r.supported;building->fragmented=r.fragmented;building->longAddress=r.longAddress;publish();
}
static void dataResult(const DecodeData::Result&r,void*){
  prepare();copy(building->text,r.text);copy(building->hex,r.hex);copy(building->integrity,r.integrity);
  building->verified=r.verified;building->truncated=r.truncated;publish();
}
static void runSelfTest(){
  portENTER_CRITICAL(&mux);live.selfTestRunning=true;live.selfTestPassed=live.selfTestFailed=0;portEXIT_CRITICAL(&mux);
  DecodeAdsbSelfTest::Report report;
  DecodeAdsbSelfTest::runFixtureTests(report,[](){vTaskDelay(1);},[]()->uint32_t{return micros();});
  Serial.printf("DECODE SELFTEST: ADSB fixtures=%lu CRCrejects=%lu passed=%lu failed=%lu first=%lu maxUs=%lu stack=%lu\n",(unsigned long)report.fixtures,(unsigned long)report.crcRejects,(unsigned long)report.passed,(unsigned long)report.failed,(unsigned long)report.firstFailure,(unsigned long)report.maxDecodeUs,(unsigned long)uxTaskGetStackHighWaterMark(nullptr));
  DecodeNarrowSelfTest::Report n;DecodeLoRaSelfTest::Report l;DecodeFlexSelfTest::Report f;DecodeDataSelfTest::Report d;
  if(narrow)DecodeNarrowSelfTest::runFixtureTests(*narrow,n,[](){vTaskDelay(1);},[]()->uint32_t{return micros();},narrowResult,nullptr);else n.failed=1;
  Serial.printf("DECODE SELFTEST: NARROW frames=%lu blocks=%lu passed=%lu failed=%lu first=%lu maxUs=%lu stack=%lu\n",(unsigned long)n.frames,(unsigned long)n.inputBlocks,(unsigned long)n.passed,(unsigned long)n.failed,(unsigned long)n.firstFailure,(unsigned long)n.maxPushUs,(unsigned long)uxTaskGetStackHighWaterMark(nullptr));
  if(lora)DecodeLoRaSelfTest::runFixtureTests(*lora,l,[](){vTaskDelay(1);},[]()->uint32_t{return micros();});else l.failed=1;
  Serial.printf("DECODE SELFTEST: LORA frames=%lu blocks=%lu passed=%lu failed=%lu first=%lu maxUs=%lu stack=%lu\n",(unsigned long)l.frames,(unsigned long)l.inputBlocks,(unsigned long)l.passed,(unsigned long)l.failed,(unsigned long)l.firstFailure,(unsigned long)l.maxPushUs,(unsigned long)uxTaskGetStackHighWaterMark(nullptr));
  Serial.printf("DECODE SELFTEST: LORA maxSf7Us=%lu maxSf8Us=%lu maxSf9Us=%lu captured=%lu generated=%lu\n",(unsigned long)l.maxPushSf7Us,(unsigned long)l.maxPushSf8Us,(unsigned long)l.maxPushSf9Us,(unsigned long)l.capturedFrames,(unsigned long)l.randomFrames);
  if(flex)DecodeFlexSelfTest::runFixtureTests(*flex,f,[](){vTaskDelay(1);},[]()->uint32_t{return micros();},flexResult,nullptr);else f.failed=1;
  Serial.printf("DECODE SELFTEST: FLEX frames=%lu wireFrames=%lu blocks=%lu passed=%lu failed=%lu first=%lu maxUs=%lu stack=%lu\n",(unsigned long)f.frames,(unsigned long)f.wireFrames,(unsigned long)f.inputBlocks,(unsigned long)f.passed,(unsigned long)f.failed,(unsigned long)f.firstFailure,(unsigned long)f.maxPushUs,(unsigned long)uxTaskGetStackHighWaterMark(nullptr));
  if(data)DecodeDataSelfTest::runFixtureTests(*data,d,[](){vTaskDelay(1);},[]()->uint32_t{return micros();},dataResult,nullptr);else d.failed=1;
  Serial.printf("DECODE SELFTEST: DATA frames=%lu APRS=%lu SAME=%lu DTMF=%lu blocks=%lu passed=%lu failed=%lu first=%lu maxUs=%lu stack=%lu\n",(unsigned long)d.frames,(unsigned long)d.aprsFrames,(unsigned long)d.sameFrames,(unsigned long)d.dtmfFrames,(unsigned long)d.inputBlocks,(unsigned long)d.passed,(unsigned long)d.failed,(unsigned long)d.firstFailure,(unsigned long)d.maxPushUs,(unsigned long)uxTaskGetStackHighWaterMark(nullptr));
  const uint32_t stack=uxTaskGetStackHighWaterMark(nullptr);portENTER_CRITICAL(&mux);live.selfTestRunning=false;live.selfTestPassed=report.passed+n.passed+l.passed+f.passed+d.passed;live.selfTestFailed=report.failed+n.failed+l.failed+f.failed+d.failed;live.stackFreeBytes=stack;reason(live.selfTestFailed?"Native decoder self-test failed":"Native decoder self-tests passed");portEXIT_CRITICAL(&mux);
}
static void worker(void*){
  uint32_t cursor=0,expectedCounter=0,sequence=0;bool haveCounter=false;
  for(;;){
    // Publish activity before consulting stop/admission. A worker paused before
    // this claim cannot start protocol work after OTA has observed idle.
    if(!workerWork.begin([](){return CaptureMaintenance::uploading()&&
      (active.load(std::memory_order_acquire)||observedGeneration.load(std::memory_order_acquire)==serviceGeneration.load(std::memory_order_acquire));})){
      if(CaptureMaintenance::uploading()&&selfTestRequested.exchange(false)){
        portENTER_CRITICAL(&mux);live.selfTestRunning=false;reason("Self-test cancelled for firmware update");portEXIT_CRITICAL(&mux);
      }
      vTaskDelay(pdMS_TO_TICKS(5));continue;
    }
    WorkScope work(workerWork);
    Command next;bool changed=false;
    if(workerConfig.generation!=serviceGeneration.load(std::memory_order_acquire)){portENTER_CRITICAL(&mux);next=requested;changed=next.generation!=workerConfig.generation;portEXIT_CRITICAL(&mux);}
    if(changed){
      workerConfig=next;cursor=sequence=expectedCounter=0;haveCounter=false;
      if(narrow)narrow->stop();if(lora)lora->stop();if(flex)flex->stop();if(data)data->stop();
      if(next.settings.enabled&&active.load()&&next.generation==serviceGeneration.load(std::memory_order_acquire)&&!CaptureMaintenance::uploading()){
        bool good=true;
        if(next.settings.mode==Mode::LoRa){DecodeLoRa::Config c;c.generation=next.generation;c.configId=next.generation;c.bandwidth=float(next.settings.bandwidth);c.sf=next.settings.sf;good=lora&&lora->configure(c);}
        else if(next.settings.mode==Mode::Flex){DecodeFlex::Config c;c.baud=0;c.bandwidth=uint32_t(next.settings.bandwidth);c.polarity=DecodeFlex::Polarity(next.settings.polarity);good=flex&&flex->configure(c);}
        else if(dataMode(next.settings.mode)){DecodeData::Config c;c.mode=next.settings.mode==Mode::Aprs?DecodeData::Mode::Aprs:next.settings.mode==Mode::Same?DecodeData::Mode::Same:DecodeData::Mode::Dtmf;c.bandwidth=uint32_t(next.settings.bandwidth);good=data&&data->configure(c);}
        else if(next.settings.mode!=Mode::Adsb){DecodeNarrow::Config c;c.mode=next.settings.mode==Mode::Pocsag?DecodeNarrow::Mode::Pocsag:next.settings.mode==Mode::Fsk?DecodeNarrow::Mode::Fsk:DecodeNarrow::Mode::Gfsk;c.baud=next.settings.baud;c.bandwidth=uint32_t(next.settings.bandwidth);c.polarity=DecodeNarrow::Polarity(next.settings.polarity);good=narrow&&narrow->configure(c);}
        if(!good)stop("Decoder initialization failed");
        else if(next.settings.mode==Mode::Adsb){portENTER_CRITICAL(&mux);if(current()){live.ready=true;reason("Watching ADS-B preambles");}portEXIT_CRITICAL(&mux);}
      }
      observedGeneration.store(next.generation,std::memory_order_release);
    }
    // Initial disabled state has no command or retained engine state to retire.
    if(!workerConfig.generation&&!active.load(std::memory_order_acquire))observedGeneration.store(serviceGeneration.load(std::memory_order_acquire),std::memory_order_release);
    if(selfTestRequested.exchange(false)){
      if(!CaptureMaintenance::uploading())runSelfTest();
      else {portENTER_CRITICAL(&mux);live.selfTestRunning=false;reason("Self-test cancelled for firmware update");portEXIT_CRITICAL(&mux);}
      continue;
    }
    if(CaptureMaintenance::uploading()||!active.load(std::memory_order_acquire)||!current()){work.release();vTaskDelay(pdMS_TO_TICKS(5));continue;}
    const bool adsb=workerConfig.settings.mode==Mode::Adsb;
    const uint32_t began=micros();
    const size_t bytes=adsb?DecodeAdsb::copyFrame(frame,ListenDsp::PacketBytes,cursor,workerConfig.tapGeneration):ListenDsp::copyFrame(frame,ListenDsp::PacketBytes,cursor,workerConfig.tapGeneration);
    if(!bytes){
      bool enabled=false;uint32_t generation=0;char why[80]{};
      if(adsb){auto tap=DecodeAdsb::snapshot();enabled=tap.enabled;generation=tap.generation;snprintf(why,sizeof(why),"%s",tap.reason);
        const uint32_t elapsed=micros()-began;portENTER_CRITICAL(&mux);if(current()){live.inputDrops=tap.inputDrops-workerConfig.inputDropBase;live.outputDrops=tap.outputDrops-workerConfig.outputDropBase;live.processUs+=elapsed;live.maxProcessUs=std::max(live.maxProcessUs,elapsed);}portEXIT_CRITICAL(&mux);
      }else{auto tap=ListenDsp::snapshot();enabled=tap.enabled;generation=tap.generation;snprintf(why,sizeof(why),"%s",tap.reason);}
      if(current()&&(!enabled||generation!=workerConfig.tapGeneration))stop(why[0]?why:"Decoder sample channel changed");
      work.release();vTaskDelay(1);continue;
    }
    if(!current()||u32(frame+8)!=workerConfig.tapGeneration)continue;
    const uint32_t at=began;bool gap=false;uint32_t samples=0;DecodeNarrow::Stats narrowStats;DecodeFlex::Stats flexStats;DecodeData::Stats dataStats;bool haveNarrowStats=false,haveFlexStats=false,haveDataStats=false;
    if(adsb){
      DecodeAdsbCore::Result result;
      if(DecodeAdsbCore::decodeFrame(frame,bytes,result)&&current()&&result.generation==workerConfig.tapGeneration&&result.revision==workerConfig.receiver.revision){prepare();copy(building->text,result.text);copy(building->hex,result.hex);copy(building->integrity,"CRC24 OK");building->verified=true;building->payloadLength=14;publish();}
      samples=DecodeAdsb::SamplesPerFrame;
    }else{
      const uint32_t count=u32(frame+20),first=u32(frame+24),seq=u32(frame+12);
      const uint64_t carrier=u32(frame+32)|(uint64_t(u32(frame+36))<<32);
      if(u32(frame)!=0x31494652||u32(frame+16)!=32000||count>ListenDsp::SamplesPerPacket||bytes!=40+count*4||carrier!=workerConfig.settings.frequencyHz)continue;
      gap=bool(u32(frame+28)&3)||(sequence&&seq!=uint32_t(sequence+1))||(haveCounter&&first!=expectedCounter);sequence=seq;expectedCounter=first+count;haveCounter=true;samples=count;
      auto iq=reinterpret_cast<const int16_t*>(frame+40);
      DecodeCapture::append(frame,bytes,workerConfig.generation);
      if(workerConfig.settings.mode==Mode::LoRa)lora->push(iq,count,first,carrier,gap);
      else if(workerConfig.settings.mode==Mode::Flex){flex->feed(iq,count,millis(),gap);flexStats=flex->stats();haveFlexStats=true;}
      else if(dataMode(workerConfig.settings.mode)){data->feed(iq,count,millis(),gap);dataStats=data->stats();haveDataStats=true;}
      else{narrow->feed(iq,count,millis(),gap);narrowStats=narrow->stats();haveNarrowStats=true;}
    }
    const uint32_t duration=micros()-at,stackFree=uxTaskGetStackHighWaterMark(nullptr);
    uint32_t inputDrops=0,outputDrops=0;
    if(adsb){auto tap=DecodeAdsb::snapshot();inputDrops=tap.inputDrops-workerConfig.inputDropBase;outputDrops=tap.outputDrops-workerConfig.outputDropBase;}else{auto tap=ListenDsp::snapshot();inputDrops=tap.inputDrops-workerConfig.inputDropBase;outputDrops=tap.outputDrops-workerConfig.outputDropBase;}
    portENTER_CRITICAL(&mux);
    if(current()){
      live.ready=true;live.samples+=samples;++live.inputPackets;if(gap)++live.inputGaps;live.lastInputAt=millis();live.processUs+=duration;live.maxProcessUs=std::max(live.maxProcessUs,duration);live.stackFreeBytes=stackFree;live.inputDrops=inputDrops;live.outputDrops=outputDrops;
      if(haveNarrowStats){live.synchronized=narrowStats.synchronized;live.detectedBaud=narrowStats.detectedBaud;live.syncs=narrowStats.syncs;live.codewords=narrowStats.codewords;live.bchErrors=narrowStats.bchErrors;live.completedBatches=narrowStats.completedBatches;live.preambleHits=narrowStats.preambleHits;live.nearSyncMinBits=narrowStats.nearSyncMinBits;live.signalDb=narrowStats.signalDb;live.frequencyOffsetHz=narrowStats.frequencyOffsetHz;}
      if(haveFlexStats){live.synchronized=flexStats.synchronized;live.detectedBaud=flexStats.synchronized?flexStats.detectedRate:0;live.syncs=flexStats.syncs;live.codewords=flexStats.codewords;live.bchErrors=flexStats.bchErrors;live.signalDb=flexStats.signalDb;live.frequencyOffsetHz=flexStats.frequencyOffsetHz;live.flexLevels=flexStats.synchronized?flexStats.levels:0;live.flexFrames=flexStats.frames;live.flexFiwErrors=flexStats.fiwErrors;live.flexParityErrors=flexStats.parityErrors;live.flexVectorErrors=flexStats.vectorErrors;live.flexUnsupported=flexStats.unsupported;}
      if(haveDataStats){live.signalDb=dataStats.signalDb;live.frequencyOffsetHz=dataStats.frequencyOffsetHz;live.dataAudioSamples=dataStats.audioSamples;live.dataErasures=dataStats.erasures;}
      reason(workerConfig.settings.mode==Mode::Adsb?"Watching ADS-B candidates":workerConfig.settings.mode==Mode::Pocsag?(live.synchronized?"POCSAG synchronized":"Hunting POCSAG sync"):workerConfig.settings.mode==Mode::Flex?(live.synchronized?"FLEX synchronized":"Hunting FLEX sync"):workerConfig.settings.mode==Mode::Aprs?"Watching APRS frames":workerConfig.settings.mode==Mode::Same?"Watching SAME alerts":workerConfig.settings.mode==Mode::Dtmf?"Watching DTMF tones":"Decoding on P4");
    }
    portEXIT_CRITICAL(&mux);
    work.release();vTaskDelay(1); // Protocol work always yields to RF capture and networking.
  }
}
static const char *validate(const Settings&s,const RxConfig&rx,bool paused){
  if(unsigned(s.mode)>unsigned(Mode::Dtmf)||unsigned(s.polarity)>unsigned(Polarity::Invert))return "Invalid decoder mode or polarity";
  if(!std::isfinite(s.bandwidth))return "Invalid decode bandwidth";
  if(s.mode==Mode::LoRa){if((s.bandwidth!=7812.5&&s.bandwidth!=15625)||s.sf<7||s.sf>9)return "LoRa requires 7.8125/15.625 kHz and SF7-SF9";}
  else if(s.mode!=Mode::Adsb){
    if(s.bandwidth<1000||s.bandwidth>30000||floor(s.bandwidth)!=s.bandwidth)return "Decode bandwidth must be 1-30 kHz";
    if(s.mode==Mode::Pocsag){if(s.baud!=0&&s.baud!=512&&s.baud!=1200&&s.baud!=2400)return "POCSAG requires AUTO, 512, 1200 or 2400 baud";}
    else if(s.mode==Mode::Flex){if(s.baud!=0)return "FLEX detects its data rate automatically";if(s.bandwidth!=12500&&s.bandwidth!=25000)return "FLEX requires a 12.5 or 25 kHz channel";}
    else if(dataMode(s.mode)){if(s.baud!=0||s.polarity!=Polarity::Auto)return "APRS/SAME/DTMF use their standard rate and automatic polarity";if(s.bandwidth!=12500&&s.bandwidth!=25000)return "APRS/SAME/DTMF require a 12.5 or 25 kHz channel";}
    else if(s.baud<100||s.baud>9600)return "FSK/GFSK baud must be 100-9600";
  }
  if(!s.enabled)return nullptr;
  if(!initialized)return "Decoder resources unavailable";
  if(paused||Receiver::state!=2||Receiver::configApplied!=rx.revision)return "Choose live continuous reception first";
  if(s.mode==Mode::Adsb){if(s.bandwidth!=1600000)return "ADS-B uses the 1.6 MHz capture view";if(!live.adsbAvailable)return "ADS-B resources unavailable";if(rx.source!=0||rx.center!=1090000000||rx.span!=1600000||Sources::rate(rx)!=2048000||s.frequencyHz!=1090000000)return "ADS-B requires direct Nooelec at 1090 MHz / 1.6 MHz";return nullptr;}
  if(!Sources::rtl(rx.source)||Sources::sweeping(rx)||rx.span>500000||Sources::rate(rx)>1024000)return "Choose continuous Nooelec reception at 500 kHz or narrower";
  if(s.mode==Mode::LoRa?!live.loraAvailable:s.mode==Mode::Flex?!live.flexAvailable:dataMode(s.mode)?!live.dataAvailable:!live.narrowAvailable)return "Selected decoder resources unavailable";
  const auto limits=ListenPolicy::bounds(rx.center,rx.span,Sources::rate(rx),Sources::low(rx.source),Sources::high(rx.source));
  const int64_t first=int64_t(s.frequencyHz)-int64_t(ceil(s.bandwidth/2)),last=int64_t(s.frequencyHz)+int64_t(ceil(s.bandwidth/2));
  if(!limits.valid||s.frequencyHz<limits.low||s.frequencyHz>limits.high||first<int64_t(rx.center)-rx.span/2||last>int64_t(rx.center)+rx.span/2||first<int64_t(Sources::low(rx.source))||last>int64_t(Sources::high(rx.source)))return "Keep the complete decode passband inside the captured window";
  return nullptr;
}
}
const char *modeName(Mode m){switch(m){case Mode::Pocsag:return "pocsag";case Mode::Fsk:return "fsk";case Mode::Gfsk:return "gfsk";case Mode::Adsb:return "adsb";case Mode::LoRa:return "lora";case Mode::Flex:return "flex";case Mode::Aprs:return "aprs";case Mode::Same:return "same";case Mode::Dtmf:return "dtmf";}return "unknown";}
const char *polarityName(Polarity p){return p==Polarity::Normal?"normal":p==Polarity::Invert?"invert":"auto";}
InputGuard::InputGuard(){if(configurationMutex)held_=xSemaphoreTakeRecursive(configurationMutex,portMAX_DELAY)==pdTRUE;}
InputGuard::~InputGuard(){if(held_)xSemaphoreGiveRecursive(configurationMutex);}
void setAudioStopCallback(void(*callback)()){audioStop=callback;}
template<class Engine> static Engine *createDecoder(){
  // The P4 heap's default 4-byte alignment is insufficient for these engines.
  void *storage=heap_caps_aligned_alloc(alignof(Engine),sizeof(Engine),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
  return storage?new(storage) Engine():nullptr;
}
bool begin(){
  if(initialized)return true;
  messages=static_cast<Message*>(heap_caps_calloc(LogCapacity,sizeof(Message),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  building=static_cast<Message*>(heap_caps_malloc(sizeof(Message),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  frame=static_cast<uint8_t*>(heap_caps_malloc(ListenDsp::PacketBytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  narrow=createDecoder<DecodeNarrow::Engine>();if(narrow)narrow->setCallback(narrowResult);
  lora=createDecoder<DecodeLoRa::Engine>();
  if(lora){loraMemory=heap_caps_malloc(DecodeLoRa::Engine::WorkBytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);if(!loraMemory||!lora->begin(loraMemory,DecodeLoRa::Engine::WorkBytes,loraResult)){heap_caps_free(loraMemory);loraMemory=nullptr;lora->~Engine();heap_caps_free(lora);lora=nullptr;}}
  if(lora)lora->setCooperate([](){vTaskDelay(1);});
  flex=createDecoder<DecodeFlex::Engine>();if(flex)flex->setCallback(flexResult);
  data=createDecoder<DecodeData::Engine>();if(data)data->setCallback(dataResult);
  configurationMutex=xSemaphoreCreateRecursiveMutex();
  live.narrowAvailable=narrow;live.loraAvailable=lora;live.flexAvailable=flex;live.dataAvailable=data;live.adsbAvailable=DecodeAdsb::begin();
  // A low-priority, cooperative worker leaves capture/FFT and networking first.
  // Keep the tested core0 placement: idle-priority core1 starves protocol work
  // behind LCD rendering even while the main interface remains responsive.
  if(!messages||!building||!frame||!configurationMutex||xTaskCreatePinnedToCore(worker,"decode",16384,nullptr,1,&task,0)!=pdPASS){
    if(configurationMutex)vSemaphoreDelete(configurationMutex);configurationMutex=nullptr;heap_caps_free(messages);messages=nullptr;heap_caps_free(building);building=nullptr;heap_caps_free(frame);frame=nullptr;
    if(narrow){narrow->~Engine();heap_caps_free(narrow);narrow=nullptr;}if(lora){lora->~Engine();heap_caps_free(lora);lora=nullptr;}heap_caps_free(loraMemory);loraMemory=nullptr;
    if(flex){flex->~Engine();heap_caps_free(flex);flex=nullptr;}
    if(data){data->~Engine();heap_caps_free(data);data=nullptr;}
    live.available=live.narrowAvailable=live.loraAvailable=live.adsbAvailable=live.flexAvailable=live.dataAvailable=false;reason("Decoder allocation failed");return false;
  }
  initialized=true;live.available=true;reason("Off");return true;
}
static uint32_t stopIntent(const char *why){
  uint32_t tap=0,captureGeneration=0;bool wasAdsb=false;
  portENTER_CRITICAL(&mux);++cancelEpoch;
  const bool wasActive=active.exchange(false,std::memory_order_acq_rel);
  if(wasActive){tap=ownedTap;wasAdsb=ownedAdsb;ownedTap=0;captureGeneration=live.generation;live.synchronized=false;live.detectedBaud=0;live.enabled=live.ready=live.settings.enabled=false;++live.generation;if(!live.generation)++live.generation;requested=Command{};requested.generation=live.generation;serviceGeneration.store(live.generation,std::memory_order_release);reason(why);}
  const uint32_t intent=cancelEpoch;portEXIT_CRITICAL(&mux);
  if(wasActive)DecodeCapture::finish(true,captureGeneration);
  if(tap){if(wasAdsb)DecodeAdsb::invalidateIfGeneration(tap,why);else ListenDsp::invalidateIfGeneration(tap,why);}return intent;
}
void stop(const char *why){
  stopIntent(why);
  if(selfTestRequested.exchange(false)){
    portENTER_CRITICAL(&mux);live.selfTestRunning=false;portEXIT_CRITICAL(&mux);
  }
}
bool quiescent(){
  // A disabled tap has been invalidated by stopIntent; queued old packets are
  // generation-ineligible. Wait for the worker to retire its private engines
  // and any already-dequeued packet before acknowledging maintenance.
  if(active.load(std::memory_order_acquire)||!workerWork.idle()||!configurationWork.idle()||selfTestRequested.load(std::memory_order_acquire))return false;
  portENTER_CRITICAL(&mux);const bool ready=!live.selfTestRunning&&(!task||observedGeneration.load(std::memory_order_acquire)==serviceGeneration.load(std::memory_order_acquire))&&!active.load(std::memory_order_acquire);portEXIT_CRITICAL(&mux);
  return ready&&workerWork.idle()&&configurationWork.idle();
}
const char *configure(const Settings&s,const RxConfig&rx,bool paused,uint32_t expectedGeneration){
  if(const char *error=validate(s,rx,paused))return error;
  if(!initialized)return "Decoder resources unavailable";
  InputGuard inputOwnership;
  if(!configurationWork.begin([&](){return s.enabled&&CaptureMaintenance::uploading();}))return "Firmware update in progress";
  WorkScope configuration(configurationWork);
  portENTER_CRITICAL(&mux);const bool testing=live.selfTestRunning||selfTestRequested.load(std::memory_order_relaxed);portEXIT_CRITICAL(&mux);
  if(s.enabled&&testing)return "Decoder self-test is running; retry when complete";
  if(expectedGeneration&&expectedGeneration!=serviceGeneration.load())return "Decoder settings changed; refresh and retry";
  if(const char *error=validate(s,rx,paused))return error;
  if(!s.enabled){stop("Stopped");portENTER_CRITICAL(&mux);live.settings=s;portEXIT_CRITICAL(&mux);return nullptr;}
  const uint32_t intent=stopIntent("Reconfiguring");
  if(auto callback=audioStop.load())callback();
  const bool adsb=s.mode==Mode::Adsb;
  if(adsb?!DecodeAdsb::configure(true,0,rx.revision,rx.source):!ListenDsp::configure(true,s.frequencyHz,0,rx.revision,rx.source))return "Decoder sample channel failed to start";
  const uint32_t tap=adsb?DecodeAdsb::snapshot().generation:ListenDsp::snapshot().generation;
  if(s.mode==Mode::LoRa&&!ListenDsp::enableDecoderRetention(tap)){
    ListenDsp::invalidateIfGeneration(tap,"Decoder sample ownership changed");return "Decoder sample ownership changed; start again";
  }
  uint32_t baseInput=0,baseOutput=0;if(adsb){auto t=DecodeAdsb::snapshot();baseInput=t.inputDrops;baseOutput=t.outputDrops;}else{auto t=ListenDsp::snapshot();baseInput=t.inputDrops;baseOutput=t.outputDrops;}
  portENTER_CRITICAL(&mux);
  if(intent!=cancelEpoch||CaptureMaintenance::uploading()){portEXIT_CRITICAL(&mux);if(adsb)DecodeAdsb::invalidateIfGeneration(tap,"Ownership changed");else ListenDsp::invalidateIfGeneration(tap,"Ownership changed");return "Audio or decoder ownership changed; start again";}
  ownedTap=tap;ownedAdsb=adsb;live.settings=s;live.enabled=true;live.ready=false;++live.generation;if(!live.generation)++live.generation;live.receiverRevision=rx.revision;live.samples=live.inputPackets=live.inputGaps=live.decoded=live.processUs=live.maxProcessUs=live.lastInputAt=live.inputDrops=live.outputDrops=0;reason("Starting P4 decoder");
  live.synchronized=false;live.detectedBaud=live.syncs=live.codewords=live.bchErrors=live.completedBatches=live.preambleHits=0;live.nearSyncMinBits=32;live.signalDb=-120;live.frequencyOffsetHz=0;
  live.flexLevels=live.flexFrames=live.flexFiwErrors=live.flexParityErrors=live.flexVectorErrors=live.flexUnsupported=0;
  live.dataAudioSamples=0;live.dataErasures=0;
  requested=Command{};requested.settings=s;requested.receiver=rx;requested.generation=live.generation;requested.tapGeneration=tap;requested.inputDropBase=baseInput;requested.outputDropBase=baseOutput;receiverRevision.store(rx.revision,std::memory_order_release);serviceGeneration.store(live.generation,std::memory_order_release);active.store(true,std::memory_order_release);
  portEXIT_CRITICAL(&mux);return nullptr;
}
void sync(const RxConfig&rx,bool paused){if(!active.load()){portENTER_CRITICAL(&mux);if(!live.settings.frequencyHz)live.settings.frequencyHz=rx.center;portEXIT_CRITICAL(&mux);return;}if(paused||rx.revision!=receiverRevision.load()||Receiver::state!=2||Receiver::configApplied!=rx.revision)stop(paused?"Receiver paused":"Receiver configuration changed");}
Stats snapshot(){portENTER_CRITICAL(&mux);Stats value=live;value.retainedMessages=logCount;value.latestSequence=nextSequence;value.oldestSequence=logCount?messages[logHead].sequence:0;portEXIT_CRITICAL(&mux);return value;}
void diagnostics(){
  const auto s=snapshot();Serial.printf("DECODE mode=%s enabled=%d ready=%d frequency=%llu packets=%lu decoded=%lu gaps=%lu drops=%lu/%lu maxUs=%lu stack=%lu\n",modeName(s.settings.mode),s.enabled,s.ready,(unsigned long long)s.settings.frequencyHz,(unsigned long)s.inputPackets,(unsigned long)s.decoded,(unsigned long)s.inputGaps,(unsigned long)s.inputDrops,(unsigned long)s.outputDrops,(unsigned long)s.maxProcessUs,(unsigned long)s.stackFreeBytes);
  if(s.settings.mode==Mode::Adsb){const auto a=DecodeAdsb::snapshot();Serial.printf("DECODE ADSB offered=%lu analyzed=%lu skipped=%lu candidates=%lu checks=%lu queued=%lu budgetDrops=%lu ingestMaxUs=%lu scanMaxUs=%lu\n",(unsigned long)a.inputSamples,(unsigned long)a.samples,(unsigned long)a.skippedSamples,(unsigned long)a.candidates,(unsigned long)a.preambleChecks,(unsigned long)a.inputQueued,(unsigned long)a.budgetDrops,(unsigned long)a.maxIngestUs,(unsigned long)a.maxProcessUs);}
  if(s.settings.mode==Mode::Pocsag)Serial.printf("DECODE POCSAG signal=%.1fdBFS offset=%.0fHz baud=%lu sync=%d syncs=%lu words=%lu bad=%lu batches=%lu preambles=%lu near=%lu\n",s.signalDb,s.frequencyOffsetHz,(unsigned long)s.detectedBaud,s.synchronized,(unsigned long)s.syncs,(unsigned long)s.codewords,(unsigned long)s.bchErrors,(unsigned long)s.completedBatches,(unsigned long)s.preambleHits,(unsigned long)s.nearSyncMinBits);
  if(s.settings.mode==Mode::Flex)Serial.printf("DECODE FLEX signal=%.1fdBFS bias=%.0fHz rate=%lu levels=%lu sync=%d syncs=%lu words=%lu BCHbad=%lu FIWbad=%lu parityBad=%lu vectorBad=%lu frames=%lu unsupported=%lu\n",s.signalDb,s.frequencyOffsetHz,(unsigned long)s.detectedBaud,(unsigned long)s.flexLevels,s.synchronized,(unsigned long)s.syncs,(unsigned long)s.codewords,(unsigned long)s.bchErrors,(unsigned long)s.flexFiwErrors,(unsigned long)s.flexParityErrors,(unsigned long)s.flexVectorErrors,(unsigned long)s.flexFrames,(unsigned long)s.flexUnsupported);
  if(dataMode(s.settings.mode))Serial.printf("DECODE DATA mode=%s signal=%.1fdBFS bias=%.0fHz pcmSamples=%llu phaseErasures=%lu\n",modeName(s.settings.mode),s.signalDb,s.frequencyOffsetHz,(unsigned long long)s.dataAudioSamples,(unsigned long)s.dataErasures);
  const auto c=DecodeCapture::status();Serial.printf("DECODE IQ capture=%d ready=%d aborted=%d packets=%lu/%lu\n",c.recording,c.ready,c.aborted,(unsigned long)c.records,(unsigned long)c.target);
}
size_t copyMessages(uint32_t after,Message*to,size_t capacity,bool&missed,bool&more){
  missed=more=false;if(!to||!capacity||!messages)return 0;size_t count=0;uint32_t cursor=after;
  // Copy at most one record per critical section, keeping USB IRQ latency
  // independent of the HTTP result batch size. Sequence checks tolerate an
  // eviction/clear between records without replaying or skipping a new row.
  while(count<capacity){
    bool found=false;portENTER_CRITICAL(&mux);
    if(logCount&&cursor&&int32_t(messages[logHead].sequence-cursor)>1)missed=true;
    for(unsigned i=0;i<logCount;++i){const auto&item=messages[(logHead+i)%LogCapacity];if(cursor&&int32_t(item.sequence-cursor)<=0)continue;to[count++]=item;cursor=item.sequence;found=true;break;}
    portEXIT_CRITICAL(&mux);if(!found)break;
  }
  portENTER_CRITICAL(&mux);for(unsigned i=0;i<logCount;++i){const auto&item=messages[(logHead+i)%LogCapacity];if(!cursor||int32_t(item.sequence-cursor)>0){more=true;break;}}portEXIT_CRITICAL(&mux);return count;
}
void clearMessages(){portENTER_CRITICAL(&mux);logHead=logCount=0;portEXIT_CRITICAL(&mux);}
void requestSelfTest(){
  if(!initialized||CaptureMaintenance::uploading())return;InputGuard inputOwnership;
  portENTER_CRITICAL(&mux);
  if(CaptureMaintenance::uploading()||live.selfTestRunning||selfTestRequested.load(std::memory_order_relaxed)){portEXIT_CRITICAL(&mux);return;}
  live.selfTestRunning=true;live.selfTestPassed=live.selfTestFailed=0;portEXIT_CRITICAL(&mux);
  const uint32_t intent=stopIntent("Running native self-test");
  portENTER_CRITICAL(&mux);
  if(CaptureMaintenance::uploading()||intent!=cancelEpoch)live.selfTestRunning=false;
  else selfTestRequested.store(true,std::memory_order_release);
  portEXIT_CRITICAL(&mux);
}
}
