// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../src/decode_flex_core.h"
#include "flex-20261107/flex_fixture_data.h"
#include "flex-20261107/flex_long_data.h"
#include <algorithm>
#include <cmath>
#include <cstring>

// Explicit low-priority worker diagnostic. Independent packed real-wire
// fixtures expand to continuous-phase complexIQ in224-sample blocks. No IQ
// file, browser, heap allocation or startup RF transmission is involved.
// Additional stack is ~1.6KiB; the caller already owns the PSRAM engine.
namespace DecodeFlexSelfTest {
struct Report {
  uint32_t passed=0,failed=0,firstFailure=0,frames=0,inputBlocks=0;
  uint32_t maxPushUs=0,cooperations=0,wireFrames=0;
  uint64_t totalPushUs=0;
};
inline void check(Report&r,bool yes,uint32_t id){if(yes)++r.passed;else{++r.failed;if(!r.firstFailure)r.firstFailure=id;}}
struct Expect {char phase;uint64_t address;const char*text;uint8_t type;};
struct Probe {Report&report;Expect expected[8]{};unsigned count=0,symbolRate=0,levels=0,seen=0;};
template<class Frame>inline void select(Probe&p,const Frame&frame){
  p.seen=0;p.count=frame.expectedCount;p.symbolRate=frame.symbolRate;p.levels=frame.levels;
  for(unsigned n=0;n<p.count;++n){const auto&e=frame.expected[n];p.expected[n]={e.phase,e.address,e.text,e.type};}
}
inline void received(const DecodeFlex::Result&value,void*opaque){
  auto&p=*static_cast<Probe*>(opaque);auto&r=p.report;++r.frames;bool found=false;
  for(unsigned n=0;n<p.count;++n){const auto&e=p.expected[n];if(value.phase!=unsigned(e.phase-'A')||value.address!=e.address||value.messageType!=e.type)continue;found=true;
    check(r,!(p.seen&(1u<<n)),10000+r.frames);p.seen|=1u<<n;
    check(r,value.supported&&value.framed&&!value.fragmented&&!value.truncated&&!std::strcmp(value.protocol,"FLEX"),11000+r.frames);
    check(r,value.address==e.address&&value.messageType==e.type&&!std::strcmp(value.text,e.text),12000+r.frames);
    check(r,value.levels==p.levels&&value.symbolRate==p.symbolRate&&value.baud==value.symbolRate*(value.levels==4?2:1),13000+r.frames);
    check(r,value.longAddress==(value.address>1933312),15000+r.frames);
  }check(r,found,14000+r.frames);
}
template<class Frame>inline void feedFixture(DecodeFlex::Engine&engine,const Frame&frame,Report&r,void(*cooperate)(),uint32_t(*clockUs)()){
  constexpr float Pi=3.14159265358979323846f;constexpr float frequency[]={4800,1600,-1600,-4800};
  float rotateI[4],rotateQ[4];for(unsigned n=0;n<4;++n){rotateI[n]=std::cos(2*Pi*frequency[n]/DecodeFlex::SampleRate);rotateQ[n]=std::sin(2*Pi*frequency[n]/DecodeFlex::SampleRate);}
  int16_t block[448];unsigned used=0,at=0;float re=9000,im=7000;
  for(unsigned symbolIndex=0;symbolIndex<frame.symbols+4;++symbolIndex){
    const unsigned position=std::min<unsigned>(symbolIndex,frame.symbols-1),symbol=(frame.packed[position/4]>>(2*(position%4)))&3;
    const unsigned samples=position<frame.prefixSymbols?20:DecodeFlex::SampleRate/frame.symbolRate;
    for(unsigned n=0;n<samples;++n){const float nextI=re*rotateI[symbol]-im*rotateQ[symbol];im=im*rotateI[symbol]+re*rotateQ[symbol];re=nextI;
      block[used*2]=int16_t(std::lround(re));block[used*2+1]=int16_t(std::lround(im));++used;
      if(used==224||(symbolIndex==frame.symbols+3&&n+1==samples)){
        const uint32_t began=clockUs?clockUs():0;engine.feed(block,used,1000+uint32_t(at*1000/DecodeFlex::SampleRate));const uint32_t elapsed=clockUs?uint32_t(clockUs()-began):0;
        r.totalPushUs+=elapsed;r.maxPushUs=std::max(r.maxPushUs,elapsed);++r.inputBlocks;at+=used;used=0;
        if(cooperate){cooperate();++r.cooperations;}
      }
    }
  }
}
inline bool runFixtureTests(DecodeFlex::Engine&engine,Report&report,void(*cooperate)()=nullptr,uint32_t(*clockUs)()=nullptr,DecodeFlex::ResultCallback productionCallback=nullptr,void*productionContext=nullptr){
  struct Restore {DecodeFlex::Engine&engine;DecodeFlex::ResultCallback callback;void*context;~Restore(){engine.stop();engine.setCallback(callback,context);}}restore{engine,productionCallback,productionContext};
  report={};engine.stop();Probe probe{report};engine.setCallback(received,&probe);
  using namespace DecodeFlexFixtures;uint32_t decoded=0;uint8_t errors=99;
  //561 true32-bit BCH+parity checks: knownword, all32singles/496pairs,
  //30uncorrectabletriples, zero/allonesprotocolidle codewords.
  check(report,DecodeFlex::decodeCodeword(KnownWord,decoded,errors)&&decoded==KnownInfo&&!errors,1);
  for(unsigned a=0;a<32;++a){check(report,DecodeFlex::decodeCodeword(KnownWord^(1u<<a),decoded,errors)&&decoded==KnownInfo&&errors==1,10+a);
    for(unsigned b=a+1;b<32;++b)check(report,DecodeFlex::decodeCodeword(KnownWord^(1u<<a)^(1u<<b),decoded,errors)&&decoded==KnownInfo&&errors==2,100+a*32+b);
    if(cooperate){cooperate();++report.cooperations;}
  }
  for(unsigned a=0;a<30;++a){decoded=0x12345678;errors=99;check(report,!DecodeFlex::decodeCodeword(KnownWord^(7u<<a),decoded,errors)&&decoded==0x12345678&&errors==99,2000+a);}
  check(report,DecodeFlex::decodeCodeword(0,decoded,errors)&&!decoded&&!errors,2031);
  check(report,DecodeFlex::decodeCodeword(0xffffffffu,decoded,errors)&&decoded==0x1fffff&&!errors,2032);
  DecodeFlex::Config config;unsigned expected=0;
  auto run=[&](const auto&frame,unsigned id){select(probe,frame);const unsigned before=report.frames;check(report,engine.configure(config),3000+id);
    feedFixture(engine,frame,report,cooperate,clockUs);++report.wireFrames;expected+=frame.expectedCount;
    check(report,probe.seen==((1u<<frame.expectedCount)-1)&&report.frames-before==frame.expectedCount,3100+id);
    check(report,engine.stats().syncs==1&&engine.stats().frames==1,3200+id);
  };
  for(size_t n=0;n<FrameCount;++n)run(Frames[n],unsigned(n));
  // Representative common set1-2 alpha/numeric in all4RFmodes, the assigned
  //64-bit capcode boundary, and multiple mixed short/long pages per phase.
  for(unsigned n:{0u,1u,2u,3u,4u,5u,6u,7u,32u,33u})run(DecodeFlexLongFixtures::Frames[n],100+n);
  check(report,report.frames==expected,4000);return !report.failed;
}
}
