// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../../src/decode_data_core.h"
#include "independent_vectors.h"
#include <algorithm>
#include <cmath>
#include <cstring>

// Explicit diagnostic: generated, known packets become continuous-phase NFM
// IQ and pass through the real channel/anti-alias frontend and protocol DSP.
// No speaker output, network, radio transmission or private captured payload.
namespace DecodeDataSelfTest {
struct Report {
  uint32_t passed=0,failed=0,firstFailure=0,frames=0,inputBlocks=0,maxPushUs=0;
  uint32_t aprsFrames=0,sameFrames=0,dtmfFrames=0,cooperations=0;
  uint64_t totalPushUs=0;
};
inline void check(Report &r,bool good,uint32_t id){if(good)++r.passed;else{++r.failed;if(!r.firstFailure)r.firstFailure=id;}}
struct Context {Report &r;DecodeData::Mode mode=DecodeData::Mode::Aprs;char digit=0;bool ended=false;};
inline void received(const DecodeData::Result &result,void *user){
  auto &c=*static_cast<Context*>(user);auto &r=c.r;++r.frames;
  if(c.mode==DecodeData::Mode::Aprs){++r.aprsFrames;
    check(r,!std::strcmp(result.protocol,"APRS")&&result.verified&&result.framed&&!result.truncated,1000+r.frames);
    check(r,std::strstr(result.text,"N0CALL-1")&&std::strstr(result.text,"RF-SCOPE AFSK TEST")&&!std::strcmp(result.integrity,"AX.25 FCS16 OK"),1100+r.frames);
    check(r,std::strlen(result.hex)==sizeof(DecodeDataFixtures::AprsFrame)*2,1200+r.frames);
  }else if(c.mode==DecodeData::Mode::Same){++r.sameFrames;
    check(r,!std::strcmp(result.protocol,"SAME")&&!result.verified&&result.framed&&!result.truncated,1300+r.frames);
    check(r,std::strstr(result.text,DecodeDataFixtures::SameHeader)!=nullptr,1400+r.frames);
    check(r,(std::strstr(result.text,"ENDED ")!=nullptr)==c.ended,1500+r.frames);
  }else{++r.dtmfFrames;
    check(r,!std::strcmp(result.protocol,"DTMF")&&!result.verified&&!result.framed,1600+r.frames);
    check(r,result.text[0]==c.digit&&!result.text[1]&&std::strstr(result.integrity,"no CRC"),1700+r.frames);
  }
}
struct Synth {
  DecodeData::Engine &engine;Report &report;void(*cooperate)();uint32_t(*clock)();
  int16_t sine[1024]{},iq[448]{};unsigned filled=0;uint64_t total=0,waveSamples=0,waveBits=0;
  uint32_t audioPhase=0,rfPhase=0;bool tone=true;uint32_t random=0x8472193u;
  Synth(DecodeData::Engine &e,Report &r,void(*yield)(),uint32_t(*timer)()):engine(e),report(r),cooperate(yield),clock(timer){for(unsigned n=0;n<1024;++n)sine[n]=int16_t(std::lround(32767*std::sin(6.283185307179586*n/1024)));}
  float oscillator(uint32_t &phase,double hz){phase+=uint32_t(hz*(4294967296.0/32000));return sine[phase>>22]/32768.0f;}
  void flush(){
    if(!filled)return;const uint32_t begin=clock?clock():0;engine.feed(iq,filled,1000+uint32_t(total*1000/32000));
    const uint32_t elapsed=clock?uint32_t(clock()-begin):0;report.maxPushUs=std::max(report.maxPushUs,elapsed);report.totalPushUs+=elapsed;++report.inputBlocks;filled=0;
    if(cooperate){cooperate();++report.cooperations;}
  }
  void audio(float value){
    // RF deviation is5kHz times the normalized data waveform. Phase remains
    // continuous across audio blocks, tone transitions and packet boundaries.
    const int64_t increment=int64_t(double(value)*5000*(4294967296.0/32000));rfPhase+=uint32_t(increment);
    const unsigned index=rfPhase>>22;iq[filled*2]=int16_t(sine[(index+256)&1023]*.55f);iq[filled*2+1]=int16_t(sine[index]*.55f);++filled;++total;if(filled==224)flush();
  }
  void quiet(unsigned milliseconds){for(uint32_t n=0;n<milliseconds*32;++n)audio(0);}
  void zeroIq(unsigned milliseconds){for(unsigned n=0;n<milliseconds*32;++n){iq[filled*2]=iq[filled*2+1]=0;++filled;++total;if(filled==224)flush();}flush();}
  void emitBit(bool value,uint32_t numerator,uint32_t denominator,double mark,double space){
    ++waveBits;const uint64_t end=(waveBits*32000*denominator+numerator-1)/numerator;
    while(waveSamples<end){audio(.55f*oscillator(audioPhase,value?mark:space));++waveSamples;}
  }
  void beginWave(){waveBits=waveSamples=0;}
  void afskBit(unsigned value){if(!value)tone=!tone;emitBit(tone,1200,1,1200,2200);}
  void flag(){for(unsigned n=0;n<8;++n)afskBit((0x7e>>n)&1);}
  void aprs(const uint8_t *frame,size_t bytes,unsigned gap=0){
    beginWave();tone=true;for(unsigned n=0;n<24;++n)flag();unsigned ones=0;
    for(size_t n=0;n<bytes;++n){
      if(gap&&n==bytes/2){if(gap==1){flush();engine.reset(true);}else zeroIq(20);}
      for(unsigned k=0;k<8;++k){const unsigned value=(frame[n]>>k)&1;afskBit(value);ones=value?ones+1:0;if(ones==5){afskBit(0);ones=0;}}
    }
    for(unsigned n=0;n<4;++n)flag();quiet(150);flush();
  }
  void same(const char *header){
    beginWave();for(unsigned byte=0;byte<16+std::strlen(header);++byte){const uint8_t value=byte<16?0xab:uint8_t(header[byte-16]);for(unsigned k=0;k<8;++k)emitBit((value>>k)&1,3125,6,2083.333333333333,1562.5);}
    quiet(250);flush();
  }
  void dtmf(const DecodeDataFixtures::Tone &tone,unsigned milliseconds=100,float row=.28f,float column=.28f){
    uint32_t first=0,second=0;for(unsigned n=0;n<milliseconds*32;++n)audio(row*oscillator(first,tone.row)+column*oscillator(second,tone.column));flush();
  }
  void noise(unsigned milliseconds){
    for(unsigned n=0;n<milliseconds*32;++n){random^=random<<13;random^=random>>17;random^=random<<5;audio((int32_t(random)/2147483648.0f)*.5f);}flush();
  }
};
inline void runFixtureTests(DecodeData::Engine &engine,Report &r,void(*yield)(),uint32_t(*clock)(),DecodeData::ResultCallback productionCallback=nullptr,void *productionContext=nullptr){
  using namespace DecodeData;Context context{r};engine.setCallback(received,&context);Synth synth(engine,r,yield,clock);Config config;config.bandwidth=25000;
  check(r,engine.configure(config),1);check(r,engine.stats().configured,2);
  Config invalid=config;invalid.bandwidth=6250;check(r,!engine.configure(invalid)&&engine.stats().configured,3);invalid=config;invalid.mode=Mode(99);check(r,!engine.configure(invalid),4);
  context.mode=Mode::Aprs;unsigned before=r.frames;synth.aprs(DecodeDataFixtures::AprsFrame,sizeof(DecodeDataFixtures::AprsFrame));check(r,r.frames==before+1,10);
  before=r.frames;synth.aprs(DecodeDataFixtures::AprsBadFcs,sizeof(DecodeDataFixtures::AprsBadFcs));check(r,r.frames==before,11);
  before=r.frames;synth.aprs(DecodeDataFixtures::AprsFrame,sizeof(DecodeDataFixtures::AprsFrame),true);check(r,r.frames==before&&engine.stats().gaps==1,12);
  before=r.frames;synth.aprs(DecodeDataFixtures::AprsFrame,sizeof(DecodeDataFixtures::AprsFrame),2);check(r,r.frames==before&&engine.stats().erasures>0,15);
  before=r.frames;synth.noise(700);check(r,r.frames==before,13);
  // An explicit discontinuity may discard one unmatched32k sample. Test the
  // physical rate bounds, not a continuous-stream counter identity acrossgaps.
  {const auto stats=engine.stats();check(r,stats.audioSamples*2<=stats.samples&&stats.samples-stats.audioSamples*2<=stats.gaps+1,14);}
  context.mode=config.mode=Mode::Same;check(r,engine.configure(config),20);before=r.frames;
  synth.same(DecodeDataFixtures::SameHeader);check(r,r.frames==before,21);
  synth.same(DecodeDataFixtures::SameHeader);check(r,r.frames==before+1,22);
  synth.same(DecodeDataFixtures::SameHeader);check(r,r.frames==before+1,23);
  context.ended=true;synth.same("NNNN");check(r,r.frames==before+2,24);context.ended=false;
  engine.reset(true);before=r.frames;for(unsigned n=0;n<3;++n)synth.same(DecodeDataFixtures::SameBadTimestamp);check(r,r.frames==before,25);
  engine.reset(true);synth.same(DecodeDataFixtures::SameHeader);engine.reset(true);synth.same(DecodeDataFixtures::SameHeader);check(r,r.frames==before,26);
  before=r.frames;synth.noise(700);check(r,r.frames==before,27);
  context.mode=config.mode=Mode::Dtmf;check(r,engine.configure(config),30);before=r.frames;
  for(const auto &tone:DecodeDataFixtures::Tones){context.digit=tone.digit;const unsigned start=r.frames;synth.dtmf(tone);synth.quiet(100);synth.flush();check(r,r.frames==start+1,100+unsigned(tone.digit));}
  check(r,r.frames==before+16,31);context.digit='5';before=r.frames;synth.dtmf(DecodeDataFixtures::Tones[5],500);check(r,r.frames==before+1,32);synth.quiet(120);synth.flush();synth.dtmf(DecodeDataFixtures::Tones[5]);check(r,r.frames==before+2,33);
  synth.quiet(120);synth.flush();before=r.frames;synth.dtmf(DecodeDataFixtures::Tones[5],250,.5f,0);synth.quiet(120);synth.flush();check(r,r.frames==before,34);
  synth.dtmf(DecodeDataFixtures::Tones[5],250,.5f,.03f);synth.quiet(120);synth.flush();check(r,r.frames==before,35);
  synth.noise(700);check(r,r.frames==before,36);
  engine.reset(true);check(r,engine.stats().gaps==1,37);engine.stop();check(r,!engine.stats().configured,38);
  const auto samples=engine.stats().samples;int16_t zero[4]{};engine.feed(zero,2,0);check(r,engine.stats().samples==samples,39);
  engine.setCallback(productionCallback,productionContext);
}
}
