// SPDX-License-Identifier: GPL-3.0-or-later
// Original native port of this project's validated browser decoder. POCSAG
// reference: ITU-R M.584-2 Annex1, sections1–2 (framing/BCH/character order):
// https://www.itu.int/dms_pubrec/itu-r/rec/m/R-REC-M.584-2-199711-I!!PDF-E.pdf
// Burst-tail and fade handling were reviewed against LakeShark (GPL-3.0),
// commit1f8e2e8b7a092106a9bdd02981f966a5c4c3e8cb, apps/fm/pocsag.c.
// This implementation retains explicit truncated-prefix and sample-gap rules.
#include "decode_narrow_core.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

namespace DecodeNarrow {
namespace {
constexpr uint32_t Sync=0x7cd215d8,Idle=0x7a89c197;
constexpr unsigned MaxWords=64,RawBits=128;
constexpr float Pi=3.14159265358979323846f;
constexpr unsigned popcount(uint32_t value){unsigned n=0;while(value){value&=value-1;++n;}return n;}
constexpr uint16_t syndrome(uint32_t word){
  uint32_t value=word>>1;for(int bit=30;bit>=10;--bit)if(value&(uint32_t(1)<<bit))value^=0x769u<<(bit-10);
  return uint16_t((value&1023)|((popcount(word)&1)<<10));
}
// At syndrome zero the empty mask is a clean word. All other empty entries
// are uncorrectable; every populated mask contains exactly one or two bits.
constexpr std::array<uint32_t,2048> correctionTable(){
  std::array<uint32_t,2048> table{};
  for(unsigned a=0;a<32;++a){const uint32_t mask=uint32_t(1)<<a;table[syndrome(mask)]=mask;
    for(unsigned b=a+1;b<32;++b){const uint32_t pair=mask^(uint32_t(1)<<b);table[syndrome(pair)]=pair;}}
  return table;
}
constexpr auto Corrections=correctionTable();
template<size_t N>void copyText(char(&out)[N],const char *text){std::snprintf(out,N,"%s",text?text:"");}
struct Message {
  uint32_t words[MaxWords]{};
  uint32_t address=0;
  uint16_t corrected=0,count=0;
  uint8_t function=0;
  bool present=false,truncated=false;
};
unsigned payloadBit(const Message &message,unsigned index){return(message.words[index/20]>>(19-index%20))&1;}
void formatText(const Message &message,bool numeric,char *out,size_t capacity){
  constexpr char table[]="0123456789?U -)(";const unsigned width=numeric?4:7;size_t length=0;
  for(unsigned n=0;n+width<=unsigned(message.count)*20&&length+1<capacity;n+=width){
    unsigned value=0;for(unsigned k=0;k<width;++k)value|=payloadBit(message,n+k)<<k;
    if(numeric)out[length++]=table[value];
    else if(value==0||value==3||value==4)break;
    else if(value==9||value==10||value==13)out[length++]=' ';
    else if(value>=32&&value<127)out[length++]=char(value);
    else if(length+3<capacity){out[length++]=char(0xef);out[length++]=char(0xbf);out[length++]=char(0xbd);}
  }
  while(length&&out[length-1]==' ')--length;size_t first=0;while(first<length&&out[first]==' ')++first;
  if(first){std::memmove(out,out+first,length-first);length-=first;}out[length]=0;
}
struct Channel {
  float taps[33]{},i[66]{},q[66]{},outI=0,outQ=0;int index=-1;
  void clear(){std::fill(i,i+66,0);std::fill(q,q+66,0);index=-1;outI=outQ=0;}
  void configure(uint32_t bandwidth){
    const float cutoff=std::min(float(SampleRate)*.45f,float(bandwidth)*.48f);float sum=0;
    for(unsigned n=0;n<33;++n){const float x=2*cutoff/SampleRate*(int(n)-16),sinc=std::fabs(x)<1e-10f?1:std::sin(Pi*x)/(Pi*x),window=.42f-.5f*std::cos(2*Pi*n/32)+.08f*std::cos(4*Pi*n/32);taps[n]=2*cutoff/SampleRate*sinc*window;sum+=taps[n];}
    for(auto &tap:taps)tap/=sum;clear();
  }
  void push(float re,float im){
    if(++index==33)index=0;i[index]=i[index+33]=re;q[index]=q[index+33]=im;re=im=0;
    for(unsigned k=0;k<33;++k){re+=taps[k]*i[index+33-k];im+=taps[k]*q[index+33-k];}outI=re;outQ=im;
  }
};
struct Clock {
  float nominal=0,step=0,phase=0,sum=0,filtered=0,alpha=0,previousValue=0;
  unsigned count=0,constantSamples=0;int previous=-1;bool sent=false,valid=true;
  void configure(uint32_t baud,bool gaussian){*this={};previous=-1;nominal=step=float(baud)/SampleRate;alpha=1-std::exp(-2*Pi*baud*(gaussian?.8f:1.2f)/SampleRate);}
  template<class Emit>bool push(float value,bool reliable,Emit emit){
    filtered+=alpha*(value-filtered);const int sign=filtered<0?1:0;phase+=step;
    if(phase>=1){if(!sent&&count)emit(sum/count,valid);phase-=1;sum=0;count=0;sent=false;valid=true;}
    if(previous>=0&&sign!=previous){
      const float fraction=std::clamp(previousValue/(previousValue-filtered),0.0f,1.0f);
      float error=phase-step*(1-fraction);if(error>.5f)error-=1;else if(error<-.5f)error+=1;
      phase-=.18f*error;step=std::clamp(step-.0005f*error*nominal,nominal*.98f,nominal*1.02f);
    }
    constantSamples=previous==sign?std::min<unsigned>(constantSamples+1,SampleRate/4+1):0;
    previous=sign;previousValue=filtered;
    if(phase>=.25f&&phase<.8f){sum+=filtered;++count;valid&=reliable;}
    if(phase>=.8f&&!sent){sent=true;emit(count?sum/count:filtered,count?valid:reliable);}
    return constantSamples==SampleRate/4;
  }
};
}
bool decodeCodeword(uint32_t raw,uint32_t &word,uint8_t &correctedBits){
  const uint16_t key=syndrome(raw);const uint32_t mask=Corrections[key];
  if(key&&!mask)return false;
  const uint32_t result=raw^mask;if(syndrome(result))return false;
  word=result;correctedBits=uint8_t(popcount(mask));return true;
}

struct Engine::Impl {
  struct Codec {
    Message active,pending[8];
    uint32_t shift=0,total=0,preambleAt=0,word=0,baud=0;
    unsigned alternating=0,wordBits=0,slot=0,pendingCount=0;
    int previous=-1;bool havePreamble=false,locked=false,invert=false,trusted=false;
    void clear(uint32_t speed){active.present=false;active.count=0;pendingCount=0;shift=total=preambleAt=word=0;baud=speed;alternating=wordBits=slot=0;previous=-1;havePreamble=locked=invert=trusted=false;}
    void finish(Impl &owner,bool truncated=false){
      if(!active.present)return;active.present=false;if(!active.count)return;active.truncated=truncated;
      if(trusted)owner.emitMessage(active,baud,invert);else if(pendingCount<8)pending[pendingCount++]=active;
    }
    void lose(Impl &owner){
      // A known prefix is useful, but never join through erased/corrupt data.
      // Untrusted late joins retain the full-batch admission requirement.
      if(trusted)finish(owner,true);
      clear(baud);
    }
    void accept(uint32_t raw,Impl &owner){
      if(slot==16){if(popcount(raw^Sync)>2){lose(owner);return;}++owner.totals.syncs;slot=0;return;}
      uint32_t value=0;uint8_t corrected=0;
      if(!decodeCodeword(raw,value,corrected)){++owner.totals.bchErrors;lose(owner);return;}
      ++owner.totals.codewords;
      if(value==Idle)finish(owner);
      else if(!(value&0x80000000)){
        finish(owner);active.address=((value>>13)<<3)|(slot>>1);active.function=uint8_t((value>>11)&3);active.count=0;active.corrected=corrected;active.present=true;active.truncated=false;
      }else if(active.present){
        active.words[active.count++]=(value>>11)&0xfffff;active.corrected+=corrected;if(active.count==MaxWords)finish(owner,true);
      }
      if(++slot==16){++owner.totals.completedBatches;if(!trusted){trusted=true;for(unsigned n=0;n<pendingCount;++n)owner.emitMessage(pending[n],baud,invert);pendingCount=0;}}
    }
    void push(unsigned bit,Impl &owner){
      ++total;alternating=previous>=0&&bit!=unsigned(previous)?alternating+1:0;previous=int(bit);
      if(alternating==32)++owner.totals.preambleHits;
      if(alternating>=32){preambleAt=total;havePreamble=true;}shift=(shift<<1)|bit;
      if(locked){word=(word<<1)|(bit^unsigned(invert));if(++wordBits==32){accept(word,owner);wordBits=0;word=0;}return;}
      if(total<32)return;const auto polarity=owner.config.polarity;
      const unsigned normal=popcount(shift^Sync),inverted=popcount(shift^~Sync),limit=havePreamble&&uint32_t(total-preambleAt)<=40?2:0;
      const bool invertedSignal=polarity==Polarity::Invert||(polarity==Polarity::Auto&&inverted<normal);
      owner.totals.nearSyncMinBits=std::min<uint32_t>(owner.totals.nearSyncMinBits,invertedSignal?inverted:normal);
      if((invertedSignal?inverted:normal)>limit)return;
      ++owner.totals.syncs;
      locked=true;invert=invertedSignal;wordBits=word=slot=pendingCount=0;active.present=false;trusted=havePreamble&&uint32_t(total-preambleAt)<=40;
    }
  };
  Config config;Stats totals;ResultCallback callback=nullptr;void *context=nullptr;
  Channel channel;Clock clocks[3];Codec codecs[3];unsigned count=0;
  Result result;
  float fmI=0,fmQ=0,center=0,power=0,signalDb=-120,dcAlpha=0,powerAlpha=0;
  bool haveFm=false,windowStarted=false;uint32_t now=0,windowAt=0,windowResults=0;
  uint8_t raw[RawBits]{};unsigned rawCount=0;
  struct Recent {uint64_t key=0;uint32_t at=0;};Recent recent[8];unsigned recentCount=0,recentNext=0;

  void clear(bool gap){
    if(gap)++totals.gaps;channel.clear();fmI=fmQ=center=power=0;signalDb=-120;haveFm=false;rawCount=0;recentCount=recentNext=0;
    count=config.mode==Mode::Pocsag&&!config.baud?3:1;
    constexpr uint32_t bauds[]={512,1200,2400};
    for(unsigned n=0;n<count;++n){const uint32_t baud=count==3?bauds[n]:config.baud;clocks[n].configure(baud,config.mode==Mode::Gfsk);codecs[n].clear(baud);}
  }
  bool admit(){
    if(!windowStarted||uint32_t(now-windowAt)>=1000){windowStarted=true;windowAt=now;windowResults=0;}
    if(windowResults>=8){++totals.resultDrops;return false;}++windowResults;return true;
  }
  void notify(){++totals.decoded;if(callback)callback(result,context);}
  void deliver(){if(admit())notify();}
  void emitMessage(const Message &message,uint32_t baud,bool /*inverted*/){
    result={};copyText(result.protocol,"POCSAG");result.baud=baud;result.address=message.address;result.function=message.function;
    result.correctedBits=message.corrected;result.codewords=uint16_t(message.count+1);result.truncated=message.truncated;result.framed=true;
    formatText(message,message.function==0,result.text,sizeof(result.text));if(!result.text[0])return;
    copyText(result.encoding,message.function==0?"numeric":message.function==3?"alphanumeric":"unspecified (alpha preview)");copyText(result.integrity,message.truncated?"BCH prefix / truncated":"BCH+parity OK");
    size_t length=0;for(unsigned n=0;n<message.count;++n)length+=size_t(std::snprintf(result.hex+length,sizeof(result.hex)-length,"%s%05X",n?" ":"",unsigned(message.words[n])));
    uint64_t hash=1469598103934665603ULL;auto add=[&](uint8_t b){hash^=b;hash*=1099511628211ULL;};
    for(unsigned n=0;n<4;++n){add(uint8_t(message.address>>(8*n)));add(uint8_t(baud>>(8*n)));}add(message.function);for(const char *p=result.text;*p;++p)add(uint8_t(*p));
    for(unsigned n=0;n<recentCount;++n)if(recent[n].key==hash&&uint32_t(now-recent[n].at)<2000)return;
    if(!admit())return;
    recent[recentNext]={hash,now};recentNext=(recentNext+1)%8;recentCount=std::min(8u,recentCount+1);notify();
  }
  void emitRaw(){
    if(signalDb<-75){rawCount=0;return;}result={};copyText(result.protocol,config.mode==Mode::Gfsk?"GFSK":"FSK");result.baud=config.baud;result.framed=false;
    copyText(result.encoding,"raw bits; arbitrary MSB-first packing");copyText(result.integrity,"unchecked");
    constexpr char prefix[]="Unframed bits: ";std::memcpy(result.text,prefix,sizeof(prefix)-1);
    for(unsigned n=0;n<RawBits;++n)result.text[sizeof(prefix)-1+n]=char('0'+raw[n]);result.text[sizeof(prefix)-1+RawBits]=0;
    size_t length=0;for(unsigned n=0;n<RawBits;n+=8){unsigned byte=0;for(unsigned k=0;k<8;++k)byte=(byte<<1)|raw[n+k];length+=size_t(std::snprintf(result.hex+length,sizeof(result.hex)-length,"%s%02X",n?" ":"",byte));}
    rawCount=0;deliver();
  }
  void bit(unsigned index,float value,bool reliable){
    if(!reliable){if(config.mode==Mode::Pocsag)codecs[index].lose(*this);else rawCount=0;return;}
    const unsigned bit=value<0?1:0;if(config.mode==Mode::Pocsag)codecs[index].push(bit,*this);
    else{raw[rawCount++]=uint8_t((bit^1)^(config.polarity==Polarity::Invert?1:0));if(rawCount==RawBits)emitRaw();}
  }
};
Engine::Impl &Engine::impl(){return *std::launder(reinterpret_cast<Impl*>(storage_));}
const Engine::Impl &Engine::impl() const{return *std::launder(reinterpret_cast<const Impl*>(storage_));}
Engine::Engine(){static_assert(sizeof(Impl)<=StorageBytes,"Increase fixed decoder storage");static_assert(alignof(Impl)<=alignof(Engine),"Decoder storage alignment");new(storage_)Impl;}
Engine::~Engine(){impl().~Impl();}
void Engine::setCallback(ResultCallback callback,void *context){impl().callback=callback;impl().context=context;}
bool Engine::configure(const Config &config){
  if(config.mode!=Mode::Pocsag&&config.mode!=Mode::Fsk&&config.mode!=Mode::Gfsk)return false;
  if(config.polarity!=Polarity::Auto&&config.polarity!=Polarity::Normal&&config.polarity!=Polarity::Invert)return false;
  if(config.bandwidth<1000||config.bandwidth>30000)return false;
  if(config.mode==Mode::Pocsag?config.baud&&config.baud!=512&&config.baud!=1200&&config.baud!=2400:config.baud<100||config.baud>9600)return false;
  auto &s=impl();s.config=config;s.totals={};s.totals.configured=true;s.channel.configure(config.bandwidth);s.dcAlpha=1-std::exp(-1.0f/(SampleRate*.1f));s.powerAlpha=1-std::exp(-1.0f/(SampleRate*.02f));s.windowStarted=false;s.windowResults=0;s.clear(false);return true;
}
void Engine::reset(bool gap){auto &s=impl();if(s.totals.configured)s.clear(gap);}
void Engine::stop(){auto &s=impl();if(s.totals.configured)s.clear(false);s.totals.configured=false;}
void Engine::feed(const int16_t *iq,size_t samples,uint32_t now,bool gap){
  auto &s=impl();if(!s.totals.configured||!iq||!samples)return;s.now=now;if(gap)s.clear(true);
  for(size_t n=0;n<samples;++n){
    s.channel.push(iq[2*n]/32768.0f,iq[2*n+1]/32768.0f);const float i=s.channel.outI,q=s.channel.outQ,power=i*i+q*q;s.power+=s.powerAlpha*(power-s.power);
    float baseband=0;const bool powered=power>1e-12f,reliable=powered&&s.haveFm;
    if(reliable){const float frequency=std::atan2(s.fmI*q-s.fmQ*i,s.fmI*i+s.fmQ*q);s.center+=s.dcAlpha*(frequency-s.center);baseband=frequency-s.center;}
    // Every IQ sample advances every symbol clock, even a zero-power erasure.
    // A fade invalidates differential phase; its first returning sample cannot
    // bridge a stale phase from before the fade or invent a verified symbol.
    s.haveFm=powered;s.fmI=i;s.fmQ=q;
    for(unsigned index=0;index<s.count;++index){
      const bool quiet=s.clocks[index].push(baseband,reliable,[&](float value,bool valid){s.bit(index,value,valid);});
      if(quiet&&s.config.mode==Mode::Pocsag)s.codecs[index].lose(s);
    }
  }
  s.totals.samples+=samples;s.signalDb=10*std::log10(std::max(s.power,1e-12f));
}
Stats Engine::stats() const{
  const auto &s=impl();auto value=s.totals;value.signalDb=s.signalDb;value.baud=s.config.baud;value.frequencyOffsetHz=s.center*SampleRate/(2*Pi);
  if(s.config.mode==Mode::Pocsag)for(unsigned n=0;n<s.count;++n)if(s.codecs[n].locked){value.synchronized=true;value.baud=value.detectedBaud=s.codecs[n].baud;break;}return value;
}
}
