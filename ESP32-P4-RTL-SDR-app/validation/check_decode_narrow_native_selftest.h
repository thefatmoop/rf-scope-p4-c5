// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../src/decode_narrow_core.h"
#include "check_decode_narrow_native_data.h"
#include <algorithm>
#include <cstring>

// Explicit diagnostic only: run on the low-priority device decoder worker,
// never the UI/USB/HTTP task or startup path. IQ8 is expanded in224-sample
// blocks (~900 bytes of stack). The real engine performs all demodulation,
// timing, BCH and payload checks. Cleanup stops it and restores the callback;
// a previously selected live decoder is deliberately not restarted.
namespace DecodeNarrowSelfTest {
struct Report {
  uint32_t passed=0,failed=0,firstFailure=0,frames=0,inputBlocks=0;
  uint32_t maxPushUs=0,cooperations=0,pocsagFrames=0,fskFrames=0,gfskFrames=0,rawMatches=0;
  uint64_t totalPushUs=0;
};
inline void check(Report &r,bool good,uint32_t id){if(good)++r.passed;else{++r.failed;if(!r.firstFailure)r.firstFailure=id;}}
struct Context {Report &report;DecodeNarrow::Mode mode=DecodeNarrow::Mode::Pocsag;bool truncated=false;};
inline void received(const DecodeNarrow::Result &value,void *opaque){
  auto &context=*static_cast<Context*>(opaque);auto &r=context.report;++r.frames;
  if(context.mode==DecodeNarrow::Mode::Pocsag){
    ++r.pocsagFrames;check(r,!std::strcmp(value.protocol,"POCSAG")&&value.framed&&value.baud==1200&&value.address==1234560&&value.function==3,1000+r.frames);
    check(r,!std::strcmp(value.text,ExpectedPocsagText)&&value.correctedBits==4&&value.truncated==context.truncated&&!std::strcmp(value.integrity,context.truncated?"BCH prefix / truncated":"BCH+parity OK"),1100+r.frames);
  }else{
    if(context.mode==DecodeNarrow::Mode::Fsk)++r.fskFrames;else ++r.gfskFrames;
    const char *protocol=context.mode==DecodeNarrow::Mode::Fsk?"FSK":"GFSK";
    check(r,!std::strcmp(value.protocol,protocol)&&!value.framed&&value.baud==1200&&!std::strcmp(value.integrity,"unchecked")&&std::strlen(value.hex)==47,1200+r.frames);
    constexpr char prefix[]="Unframed bits: ";const bool bits=std::strlen(value.text)==sizeof(prefix)-1+128&&!std::strncmp(value.text,prefix,sizeof(prefix)-1);
    check(r,bits,1300+r.frames);if(bits&&std::strstr(ExpectedGenericBits,value.text+sizeof(prefix)-1))++r.rawMatches;
  }
}
inline void feedFixture(DecodeNarrow::Engine &engine,const int8_t *iq,size_t samples,Report &report,void(*cooperate)(),uint32_t(*clockUs)()){
  int16_t block[224*2];
  for(size_t at=0;at<samples;at+=224){
    const size_t count=std::min(size_t(224),samples-at);for(size_t n=0;n<count*2;++n)block[n]=int16_t(int(iq[at*2+n])*256);
    const uint32_t began=clockUs?clockUs():0;engine.feed(block,count,1000+uint32_t(at*1000/DecodeNarrow::SampleRate));const uint32_t elapsed=clockUs?uint32_t(clockUs()-began):0;
    report.totalPushUs+=elapsed;report.maxPushUs=std::max(report.maxPushUs,elapsed);++report.inputBlocks;if(cooperate){cooperate();++report.cooperations;}
  }
}
inline void feedSilence(DecodeNarrow::Engine &engine,size_t samples,size_t start,bool gap,Report &report,void(*cooperate)(),uint32_t(*clockUs)()){
  int16_t block[224*2]{};
  for(size_t at=0;at<samples;at+=224){
    const size_t count=std::min(size_t(224),samples-at);const uint32_t began=clockUs?clockUs():0;
    engine.feed(block,count,1000+uint32_t((start+at)*1000/DecodeNarrow::SampleRate),gap&&!at);
    const uint32_t elapsed=clockUs?uint32_t(clockUs()-began):0;report.totalPushUs+=elapsed;report.maxPushUs=std::max(report.maxPushUs,elapsed);++report.inputBlocks;
    if(cooperate){cooperate();++report.cooperations;}
  }
}
inline bool runFixtureTests(DecodeNarrow::Engine &engine,Report &report,void(*cooperate)()=nullptr,uint32_t(*clockUs)()=nullptr,DecodeNarrow::ResultCallback productionCallback=nullptr,void *productionContext=nullptr){
  struct Restore {DecodeNarrow::Engine &engine;DecodeNarrow::ResultCallback callback;void *context;~Restore(){engine.stop();engine.setCallback(callback,context);}} restore{engine,productionCallback,productionContext};
  report=Report{};Context context{report};engine.stop();engine.setCallback(received,&context);
  //561 actual BCH/parity cases: a clean word, all32 single and496 double bit
  // errors,30 uncorrectable triples, and the two published protocol constants.
  constexpr uint32_t original=2849217430u;uint32_t decoded=0;uint8_t errors=0;
  check(report,DecodeNarrow::decodeCodeword(original,decoded,errors)&&decoded==original&&!errors,1);
  for(unsigned a=0;a<32;++a){
    check(report,DecodeNarrow::decodeCodeword(original^(uint32_t(1)<<a),decoded,errors)&&decoded==original&&errors==1,10+a);
    for(unsigned b=a+1;b<32;++b)check(report,DecodeNarrow::decodeCodeword(original^(uint32_t(1)<<a)^(uint32_t(1)<<b),decoded,errors)&&decoded==original&&errors==2,50+a*32+b);
    if(cooperate){cooperate();++report.cooperations;}
  }
  for(unsigned a=0;a<30;++a){decoded=0x12345678;errors=99;check(report,!DecodeNarrow::decodeCodeword(original^(7u<<a),decoded,errors)&&decoded==0x12345678&&errors==99,2000+a);}
  check(report,DecodeNarrow::decodeCodeword(0x7cd215d8,decoded,errors)&&decoded==0x7cd215d8&&!errors,2031);
  check(report,DecodeNarrow::decodeCodeword(0x7a89c197,decoded,errors)&&decoded==0x7a89c197&&!errors,2032);
  DecodeNarrow::Config config;config.baud=1200;check(report,engine.configure(config),3000);
  feedFixture(engine,PocsagIQ,PocsagSamples,report,cooperate,clockUs);check(report,report.pocsagFrames==1&&engine.stats().decoded==1&&engine.stats().gaps==0,3001);
  const auto acquisition=engine.stats();check(report,acquisition.syncs>=2&&acquisition.codewords>=16&&acquisition.completedBatches>=1&&acquisition.preambleHits>=1&&acquisition.nearSyncMinBits==0,3002);
  // Reuse the exact independent IQ fixture, cutting immediately after its
  // payload codewords and before Idle. The generator has0.37bit offset and
  //0.6% fast clock; all retained address/payload words are BCH-qualified.
  constexpr size_t payloadWords=((sizeof(ExpectedPocsagText)-1)*7+19)/20;
  constexpr uint64_t bitHundredths=100*(576+32+32+payloadWords*32)-37;
  constexpr uint64_t divisor=100*1200*1006;
  constexpr size_t tailSamples=(bitHundredths*DecodeNarrow::SampleRate*1000+divisor-1)/divisor;
  static_assert(tailSamples<PocsagSamples,"Tail fixture must end before original Idle");
  engine.stop();context.truncated=true;check(report,engine.configure(config),3003);
  feedFixture(engine,PocsagIQ,tailSamples,report,cooperate,clockUs);
  feedSilence(engine,DecodeNarrow::SampleRate/2,tailSamples,false,report,cooperate,clockUs);
  const auto erased=engine.stats();check(report,report.pocsagFrames==2&&erased.decoded==1&&!erased.synchronized&&!erased.detectedBaud&&erased.samples==tailSamples+DecodeNarrow::SampleRate/2,3004);
  engine.stop();context.truncated=false;check(report,engine.configure(config),3005);
  feedFixture(engine,PocsagIQ,tailSamples,report,cooperate,clockUs);
  feedSilence(engine,DecodeNarrow::SampleRate/2,tailSamples,true,report,cooperate,clockUs);
  check(report,report.pocsagFrames==2&&engine.stats().decoded==0&&engine.stats().gaps==1,3006);
  for(auto mode:{DecodeNarrow::Mode::Fsk,DecodeNarrow::Mode::Gfsk}){
    engine.stop();context.mode=mode;config.mode=mode;const uint32_t before=report.rawMatches;check(report,engine.configure(config),3010+unsigned(mode));
    feedFixture(engine,GenericIQ,GenericSamples,report,cooperate,clockUs);check(report,report.rawMatches-before>=2&&engine.stats().gaps==0,3020+unsigned(mode));
  }
  check(report,report.fskFrames>=2&&report.gfskFrames>=2,3030);return !report.failed;
}
}
