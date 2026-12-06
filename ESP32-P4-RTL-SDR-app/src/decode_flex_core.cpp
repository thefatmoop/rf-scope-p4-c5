// SPDX-License-Identifier: GPL-3.0-or-later
// Real FLEX framing/phase/vector parsing adapted from multimon-ng:
// Copyright 2004,2006,2010 Free Software Foundation, Inc.
// Copyright2015 Craig Shelley;2024 Jason Lingohr.
// FLEX_NEXT corrections by Vasyl Samoilov and the contributors named in its
// source. Pinned revision1885e754688b7190d89250369c2585a7adee9bf4.
// Upstream source links: release-root THIRD_PARTY.md.
// GPL texts: validation/flex-20261107/upstream/COPYING and COPYING.GPL3.
// This bounded port implements ordinary short/long-address alpha/numeric
// pages; unsupported secure/group/fragment formats remain metadata.
#include "decode_flex_core.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

namespace DecodeFlex {
namespace {
constexpr float Pi=3.14159265358979323846f;
constexpr unsigned Words=88;
constexpr unsigned popcount(uint32_t v){unsigned n=0;while(v){v&=v-1;++n;}return n;}
constexpr unsigned gfExp(unsigned index){unsigned value=1;for(unsigned n=0;n<index%31;++n){value<<=1;if(value&32)value^=0x25;}return value;}
constexpr std::array<uint16_t,31> makeBitSyndromes(){std::array<uint16_t,31> table{};for(unsigned n=0;n<31;++n)table[n]=uint16_t((gfExp(30-n)<<5)|gfExp(3*(30-n)));return table;}
constexpr auto BitSyndromes=makeBitSyndromes();
constexpr uint16_t syndrome(uint32_t word){
  unsigned key=0;for(unsigned bit=0;bit<31;++bit)if(word&(1u<<bit))key^=BitSyndromes[bit];
  return uint16_t(key|((popcount(word)&1)<<10));
}
// At syndrome zero the empty mask is a clean word. All other empty entries
// are uncorrectable; every populated mask contains exactly one or two bits.
constexpr std::array<uint32_t,2048> makeCorrections(){
  std::array<uint32_t,2048> table{};
  for(unsigned a=0;a<32;++a){const uint32_t one=1u<<a;table[syndrome(one)]=one;for(unsigned b=a+1;b<32;++b){const uint32_t two=one^(1u<<b);table[syndrome(two)]=two;}}
  return table;
}
constexpr auto Corrections=makeCorrections();
template<size_t N>void text(char(&out)[N],const char*value){std::snprintf(out,N,"%s",value);}
unsigned nibbleSum(uint32_t value){unsigned sum=0;for(unsigned n=0;n<6;++n){sum+=value&15;value>>=4;}return sum&15;}
unsigned octetSum(uint32_t value){return(value&255)+((value>>8)&255)+((value>>16)&31);}
bool longFirst(uint32_t value){return(value>=1&&value<=0x8000)||(value>=0x1f7fff&&value<=0x1ffffe);}
bool longCapcode(uint32_t first,uint32_t second,uint64_t&capcode){
  // ARIB STD-43A Table3.8.2.2-1, independently recorded in multimon-ng
  // FLEX_NEXT. The common set1-2 also matches PDW's corrected2068480 offset.
  // Do not use the legacy one-formula shortcut for the other four sets.
  if(first>=1&&first<=32768&&second>=2064383&&second<=2097150)
    capcode=uint64_t(first)+uint64_t(2097151-second)*32768+2068480;
  else if(first>=1&&first<=32768&&second>=1966081&&second<=2031616)
    capcode=uint64_t(first)+uint64_t(second-1933312)*32768+2068480;
  else if(first>=2064383&&first<=2097150&&second>=1966081&&second<=2031616)
    capcode=uint64_t(first-2064383)+uint64_t(second-1867776)*32768+2068479;
  else return false;
  return capcode>0&&capcode<=4297068542ULL;
}
struct Channel {
  float taps[33]{},re[66]{},im[66]{},outI=0,outQ=0;unsigned index=0;
  void clear(){std::fill(re,re+66,0);std::fill(im,im+66,0);index=0;outI=outQ=0;}
  void configure(uint32_t bandwidth){
    const float cutoff=std::min(float(SampleRate)*.45f,float(bandwidth)*.48f);float sum=0;
    for(unsigned n=0;n<33;++n){const float x=2*cutoff/SampleRate*(int(n)-16),sinc=std::fabs(x)<1e-9f?1:std::sin(Pi*x)/(Pi*x),window=.42f-.5f*std::cos(2*Pi*n/32)+.08f*std::cos(4*Pi*n/32);taps[n]=2*cutoff/SampleRate*sinc*window;sum+=taps[n];}
    for(auto&tap:taps)tap/=sum;clear();
  }
  void push(float i,float q){
    if(++index==33)index=0;re[index]=re[index+33]=i;im[index]=im[index+33]=q;outI=outQ=0;
    for(unsigned n=0;n<33;++n){outI+=taps[n]*re[index+33-n];outQ+=taps[n]*im[index+33-n];}
  }
};
}

bool decodeCodeword(uint32_t raw,uint32_t&data,uint8_t&correctedBits){
  const uint16_t key=syndrome(raw);const uint32_t mask=Corrections[key];
  if(key&&!mask)return false;
  const uint32_t corrected=raw^mask;if(syndrome(corrected))return false;
  data=corrected&0x1fffffu;correctedBits=uint8_t(popcount(mask));return true;
}

struct Engine::Impl {
  enum class State:uint8_t{Hunt,Fiw,Sync2,Data};
  Config config;Stats totals;ResultCallback callback=nullptr;void*context=nullptr;
  Channel channel;Result result;
  uint32_t words[4][Words]{},phaseDecoded[4][Words]{};uint8_t phaseCorrected[4][Words]{};bool phaseValid[4][Words]{};
  uint32_t*decoded=nullptr;uint8_t*corrected=nullptr;bool*valid=nullptr;
  uint64_t emitted[4]{};unsigned availableWords=0,processedWords=0,currentPhase=0,currentAddress=0;
  State state=State::Hunt;
  uint64_t syncRegister=0,lockRegister=0;
  uint32_t fiwRaw=0,fiw=0,now=0,resultWindow=0,windowResults=0;
  unsigned symbolRate=1600,levels=2,skip=0,fiwBits=0,dataCount=0,dataBits=0,toggle=0;
  unsigned fiwCorrected=0,sync2Count=0,sync2Shift=0,sync2First=0;
  float phase=0,dc=0,envelope=0,envelopeSum=0,previousSample=0;
  float lastI=0,lastQ=0,power=0;
  unsigned envelopeCount=0,votes[4]{},noCrossing=0,nonconsecutive=0;
  bool locked=false,inverted=false,haveFm=false,haveWindow=false,erasing=false;

  void hunt(bool unlock=false){
    state=State::Hunt;syncRegister=0;symbolRate=1600;levels=2;fiwRaw=fiw=skip=fiwBits=0;totals.synchronized=false;
    if(unlock){locked=false;lockRegister=0;envelope=envelopeSum=0;envelopeCount=0;}
  }
  void clear(bool gap){
    if(gap)++totals.gaps;channel.clear();hunt(true);phase=dc=previousSample=lastI=lastQ=power=0;haveFm=false;
    std::fill(votes,votes+4,0);noCrossing=nonconsecutive=0;haveWindow=false;windowResults=0;erasing=false;
  }
  bool fix(uint32_t raw,uint32_t&data,uint8_t&bits){
    if(popcount(raw)&1)++totals.parityErrors;
    if(!decodeCodeword(raw,data,bits)){++totals.bchErrors;return false;}
    ++totals.codewords;return true;
  }
  void emit(){
    emitted[currentPhase]|=uint64_t(1)<<currentAddress;
    if(!haveWindow||uint32_t(now-resultWindow)>=1000){haveWindow=true;resultWindow=now;windowResults=0;}
    if(windowResults>=8){++totals.resultDrops;return;}++windowResults;
    if(result.supported)++totals.decoded;else ++totals.unsupported;
    if(callback)callback(result,context);
  }
  void baseResult(unsigned phaseIndex,unsigned addressIndex,unsigned vectorIndex){
    result={};text(result.protocol,"FLEX");result.symbolRate=symbolRate;result.levels=uint8_t(levels);
    result.baud=symbolRate*(levels==4?2:1);result.phase=uint8_t(phaseIndex);result.fiw=fiw;
    result.cycle=uint8_t((fiw>>4)&15);result.frame=uint8_t((fiw>>8)&127);result.biw=decoded[0];result.vector=decoded[vectorIndex];
    result.messageType=uint8_t((result.vector>>4)&7);result.framed=true;
    result.correctedBits=uint16_t(fiwCorrected+corrected[0]+corrected[addressIndex]+corrected[vectorIndex]);result.codewords=4;
    const uint32_t aw=decoded[addressIndex];if(aw>=0x8001&&aw<=0x1e0000)result.address=aw-0x8000;
    std::snprintf(result.hex,sizeof(result.hex),"%06X %06X %06X",unsigned(decoded[0]),unsigned(aw),unsigned(result.vector));
  }
  void appendWord(uint32_t value){
    const size_t length=std::strlen(result.hex);if(length+8<sizeof(result.hex))std::snprintf(result.hex+length,sizeof(result.hex)-length," %06X",unsigned(value));else result.truncated=true;
  }
  void appendChar(unsigned value){
    if(value==3)return;const size_t length=std::strlen(result.text);
    if(length+1>=sizeof(result.text)){result.truncated=true;return;}
    if(value==9||value==10||value==13)result.text[length]=' ';
    else if(value>=32&&value<127)result.text[length]=char(value);
    else if(length+4<sizeof(result.text)){result.text[length]=char(0xef);result.text[length+1]=char(0xbf);result.text[length+2]=char(0xbd);result.text[length+3]=0;return;}
    else{result.truncated=true;return;}
    result.text[length+1]=0;
  }
  bool bodyValid(unsigned first,unsigned count,unsigned minimum){
    if(!count||first<minimum||first>=Words||count>Words-first){++totals.vectorErrors;return false;}
    if(first+count>availableWords)return false;
    for(unsigned n=first;n<first+count;++n)if(!valid[n])return false;
    for(unsigned n=first;n<first+count;++n){result.correctedBits+=corrected[n];++result.codewords;appendWord(decoded[n]);}
    return true;
  }
  void alpha(unsigned headerIndex,unsigned first,unsigned count,unsigned minimum){
    if(!count||!bodyValid(headerIndex,1,0)||!bodyValid(first,count,minimum))return;
    const uint32_t header=decoded[headerIndex];const unsigned fragment=(header>>11)&3,continuation=(header>>10)&1;
    result.fragmented=fragment!=3||continuation;
    unsigned sum=octetSum(header&~0x3ffu);for(unsigned n=first;n<first+count;++n)sum+=octetSum(decoded[n]);
    if((header&1023)!=((~sum)&1023)){++totals.vectorErrors;return;}
    if(result.fragmented){text(result.encoding,"fragment; reassembly unsupported");text(result.integrity,"BCH+parity+K; fragment");emit();return;}
    unsigned signatureSum=0,signature=decoded[first]&127;
    for(unsigned n=first;n<first+count;++n){
      const uint32_t word=decoded[n];for(unsigned slot=(n==first?1:0);slot<3;++slot){const unsigned ch=(word>>(slot*7))&127;if(ch!=3)signatureSum+=ch;appendChar(ch);}
    }
    if(signature!=((~signatureSum)&127)){++totals.vectorErrors;return;}
    text(result.encoding,"alphanumeric");text(result.integrity,"BCH+parity+K+S OK");result.supported=true;emit();
  }
  void numeric(unsigned body0,unsigned first,unsigned count,unsigned minimum){
    if(!bodyValid(body0,1,0)||(count&&!bodyValid(first,count,minimum)))return;
    unsigned sum=octetSum(decoded[body0]&~3u);for(unsigned n=first;n<first+count;++n)sum+=octetSum(decoded[n]);sum&=255;
    const unsigned expected=(~((sum&63)+(sum>>6)))&63,received=((decoded[body0]&3)<<4)|((result.vector>>17)&15);
    if(expected!=received){++totals.vectorErrors;return;}
    if(result.messageType==7&&(decoded[body0]&(1u<<9))){text(result.encoding,"numeric ID-ROM unsupported");text(result.integrity,"BCH+parity+K; unsupported");emit();return;}
    constexpr char digits[]="0123456789.U -][";
    unsigned digit=0,bits=0,skipBits=result.messageType==7?10:2;
    for(unsigned n=0;n<count+1;++n)for(unsigned k=0;k<21;++k){
      const uint32_t word=decoded[n?first+n-1:body0];
      if(skipBits){--skipBits;continue;}digit|=((word>>k)&1u)<<bits;
      if(++bits==4){appendChar(unsigned(digits[digit]));digit=bits=0;}
    }
    size_t length=std::strlen(result.text);while(length&&result.text[length-1]==' ')result.text[--length]=0;
    text(result.encoding,result.messageType==3?"numeric":result.messageType==4?"special numeric":"numbered numeric");
    text(result.integrity,"BCH+parity+K OK");result.supported=true;emit();
  }
  void phaseResult(unsigned index){
    decoded=phaseDecoded[index];corrected=phaseCorrected[index];valid=phaseValid[index];
    for(unsigned n=processedWords;n<availableWords;++n)valid[n]=fix(words[index][n],decoded[n],corrected[n]);
    if(!valid[0])return;
    const uint32_t biw=decoded[0];if(!biw||biw==0x1fffff)return;
    if(nibbleSum(biw)!=15){++totals.vectorErrors;return;}
    const unsigned addressStart=((biw>>8)&3)+1,vectorStart=(biw>>10)&63;
    if(vectorStart<addressStart||vectorStart+(vectorStart-addressStart)>Words){++totals.vectorErrors;return;}
    const unsigned vectorEnd=vectorStart+(vectorStart-addressStart);
    if(vectorEnd>availableWords)return;
    // A damaged first address cannot safely tell us whether it consumes one
    // or two address/vector slots. Discard this phase instead of guessing.
    for(unsigned a=addressStart;a<vectorStart;++a)if(!valid[a])return;
    for(unsigned next=addressStart;next<vectorStart;){
      const unsigned a=next,v=vectorStart+a-addressStart;const uint32_t aw=decoded[a];const bool isLong=longFirst(aw);
      next+=isLong?2:1;
      if(emitted[index]&(uint64_t(1)<<a))continue;
      if(!valid[v]||!aw||aw==0x1fffff)continue;
      // Only the first VIW carries the four-bit vector checksum. A long
      // address's second vector word is message body data (Vy), not a VIW.
      if(nibbleSum(decoded[v])!=15){++totals.vectorErrors;continue;}
      uint64_t capcode=0;
      if(isLong){
        if(a+1>=vectorStart||v+1>=vectorEnd){++totals.vectorErrors;continue;}
        if(!valid[v+1]||!longCapcode(aw,decoded[a+1],capcode)){++totals.vectorErrors;continue;}
      }
      currentPhase=index;currentAddress=a;baseResult(index,a,v);const uint32_t vector=decoded[v];result.longAddress=isLong;
      if(isLong){result.address=capcode;result.correctedBits+=corrected[a+1];++result.codewords;appendWord(decoded[a+1]);}
      else if(aw<0x8001||aw>0x1e0000){text(result.encoding,"address format unsupported");text(result.integrity,"BCH+parity; unsupported");emit();continue;}
      const unsigned first=(vector>>7)&127;
      if(result.messageType==5){
        const unsigned count=(vector>>14)&127;if(count<2){++totals.vectorErrors;continue;}
        alpha(isLong?v+1:first,isLong?first:first+1,count-1,isLong?1:vectorEnd);
      }else if(result.messageType==3||result.messageType==4||result.messageType==7){
        const unsigned count=((vector>>14)&7)+1;
        numeric(isLong?v+1:first,isLong?first:first+1,count-1,isLong?1:vectorEnd);
      }else{text(result.encoding,"message type unsupported");text(result.integrity,"BCH+parity; unsupported");emit();}
    }
  }
  void dataSymbol(unsigned symbol){
    const unsigned a=symbol>1,b=(symbol==1||symbol==2),index=((dataBits>>5)&~7u)|(dataBits&7);
    if(index>=Words){++totals.vectorErrors;hunt();return;}
    const unsigned pair=symbolRate==1600?0:toggle;
    const unsigned phaseA=pair?2:0,phaseB=symbolRate==1600?2:(pair?3:1);
    words[phaseA][index]=(words[phaseA][index]>>1)|(a?0x80000000u:0);
    if(levels==4)words[phaseB][index]=(words[phaseB][index]>>1)|(b?0x80000000u:0);
    if(symbolRate==1600||toggle)++dataBits;toggle^=1;
    ++dataCount;
    if(dataBits&&!(dataBits&255)&&(symbolRate==1600||!toggle)){
      availableWords=dataBits/32;phaseResult(0);if(symbolRate==3200||levels==4)phaseResult(2);if(symbolRate==3200&&levels==4){phaseResult(1);phaseResult(3);}processedWords=availableWords;
    }
    if(dataCount==symbolRate*1760/1000)hunt();
  }
  bool findSync(bool invert){
    const uint64_t value=invert?~syncRegister:syncRegister;
    const uint32_t marker=uint32_t(value>>16);const unsigned high=unsigned(value>>48),low=unsigned(~value)&65535;
    if(popcount(marker^0xa6c6aaaa)>3||popcount(high^low)>3)return false;
    struct Mode{unsigned code,symbols,levels;};constexpr Mode modes[]={{0x870c,1600,2},{0xb068,1600,4},{0x7b18,3200,2},{0xdea0,3200,4},{0x4c7c,3200,4}};
    int selected=-1;unsigned best=4;bool tied=false;
    for(unsigned n=0;n<5;++n){const unsigned distance=popcount(high^modes[n].code);if(distance<best){selected=int(n);best=distance;tied=false;}else if(distance==best)tied=true;}
    if(selected<0||tied)return false;const auto mode=modes[selected];const unsigned rate=mode.symbols*(mode.levels==4?2:1);
    if(config.baud&&config.baud!=rate)return false;
    inverted=invert;symbolRate=1600;levels=mode.levels;totals.detectedRate=rate;totals.levels=levels;
    // Payload clock changes only after the32-bit FIW, always sent at1600.
    payloadRate=mode.symbols;state=State::Fiw;skip=16;fiwBits=fiwRaw=0;totals.synchronized=true;++totals.syncs;return true;
  }
  unsigned payloadRate=1600;
  void symbol(unsigned rawSymbol){
    if(state==State::Hunt){
      syncRegister=(syncRegister<<1)|(rawSymbol<2);
      if(config.polarity!=Polarity::Invert&&findSync(false))return;
      if(config.polarity!=Polarity::Normal)findSync(true);return;
    }
    const unsigned value=inverted?3-rawSymbol:rawSymbol;
    if(state==State::Fiw){
      if(skip){--skip;return;}fiwRaw=(fiwRaw>>1)|(value>1?0x80000000u:0);
      if(++fiwBits<32)return;uint8_t fixed=0;
      if(!fix(fiwRaw,fiw,fixed)||nibbleSum(fiw)!=15){++totals.fiwErrors;hunt();return;}
      fiwCorrected=fixed;symbolRate=payloadRate;state=State::Sync2;sync2Count=sync2Shift=sync2First=0;return;
    }
    if(state==State::Sync2){
      const unsigned bitA=value>1,bitB=value==1||value==2;
      sync2Shift=((sync2Shift<<(levels==4?2:1))|(levels==4?(bitA<<1)|bitB:bitA))&65535;
      const unsigned length=symbolRate*25/1000;
      if(++sync2Count==length/2)sync2First=sync2Shift;
      if(sync2Count<length)return;
      if(popcount(sync2First^0xed84u)>2||popcount(sync2Shift^0x127bu)>2){++totals.vectorErrors;hunt();return;}
      std::memset(words,0,sizeof(words));std::memset(emitted,0,sizeof(emitted));dataCount=dataBits=toggle=availableWords=processedWords=0;state=State::Data;++totals.frames;return;
    }
    dataSymbol(value);
  }
  void demod(float sample){
    if(state==State::Hunt)dc+=(sample-dc)/(SampleRate*.01f+1);sample-=dc;
    if(locked&&state==State::Hunt){envelopeSum+=std::fabs(sample);if(++envelopeCount>SampleRate){envelopeSum*=.5f;envelopeCount/=2;}envelope=envelopeSum/std::max(1u,envelopeCount);}
    if(phase>.1f&&phase<.9f){const unsigned value=sample>0?(sample>envelope*.667f?3:2):(sample<-envelope*.667f?0:1);++votes[value];}
    if((previousSample<0)!=(sample<0)){
      const float error=phase<.5f?phase:phase-1;phase-=error*(locked?.045f:.05f);
      if(phase>.1f&&phase<.9f){if(++nonconsecutive>20&&locked)hunt(true);}else nonconsecutive=0;
      noCrossing=0;
    }
    previousSample=sample;phase+=float(symbolRate)/SampleRate;
    if(phase<1)return;phase-=1;unsigned value=0;for(unsigned n=1;n<4;++n)if(votes[n]>votes[value])value=n;
    std::fill(votes,votes+4,0);nonconsecutive=0;
    if(locked)symbol(value);
    else{
      lockRegister=(lockRegister<<2)|(value^1);constexpr uint64_t mask=(uint64_t(1)<<48)-1,pattern=0x6666666666666666ULL;
      if(!((lockRegister^pattern)&mask)||!((~lockRegister^pattern)&mask)){locked=true;syncRegister=0;envelopeSum=0;envelopeCount=0;}
    }
    if(++noCrossing>100)hunt(true);
  }
  void feed(const int16_t*iq,size_t count,uint32_t at){
    now=at;
    for(size_t n=0;n<count;++n){
      const float i=iq[n*2]/32768.0f,q=iq[n*2+1]/32768.0f;power+=(i*i+q*q-power)*.001f;channel.push(i,q);
      const float re=channel.outI,im=channel.outQ;
      // Exact zero input, or a nearzero filtered phasor, has no defined phase.
      // Never atan2(0,0) or bridge a discriminator pair across this erasure.
      // The threshold is far below one signed-I16 LSB, not a noise squelch.
      if((i==0&&q==0)||re*re+im*im<=1e-20f){
        if(!erasing){++totals.erasures;hunt(true);channel.clear();std::fill(votes,votes+4,0);previousSample=0;noCrossing=nonconsecutive=0;}
        erasing=true;haveFm=false;lastI=lastQ=0;
        phase+=1600.0f/SampleRate;if(phase>=1)phase-=1;continue;
      }
      erasing=false;
      if(haveFm){const float dot=re*lastI+im*lastQ,cross=im*lastI-re*lastQ;demod(std::atan2(cross,dot)*(SampleRate/(2*Pi)));}
      haveFm=true;lastI=re;lastQ=im;
    }
    totals.samples+=count;totals.signalDb=10*std::log10(std::max(1e-12f,power));totals.frequencyOffsetHz=dc;
  }
};

Engine::Impl&Engine::impl(){return*reinterpret_cast<Impl*>(storage_);}const Engine::Impl&Engine::impl()const{return*reinterpret_cast<const Impl*>(storage_);}
Engine::Engine(){static_assert(sizeof(Impl)<=StorageBytes,"FLEX fixed storage");new(storage_)Impl;}
Engine::~Engine(){impl().~Impl();}
void Engine::setCallback(ResultCallback callback,void*context){impl().callback=callback;impl().context=context;}
bool Engine::configure(const Config&config){
  if((config.baud&&config.baud!=1600&&config.baud!=3200&&config.baud!=6400)||config.bandwidth<12000||config.bandwidth>30000||unsigned(config.polarity)>2)return false;
  auto&p=impl();p.config=config;p.totals={};p.channel.configure(config.bandwidth);p.totals.configured=true;p.clear(false);return true;
}
void Engine::stop(){auto&p=impl();p.clear(false);p.totals.configured=false;}
void Engine::reset(bool gap){impl().clear(gap);}
void Engine::feed(const int16_t*iq,size_t count,uint32_t now,bool gap){auto&p=impl();if(!p.totals.configured||!iq||!count)return;if(gap)p.clear(true);p.feed(iq,count,now);}
Stats Engine::stats()const{return impl().totals;}
}
