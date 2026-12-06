// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../src/decode_adsb_core.h"
#include "check_decode_adsb_native_data.h"
#include <cstring>
#include <initializer_list>

// Explicit diagnostic only: run on the P4's low-priority decode worker with an
// >=8KiB task stack, never in the USB reader, HTTP handler, or at startup. Pass
// a vTaskDelay(1) callback so the96 captures/336CRC rejects cooperate. Fixture
// payload is54,528 bytes of read-only flash; no heap allocation is performed.
namespace DecodeAdsbSelfTest {
struct Report {
  uint32_t passed=0,failed=0,firstFailure=0,fixtures=0,crcRejects=0,maxDecodeUs=0;
  uint64_t totalDecodeUs=0;
};
inline uint32_t word(const uint8_t *p){return uint32_t(p[0])|(uint32_t(p[1])<<8)|(uint32_t(p[2])<<16)|(uint32_t(p[3])<<24);}
inline void check(Report &report,bool good,uint32_t id){if(good)++report.passed;else{++report.failed;if(!report.firstFailure)report.firstFailure=id;}}
inline bool runFixtureTests(Report &report,void(*cooperate)()=nullptr,uint32_t(*clockUs)()=nullptr){
  using namespace DecodeAdsbCore;report=Report{};
  static constexpr const char *Known[]={"8D40621D58C382D690C8AC2863A7","8D4840D6202CC371C32CE0576098","8D485020994409940838175B284F"};
  Result out;
  for(unsigned n=0;n<96;++n){
    const uint32_t began=clockUs?clockUs():0;const bool decoded=decodeFrame(Frames[n],FrameBytes,out);
    const uint32_t elapsed=clockUs?uint32_t(clockUs()-began):0;report.totalDecodeUs+=elapsed;
    if(elapsed>report.maxDecodeUs)report.maxDecodeUs=elapsed;
    bool good=decoded&&out.crcValid&&!std::strcmp(out.hex,Known[n/32])&&out.frequencyHz==FrequencyHz&&
      out.generation==word(Frames[n]+8)&&out.sequence==word(Frames[n]+12)&&out.revision==word(Frames[n]+36);
    if(n<32)good=good&&out.hasAltitude&&out.altitudeFeet==38000&&out.hasCpr&&!out.cprOdd&&out.cprLatitude==93000&&out.cprLongitude==51372;
    else if(n<64)good=good&&out.hasCallsign&&!std::strcmp(out.callsign,"KLM1023");
    else good=good&&out.hasVelocity&&out.groundSpeedKnots==159&&out.hasVerticalRate&&out.verticalRateFeetPerMinute==-832;
    check(report,good,n+1);if(good)++report.fixtures;if(cooperate)cooperate();
  }
  static constexpr char Digits[]="0123456789ABCDEF";
  for(unsigned group=0;group<3;++group)for(unsigned bit=0;bit<112;++bit){
    char hex[29];std::memcpy(hex,Known[group],29);const unsigned at=bit/4;
    const unsigned original=hex[at]<='9'?unsigned(hex[at]-'0'):unsigned(hex[at]-'A'+10);
    hex[at]=Digits[original^(1<<(3-(bit&3)))];
    const bool rejected=!decodeHex(hex,out)&&!out.crcValid&&!out.text[0];
    check(report,rejected,1000+group*112+bit);if(rejected)++report.crcRejects;if(cooperate&&!(bit&15))cooperate();
  }
  uint8_t frame[FrameBytes];
  for(unsigned at:{0U,16U,20U,32U}){std::memcpy(frame,Frames[0],FrameBytes);std::memset(frame+at,0,4);check(report,!decodeFrame(frame,FrameBytes,out)&&!out.crcValid,2000+at);}
  check(report,!decodeFrame(Frames[0],FrameBytes-1,out),2100);
  std::memcpy(frame,Frames[0],FrameBytes);for(unsigned n=0;n<SamplesPerFrame;++n){frame[40+n*2]=0x88;frame[41+n*2]=0x13;}
  check(report,!decodeFrame(frame,FrameBytes,out)&&!out.crcValid&&!out.text[0],2101);
  return report.failed==0&&report.fixtures==96&&report.crcRejects==336;
}
}
