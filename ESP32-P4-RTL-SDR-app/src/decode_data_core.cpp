// SPDX-License-Identifier: GPL-3.0-or-later
#include "decode_data_core.h"
extern "C" {
#include "vendor/decode_data/aprs.h"
#include "vendor/decode_data/same.h"
#include "vendor/decode_data/dtmf.h"
}
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

namespace DecodeData {
namespace {
constexpr float Pi=3.14159265358979323846f;
template<size_t N>void text(char(&out)[N],const char *value){std::snprintf(out,N,"%s",value?value:"");}
template<unsigned Count>void lowpass(float(&taps)[Count],float cutoff){
  float sum=0;for(unsigned n=0;n<Count;++n){const float x=2*cutoff/SampleRate*(int(n)-int(Count/2));
    const float sinc=std::fabs(x)<1e-10f?1:std::sin(Pi*x)/(Pi*x);
    const float window=.42f-.5f*std::cos(2*Pi*n/(Count-1))+.08f*std::cos(4*Pi*n/(Count-1));
    taps[n]=2*cutoff/SampleRate*sinc*window;sum+=taps[n];}
  for(auto &tap:taps)tap/=sum;
}
struct Frontend {
  float channel[33]{},audio[63]{},i[66]{},q[66]{},phase[126]{};
  float lastI=0,lastQ=0,dc=0,power=0;int iqAt=-1,audioAt=-1;unsigned decimation=0;bool previous=false;
  void clear(){std::fill(i,i+66,0);std::fill(q,q+66,0);std::fill(phase,phase+126,0);iqAt=audioAt=-1;lastI=lastQ=dc=power=0;decimation=0;previous=false;}
  void configure(unsigned bandwidth){lowpass(channel,std::min(SampleRate*.45f,bandwidth*.48f));lowpass(audio,5000);clear();}
  bool push(int16_t rawI,int16_t rawQ,int16_t &out,bool &erasure){
    if(++iqAt==33)iqAt=0;i[iqAt]=i[iqAt+33]=rawI/32768.0f;q[iqAt]=q[iqAt+33]=rawQ/32768.0f;float re=0,im=0;
    for(unsigned k=0;k<33;++k){re+=channel[k]*i[iqAt+33-k];im+=channel[k]*q[iqAt+33-k];}
    const float p=re*re+im*im;power+=.001561279f*(p-power);const bool powered=p>1e-12f;erasure=previous&&!powered;float frequency=0;
    if(previous&&powered){frequency=std::atan2(lastI*im-lastQ*re,lastI*re+lastQ*im);dc+=.0003124512f*(frequency-dc);frequency-=dc;}
    // Preserve every sample time. Undefined differential phase becomes zero;
    // no previous carrier phase is bridged across a zero-power erasure.
    previous=powered;lastI=re;lastQ=im;if(++audioAt==63)audioAt=0;phase[audioAt]=phase[audioAt+63]=frequency;
    if(++decimation<2)return false;decimation=0;float value=0;
    for(unsigned k=0;k<63;++k)value+=audio[k]*phase[audioAt+63-k];
    out=int16_t(std::clamp(value*(32767/Pi),-32767.0f,32767.0f));return true;
  }
};
}
struct Engine::Impl {
  Config config;Stats totals;Result result;ResultCallback callback=nullptr;void *context=nullptr;
  Frontend front;alignas(8) uint8_t protocol[18000]{};aprs_ctx_t *aprs=nullptr;same_ctx_t *same=nullptr;dtmf_ctx_t *dtmf=nullptr;
  uint32_t now=0,windowAt=0,windowResults=0;bool windowStarted=false;
  void deliver(){
    if(!windowStarted||uint32_t(now-windowAt)>=1000){windowStarted=true;windowAt=now;windowResults=0;}
    if(windowResults>=16){++totals.resultDrops;return;}++windowResults;++totals.decoded;if(callback)callback(result,context);
  }
  static void aprsRaw(const uint8_t *bytes,size_t n,void *user){
    auto &s=*static_cast<Impl*>(user);s.result={};const size_t limit=std::min(n,size_t(384));
    for(size_t k=0;k<limit;++k)std::snprintf(s.result.hex+2*k,3,"%02X",unsigned(bytes[k]));s.result.truncated=n>limit;
  }
  static void aprsPacket(const aprs_packet_t *packet,void *user){
    auto &s=*static_cast<Impl*>(user);text(s.result.protocol,"APRS");text(s.result.integrity,"AX.25 FCS16 OK");s.result.verified=s.result.framed=true;
    if(packet->position)std::snprintf(s.result.text,sizeof(s.result.text),"%s %.5f,%.5f %s",packet->call,packet->lat,packet->lon,packet->text);
    else if(packet->recipient[0])std::snprintf(s.result.text,sizeof(s.result.text),"%s > %s: %s",packet->call,packet->recipient,packet->text);
    else if(packet->name[0])std::snprintf(s.result.text,sizeof(s.result.text),"%s %s %s",packet->call,packet->name,packet->text);
    else std::snprintf(s.result.text,sizeof(s.result.text),"%s %s",packet->call,packet->text);
    s.deliver();
  }
  static void sameAlert(const same_alert_t *alert,void *user){
    auto &s=*static_cast<Impl*>(user);s.result={};text(s.result.protocol,"SAME");s.result.framed=true;
    text(s.result.integrity,alert->ended?"End marker / no CRC":"Format+repeat consensus / no CRC");
    std::snprintf(s.result.text,sizeof(s.result.text),"%s%s / %s / %s\n%s",alert->ended?"ENDED ":"",alert->event,same_event_name(alert->event),alert->sender,alert->header);s.deliver();
  }
  static void dtmfDigit(char digit,void *user){
    auto &s=*static_cast<Impl*>(user);s.result={};text(s.result.protocol,"DTMF");text(s.result.integrity,"Dual-tone detection / no CRC");s.result.text[0]=digit;s.result.text[1]=0;s.deliver();
  }
  bool configureProtocol(){
    aprs=nullptr;same=nullptr;dtmf=nullptr;
    if(config.mode==Mode::Aprs){aprs=aprs_init_storage(protocol,sizeof(protocol),aprsPacket,this);if(!aprs)return false;aprs_set_frame_callback(aprs,aprsRaw,this);}
    else if(config.mode==Mode::Same){same=same_init_storage(protocol,sizeof(protocol),sameAlert,this);if(!same)return false;}
    else{static_assert(sizeof(dtmf_ctx_t)<=sizeof(protocol),"DTMF storage");dtmf=reinterpret_cast<dtmf_ctx_t*>(protocol);dtmf_init(dtmf,dtmfDigit,this);}
    return true;
  }
  void clearProtocol(){if(aprs)aprs_reset(aprs);if(same)same_reset(same);if(dtmf)dtmf_reset(dtmf);}
  void clear(bool gap){
    if(gap)++totals.gaps;front.clear();clearProtocol();
  }
};
Engine::Impl &Engine::impl(){return *std::launder(reinterpret_cast<Impl*>(storage_));}
const Engine::Impl &Engine::impl()const{return *std::launder(reinterpret_cast<const Impl*>(storage_));}
Engine::Engine(){static_assert(sizeof(Impl)<=StorageBytes,"DecodeData fixed storage");static_assert(alignof(Impl)<=alignof(Engine),"DecodeData alignment");new(storage_)Impl;}
Engine::~Engine(){impl().~Impl();}
void Engine::setCallback(ResultCallback callback,void *context){impl().callback=callback;impl().context=context;}
bool Engine::configure(const Config &config){
  if(config.mode!=Mode::Aprs&&config.mode!=Mode::Same&&config.mode!=Mode::Dtmf)return false;
  if(config.bandwidth!=12500&&config.bandwidth!=25000)return false;
  auto &s=impl();s.config=config;s.totals={};s.front.configure(config.bandwidth);s.windowStarted=false;s.windowResults=0;
  if(!s.configureProtocol())return false;s.totals.configured=true;return true;
}
void Engine::stop(){auto &s=impl();if(s.totals.configured)s.clear(false);s.totals.configured=false;}
void Engine::reset(bool gap){auto &s=impl();if(s.totals.configured)s.clear(gap);}
void Engine::feed(const int16_t *iq,size_t samples,uint32_t nowMs,bool gap){
  auto &s=impl();if(!s.totals.configured||!iq||!samples)return;s.now=nowMs;if(gap)s.clear(true);
  int16_t pcm[112];unsigned filled=0;
  auto process=[&]{if(!filled)return;if(s.aprs)aprs_process(s.aprs,pcm,int(filled));else if(s.same)same_process(s.same,pcm,int(filled));else dtmf_process(s.dtmf,pcm,filled);s.totals.audioSamples+=filled;filled=0;};
  for(size_t n=0;n<samples;++n){int16_t value=0;bool erasure=false;const bool output=s.front.push(iq[2*n],iq[2*n+1],value,erasure);
    if(erasure){process();s.clearProtocol();++s.totals.erasures;}
    if(output){pcm[filled++]=value;if(filled==112)process();}}
  process();s.totals.samples+=samples;
}
Stats Engine::stats()const{const auto &s=impl();auto result=s.totals;result.signalDb=10*std::log10(std::max(s.front.power,1e-12f));result.frequencyOffsetHz=s.front.dc*SampleRate/(2*Pi);return result;}
}
