// SPDX-License-Identifier: GPL-3.0-or-later
#include "local_listen.h"
#include "decode_service.h"
#include "local_volume.h"
#include "local_audio_policy.h"
#include "local_audio_levels.h"
#include "media_quiesce_policy.h"
#include "receiver.h"
#include "web_remote.h"
#include "speaker_output.h"
#include <Arduino.h>
#include <atomic>
#include <cstring>
#include <new>
#include <freertos/queue.h>
#include <freertos/idf_additions.h>
namespace LocalListen {
namespace {
constexpr unsigned Slots=32,MaxSamples=4096,PcmFrames=480;
struct Input {uint32_t generation,rate,at,count,levelEpoch;int32_t offset;bool gap;uint8_t iq[MaxSamples*2];};
struct Pcm {uint32_t generation,at,sequence;bool gap;LocalAudioLevels::Reading level;uint32_t levelEpoch=0,levelAt=0;int16_t samples[PcmFrames];};
static Input *inputs=nullptr;
static QueueHandle_t freeSlots,pending,pcm;
static TaskHandle_t demodHandle=nullptr,outputHandle=nullptr;
static portMUX_TYPE mux=portMUX_INITIALIZER_UNLOCKED;
static Settings selected;static Status live;static RxConfig receiver;
static bool haveReceiver=false,paused=false,maintenancePaused=false;
static uint32_t generation=1,missingSince=0;
static std::atomic<bool> running{false},available{false},pendingGap{false};
static std::atomic<uint32_t> epoch{1};
static std::atomic<uint32_t> audioLevelEpoch{1};
static LocalAudioPolicy::DropBudget dropBudget;
static LocalDemod::Engine engine;
static MediaQuiesce::WorkerResource demodResource,outputResource;
// Publish busy BEFORE checking stopped/generation admission. The maintenance
// owner can then rely on quiescent(): a late claim either vetoes all work or
// remains visible until every SDK/DSP call and error path has returned.
class WorkerClaim {
  MediaQuiesce::WorkerResource &resource;
  bool accepted;
public:
  template<class Blocked> WorkerClaim(MediaQuiesce::WorkerResource &r,Blocked blocked):resource(r),accepted(r.begin(blocked)){}
  ~WorkerClaim(){if(accepted)resource.finish();}
  WorkerClaim(const WorkerClaim&)=delete;
  WorkerClaim &operator=(const WorkerClaim&)=delete;
  explicit operator bool()const{return accepted;}
};
static void reason(const char *message){snprintf(live.reason,sizeof(live.reason),"%s",message);}
static void clearAudioLevelLocked(){live.audioLevelValid=false;live.audioRmsDb=live.audioPeakDb=LocalAudioLevels::FloorDb;live.audioLevelAt=live.audioLevelSamples=0;}
static void resetAudioLevelLocked(){uint32_t next=audioLevelEpoch.load()+1;audioLevelEpoch=next?next:1;clearAudioLevelLocked();}
static void publishAudioLevelLocked(const Pcm &block,uint32_t now){
  if(running&&block.generation==generation&&block.levelEpoch==audioLevelEpoch.load()&&LocalAudioLevels::fresh(now,block.levelAt,block.level.valid)){
    live.audioRmsDb=block.level.rmsDb;live.audioPeakDb=block.level.peakDb;live.audioLevelAt=block.levelAt;live.audioLevelSamples=block.level.samples;live.audioLevelValid=true;
  }else clearAudioLevelLocked();
}
static void resetLocked(const char *message){++generation;if(!generation)++generation;epoch=generation;dropBudget.reset();live.ready=false;live.buffering=selected.enabled;resetAudioLevelLocked();reason(message);}
// Called under mux for every lost input block, regardless of which queue lost it.
static bool inputDropLocked(uint32_t now){
  ++live.inputDrops;pendingGap=true;resetAudioLevelLocked();
  if(!dropBudget.record(now))return false;
  selected.enabled=live.enabled=false;running=false;resetLocked("Audio busy / narrow view");return true;
}
static const char *valid(const Settings &s,const RxConfig &c){
  if(int(s.mode)<int(Mode::AM)||int(s.mode)>int(Mode::USB))return "Invalid audio mode";
  if(!Sources::rtl(c.source))return "Nooelec required";
  if(Sources::sweeping(c))return "Choose a continuous view";
  if(!Sources::validCenter(c.source,s.frequencyHz))return "Choose a channel";
  const int64_t f=s.frequencyHz,center=c.center,half=LocalDemod::rfHalfWidth(s.mode),rate=Sources::rate(c);
  // Target measurements with the LCD/4096 FFT need the 256 kS/s path for
  // uninterrupted native demodulation. Browser DSP can still use wider RF.
  // A wider graph is changed only by an explicit listening-view UI action.
  if(rate>256000)return s.mode==Mode::WFM?"WFM needs 200 kHz capture":"P4 audio needs 200 kHz or less";
  if(f-half<center-int64_t(c.span)/2||f+half>center+int64_t(c.span)/2)return "Channel outside view";
  const int64_t offset=f-center-rate/16;
  if(std::abs(offset)+half>rate/2)return "Widen capture bandwidth";
  return nullptr;
}
// Caller holds mux. Keep browser generation validation and this commit inside
// one critical section: receiver sync and hardware failures can change epochs
// without taking the slower audio/decoder ownership mutex.
static const char *applyLocked(Settings &s){
  if(!s.frequencyHz&&haveReceiver)s.frequencyHz=receiver.center;
  const bool changed=s.enabled!=selected.enabled||s.mode!=selected.mode||s.frequencyHz!=selected.frequencyHz||s.browser!=selected.browser;
  const bool levelsChanged=s.volume!=selected.volume||s.squelch!=selected.squelch;
  selected=s;live.mode=s.mode;live.frequencyHz=s.frequencyHz;live.enabled=s.enabled;
  if(changed)resetLocked(s.enabled?"Starting":"Off");
  else if(levelsChanged)resetAudioLevelLocked();
  const char *why=!s.enabled?nullptr:!available.load()?"Audio unavailable":!haveReceiver?"Waiting for receiver":paused&&!maintenancePaused?"Paused":valid(s,receiver);
  if(s.enabled&&why){selected.enabled=live.enabled=false;live.buffering=false;running=false;resetAudioLevelLocked();reason(why);}else running=s.enabled&&!maintenancePaused&&Receiver::state==2&&Receiver::configApplied==receiver.revision;
  return why;
}
// These potentially blocking ownership callbacks must remain outside mux.
static void configured(const Settings &s,const char *why){
  if(s.enabled&&!why)WebRemote::stopBrowserListening();
  if(!running||s.volume==0)SpeakerOutput::mute(true);
}
static void stop(const char *why,uint32_t expected=0){
  portENTER_CRITICAL(&mux);if(expected&&expected!=generation){portEXIT_CRITICAL(&mux);return;}selected.enabled=live.enabled=false;running=false;resetLocked(why);portEXIT_CRITICAL(&mux);
  SpeakerOutput::mute(true);
}
static void outputTask(void*){
  uint32_t owned=0,lastPcmWrite=0,sequence=0;bool wasActive=false,held=false,priming=true;Pcm block{};
  const auto buffer=[&](bool underrun){SpeakerOutput::mute(true);wasActive=false;priming=true;
    portENTER_CRITICAL(&mux);if(selected.enabled){live.ready=false;live.buffering=true;resetAudioLevelLocked();if(underrun){++live.underruns;++live.rebuffers;}reason("Buffering audio");}portEXIT_CRITICAL(&mux);};
  for(;;){
    if(!running||(owned&&owned!=epoch.load())){SpeakerOutput::mute(true);owned=0;held=false;wasActive=false;priming=true;}
    if(!held&&xQueueReceive(pcm,&block,pdMS_TO_TICKS(10))!=pdTRUE){
      if(running&&LocalAudioPolicy::outputStalled(millis(),lastPcmWrite,wasActive,true))buffer(true);
      continue;
    }
    held=false;
    WorkerClaim work(outputResource,[&](){return !running.load()||block.generation!=epoch.load();});
    if(!work)continue;
    if(owned!=block.generation){owned=block.generation;sequence=block.sequence;buffer(false);}
    if(LocalAudioPolicy::elapsed(millis(),block.at)>LocalAudioPolicy::PcmDeadlineMs){buffer(wasActive);continue;}
    if(wasActive&&(block.gap||block.sequence!=sequence+1))buffer(true);
    if(priming&&!LocalAudioPolicy::canStart(1+uxQueueMessagesWaiting(pcm))){held=true;vTaskDelay(pdMS_TO_TICKS(2));continue;}
    if(!SpeakerOutput::ready()&&!SpeakerOutput::begin()){stop("Speaker unavailable",block.generation);continue;}
    if(!running||block.generation!=epoch.load()){SpeakerOutput::mute(true);continue;}
    // The codec/DMA begin routine primes silence; start only with real queued
    // PCM behind it. Recheck ownership after the potentially blocking write.
    // A zero-volume request silences queued PCM immediately as well as future
    // DSP output; old, louder buffered samples must never defeat the slider.
    portENTER_CRITICAL(&mux);
    SpeakerOutput::mute(!running||block.generation!=generation||selected.volume==0);
    portEXIT_CRITICAL(&mux);
    if(!SpeakerOutput::write(block.samples,PcmFrames)){stop("Speaker output interrupted",block.generation);continue;}
    if(!running||block.generation!=epoch.load()){SpeakerOutput::mute(true);continue;}
    sequence=block.sequence;lastPcmWrite=millis();wasActive=true;priming=false;
    portENTER_CRITICAL(&mux);if(owned==generation){live.ready=true;live.buffering=false;
      publishAudioLevelLocked(block,millis());
      reason(selected.squelch>-100&&live.signalDb<=selected.squelch?"Squelched":"Playing");}portEXIT_CRITICAL(&mux);
  }
}
static void demodTask(void*){
  uint32_t owned=0,rate=0,busyAt=0,sequence=0;int32_t offset=0;Mode mode=Mode::AM;Pcm out{};unsigned filled=0,warmup=0;bool pcmGap=true;
  uint64_t inputIndex=0,nextTick=0;float previous=0,gain=0,gate=0;
  LocalAudioLevels::Accumulator levelMeter;LocalAudioLevels::Reading level;uint32_t levelRevision=0,levelAt=0;
  for(;;){uint8_t index;
    if(xQueueReceive(pending,&index,pdMS_TO_TICKS(20))!=pdTRUE){busyAt=0;continue;}
    const auto &in=inputs[index];
    WorkerClaim work(demodResource,[&](){return !running.load()||in.generation!=epoch.load();});
    const uint32_t began=micros();Settings s;
    bool process=bool(work);if(process)s=settings();
    if(process&&LocalAudioPolicy::elapsed(millis(),in.at)>LocalAudioPolicy::InputDeadlineMs){
      portENTER_CRITICAL(&mux);const bool stopped=in.generation==generation&&running?inputDropLocked(millis()):false;portEXIT_CRITICAL(&mux);
      if(stopped)SpeakerOutput::mute(true);process=false;owned=0;
    }
    if(process){
      if(owned!=in.generation||rate!=in.rate||offset!=in.offset||mode!=s.mode||in.gap){
        if(owned!=in.generation)sequence=0;
        owned=in.generation;rate=in.rate;offset=in.offset;mode=s.mode;
        const uint32_t resetAt=micros();process=engine.reset(rate,offset,mode);const uint32_t resetTime=micros()-resetAt;
        portENTER_CRITICAL(&mux);if(in.generation==generation){++live.dspResets;if(in.gap)++live.gapResets;live.resetUs+=resetTime;live.maxResetUs=std::max(live.maxResetUs,resetTime);}portEXIT_CRITICAL(&mux);
        filled=0;warmup=640;inputIndex=nextTick=0;previous=gain=gate=0;pcmGap=true;
        levelMeter.reset();level={};levelAt=0;levelRevision=in.levelEpoch;
        if(!process)stop("Channel outside capture",in.generation);
      }
      const float signal=engine.signalDb();const bool open=s.squelch<=-100||signal>s.squelch;
      const uint32_t nextLevelRevision=in.levelEpoch;const bool meterInputCurrent=nextLevelRevision==audioLevelEpoch.load();
      if(levelRevision!=nextLevelRevision||!meterInputCurrent){levelRevision=nextLevelRevision;levelMeter.reset();level={};levelAt=0;}
      for(unsigned n=0;process&&n<in.count;++n){
        if(!(n&127)&&(!running||in.generation!=epoch.load()))break;
        float value;if(!engine.push(in.iq[n*2],in.iq[n*2+1],value))continue;
        gain+=std::clamp(LocalVolume::gain(s.volume)-gain,-.00025f,.00025f);
        gate+=std::clamp((open?1.f:0.f)-gate,-.004f,.004f);
        if(warmup){--warmup;value=0;}else{if(meterInputCurrent&&levelMeter.push(value*gate,level))levelAt=in.at;value*=gain*gate;}
        const uint64_t boundary=(inputIndex+1)*3;
        while(nextTick<boundary){
          const float alpha=float(uint32_t(nextTick-inputIndex*3))/3;
          const float sample=previous+(value-previous)*alpha;
          out.samples[filled++]=LocalVolume::pcm(sample);nextTick+=2;
          if(filled==PcmFrames){out.generation=in.generation;out.at=millis();out.sequence=++sequence;out.gap=pcmGap;out.level=level;out.levelEpoch=levelRevision;out.levelAt=levelAt;pcmGap=false;if(xQueueSend(pcm,&out,0)!=pdTRUE){portENTER_CRITICAL(&mux);++live.outputDrops;resetAudioLevelLocked();portEXIT_CRITICAL(&mux);}filled=0;}
        }
        previous=value;++inputIndex;
      }
      const float signalAfter=engine.signalDb();const uint32_t elapsed=micros()-began;
      portENTER_CRITICAL(&mux);
      if(in.generation==generation){live.signalDb=signalAfter;live.samples+=in.count/(in.rate/32000);++live.blocks;live.processUs+=elapsed;live.maxProcessUs=std::max(live.maxProcessUs,elapsed);}
      portEXIT_CRITICAL(&mux);
    }
    xQueueSend(freeSlots,&index,0);
    if(!busyAt)busyAt=micros();if(micros()-busyAt>=6000){vTaskDelay(1);busyAt=0;}
  }
}
static void cleanupInitialization(){
  available=false;running=false;SpeakerOutput::mute(true);
  // Retire both consumers before freeing any queues or IQ payload storage.
  if(outputHandle){vTaskDelete(outputHandle);outputHandle=nullptr;}
  if(demodHandle){vTaskDelete(demodHandle);demodHandle=nullptr;}
  if(pcm){vQueueDeleteWithCaps(pcm);pcm=nullptr;}
  if(pending){vQueueDelete(pending);pending=nullptr;}
  if(freeSlots){vQueueDelete(freeSlots);freeSlots=nullptr;}
  if(inputs){heap_caps_free(inputs);inputs=nullptr;}
}
}
void begin(){
  if(available.load())return;
  SpeakerOutput::mute(true);
  cleanupInitialization();
  inputs=static_cast<Input*>(heap_caps_calloc(Slots,sizeof(Input),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  // This is a CPU-to-CPU queue, upstream of the speaker's internal DMA ring.
  if(inputs){freeSlots=xQueueCreate(Slots,1);pending=xQueueCreate(Slots,1);pcm=xQueueCreateWithCaps(LocalAudioPolicy::PcmSlots,sizeof(Pcm),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
  if(!inputs||!freeSlots||!pending||!pcm){cleanupInitialization();reason("Audio memory unavailable");return;}
  for(uint8_t n=0;n<Slots;++n)xQueueSend(freeSlots,&n,0);
  if(xTaskCreatePinnedToCore(demodTask,"speaker-dsp",6144,nullptr,5,&demodHandle,0)!=pdPASS||xTaskCreatePinnedToCore(outputTask,"speaker-out",4096,nullptr,6,&outputHandle,1)!=pdPASS){cleanupInitialization();reason("Audio task unavailable");return;}
  available=true;
  Serial.println("LOCAL LISTEN: ready / mono speaker / audio off / volume 2%");
}
Settings settings(){portENTER_CRITICAL(&mux);auto s=selected;portEXIT_CRITICAL(&mux);return s;}
Status status(){
  portENTER_CRITICAL(&mux);auto s=live;s.available=available.load();s.browser=selected.browser;s.maintenancePaused=maintenancePaused;s.generation=generation;s.receiverRevision=haveReceiver?receiver.revision:0;s.volume=selected.volume;s.squelch=selected.squelch;
  const bool playing=running.load()&&selected.enabled&&!maintenancePaused;portEXIT_CRITICAL(&mux);
  s.audioLevelAgeMs=s.audioLevelValid?LocalAudioLevels::age(millis(),s.audioLevelAt):0;
  s.audioLevelValid=playing&&s.ready&&Receiver::state==2&&Receiver::configApplied==s.receiverRevision&&LocalAudioLevels::fresh(millis(),s.audioLevelAt,s.audioLevelValid);
  if(!s.audioLevelValid)s.audioRmsDb=s.audioPeakDb=LocalAudioLevels::FloorDb;
  s.queuedMs=pcm?uxQueueMessagesWaiting(pcm)*LocalAudioPolicy::PcmBlockMs:0;s.inputQueued=pending?uxQueueMessagesWaiting(pending):0;return s;
}
bool active(){return running.load(std::memory_order_relaxed);}
bool quiescent(){return !running.load()&&demodResource.idle()&&outputResource.idle();}
void configure(const Settings &requested){
  DecodeService::InputGuard inputOwnership;
  Settings s=requested;s.volume=std::clamp(s.volume,0,100);s.squelch=std::clamp(s.squelch,-100,0);
  portENTER_CRITICAL(&mux);
  const char *why=applyLocked(s);
  portEXIT_CRITICAL(&mux);
  configured(s,why);
}
const char *configureFromBrowser(const Settings &requested,uint32_t expectedGeneration,uint32_t expectedReceiverRevision){
  DecodeService::InputGuard inputOwnership;
  Settings s=requested;s.browser=true;
  portENTER_CRITICAL(&mux);
  const char *why=generation!=expectedGeneration?"Audio changed; refresh status":!haveReceiver||receiver.revision!=expectedReceiverRevision?"Receiver changed; refresh status":nullptr;
  if(!why&&(s.volume<0||s.volume>100||s.squelch<-100||s.squelch>0))why="Invalid audio setting";
  if(!why&&s.enabled){
    why=!available.load()?"Audio unavailable":paused&&!maintenancePaused?"Paused":valid(s,receiver);
    if(!why&&!maintenancePaused&&(Receiver::state!=2||Receiver::configApplied!=receiver.revision))why="Waiting for receiver";
  }
  if(!why)why=applyLocked(s);
  portEXIT_CRITICAL(&mux);
  if(why)return why;
  configured(s,nullptr);return nullptr;
}
void setMaintenancePaused(bool hold){
  DecodeService::InputGuard inputOwnership;
  portENTER_CRITICAL(&mux);const bool changed=maintenancePaused!=hold;
  if(changed){maintenancePaused=hold;missingSince=0;running=false;resetLocked(selected.enabled?(hold?"Settings open":"Buffering audio"):"Off");}
  portEXIT_CRITICAL(&mux);if(changed)SpeakerOutput::mute(true);
}
void sync(const RxConfig &cfg,bool pause,bool /*remote*/){
  portENTER_CRITICAL(&mux);
  const bool sourceChanged=haveReceiver&&cfg.source!=receiver.source;
  const bool changed=!haveReceiver||cfg.revision!=receiver.revision;
  // A centered channel follows main tuning; deliberately off-center channels
  // remain independent until they no longer fit the capture window.
  if(haveReceiver&&cfg.center!=receiver.center&&(selected.frequencyHz==receiver.center||(selected.mode==Mode::WFM&&cfg.span<=200000)))selected.frequencyHz=cfg.center;
  receiver=cfg;haveReceiver=true;paused=pause;
  if(!selected.frequencyHz||selected.frequencyHz+cfg.span/2<cfg.center||selected.frequencyHz>cfg.center+cfg.span/2)selected.frequencyHz=cfg.center;
  live.frequencyHz=selected.frequencyHz;
  if(changed)resetLocked(selected.enabled?"Tuning":"Off");
  if(selected.enabled){
    const char *why=sourceChanged?"Receiver changed":pause&&!maintenancePaused?"Paused":valid(selected,cfg);
    const uint32_t now=millis();if(Receiver::state==2||maintenancePaused)missingSince=0;else if(!missingSince)missingSince=now;
    if(!why&&missingSince&&now-missingSince>1500)why="Receiver disconnected";
    if(why){selected.enabled=live.enabled=false;running=false;resetLocked(why);}
    else running=!maintenancePaused&&Receiver::state==2&&Receiver::configApplied==cfg.revision;
  }else running=false;
  portEXIT_CRITICAL(&mux);
  if(!running)SpeakerOutput::mute(true);
}
void invalidate(const char *why){running=false;SpeakerOutput::mute(true);portENTER_CRITICAL(&mux);resetLocked(why);portEXIT_CRITICAL(&mux);}
void stopForBrowser(){if(settings().enabled)stop("Browser audio selected");}
void ingest(const uint8_t *iq,size_t count,const RxConfig &cfg,uint32_t rate,bool gap){
  if(!active()||!available.load()||count>MaxSamples)return;
  uint8_t index;if(xQueueReceive(freeSlots,&index,0)!=pdTRUE){portENTER_CRITICAL(&mux);const bool current=running&&cfg.revision==receiver.revision&&cfg.source==receiver.source;const bool stopped=current?inputDropLocked(millis()):false;portEXIT_CRITICAL(&mux);if(stopped)SpeakerOutput::mute(true);return;}
  auto &in=inputs[index];portENTER_CRITICAL(&mux);const auto s=selected;const auto capturedGeneration=generation;const bool current=running&&cfg.revision==receiver.revision&&cfg.source==receiver.source;const bool queuedGap=pendingGap.exchange(false);if(current&&(gap||queuedGap))resetAudioLevelLocked();const uint32_t capturedLevelEpoch=audioLevelEpoch.load();portEXIT_CRITICAL(&mux);if(!current){xQueueSend(freeSlots,&index,0);return;}in.generation=capturedGeneration;in.levelEpoch=capturedLevelEpoch;in.rate=rate;in.at=millis();in.count=count;in.offset=int64_t(s.frequencyHz)-int64_t(cfg.center)-rate/16;in.gap=gap||queuedGap;
  memcpy(in.iq,iq,count*2);
  if(xQueueSend(pending,&index,0)!=pdTRUE){xQueueSend(freeSlots,&index,0);portENTER_CRITICAL(&mux);const bool stopped=running&&capturedGeneration==generation?inputDropLocked(millis()):false;portEXIT_CRITICAL(&mux);if(stopped)SpeakerOutput::mute(true);}
}
void diagnostics(){auto s=settings();auto t=status();Serial.printf("LOCAL AUDIO: enabled=%d ready=%d mode=%d carrier=%llu volume=%d squelch=%d signal=%.1f samples=%lu blocks=%lu drops=%lu/%lu underruns=%lu processUs=%lu maxUs=%lu status=%s\n",t.enabled,t.ready,int(s.mode),(unsigned long long)s.frequencyHz,s.volume,s.squelch,t.signalDb,(unsigned long)t.samples,(unsigned long)t.blocks,(unsigned long)t.inputDrops,(unsigned long)t.outputDrops,(unsigned long)t.underruns,(unsigned long)t.processUs,(unsigned long)t.maxProcessUs,t.reason);SpeakerOutput::diagnostics();}
void benchmark(){
  DecodeService::InputGuard inputOwnership;
  if(active()){Serial.println("AUDIO BENCH: stop native playback and pause capture first");return;}
  // Temporary internal memory measures arithmetic rather than PSRAM traffic.
  // A separate engine never changes the live worker's channel/filter state.
  auto *storage=heap_caps_calloc(1,sizeof(LocalDemod::Engine),MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
  auto *iq=static_cast<uint8_t*>(heap_caps_calloc(4096,2,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
  if(!storage||!iq){if(storage)heap_caps_free(storage);if(iq)heap_caps_free(iq);Serial.println("AUDIO BENCH: internal memory unavailable");return;}
  auto *probe=new(storage)LocalDemod::Engine;
  for(const uint32_t rate:{256000u,1024000u,2048000u}){
    for(unsigned n=0;n<4096;++n){const float phase=-2*LocalDemod::Pi*n/16+75*std::sin(2*LocalDemod::Pi*1000*n/rate);iq[n*2]=uint8_t(127.5f+75*std::cos(phase));iq[n*2+1]=uint8_t(127.5f+75*std::sin(phase));}
    const uint32_t resetAt=micros();const bool valid=probe->reset(rate,-int32_t(rate/16),Mode::WFM);const uint32_t resetTime=micros()-resetAt;
    uint32_t made=0,nonzero=0,total=0,maximum=0;
    for(unsigned block=0;block<8;++block){const uint32_t began=micros();for(unsigned n=0;n<4096;++n){float sample;if(probe->push(iq[n*2],iq[n*2+1],sample)){++made;if(std::fabs(sample)>.00001f)++nonzero;}}const uint32_t elapsed=micros()-began;total+=elapsed;maximum=std::max(maximum,elapsed);}
    const uint32_t budget=UINT64_C(32768)*1000000/rate;
    Serial.printf("AUDIO BENCH: WFM rate=%lu valid=%d input=32768 output=%lu expected=%lu nonzero=%lu resetUs=%lu processUs=%lu maxBlockUs=%lu sampleBudgetUs=%lu load=%.1f%%\n",(unsigned long)rate,valid,(unsigned long)made,(unsigned long)(32768/(rate/32000)),(unsigned long)nonzero,(unsigned long)resetTime,(unsigned long)total,(unsigned long)maximum,(unsigned long)budget,100.0*total/budget);
  }
  probe->~Engine();heap_caps_free(storage);heap_caps_free(iq);
}
}
