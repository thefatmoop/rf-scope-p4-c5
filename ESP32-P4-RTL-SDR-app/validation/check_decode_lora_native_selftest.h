// SPDX-License-Identifier: MIT
#pragma once
#include "../src/decode_lora_core.h"
#include "lora_fixture_reader.h"
#include <algorithm>
#include <cstring>

// Explicit diagnostic only: call on the P4 decode worker, never from USB/UI/
// HTTP/ISR or at startup. Reuses its existing 4MB arena. The P4 allocates
// temporary PSRAM for ROM inflation. Feed is IQ8->I16 with contiguous counters; only complete
// CRC-verified payloads pass. Stops the engine and restores callback/hooks;
// it does not automatically restart a previously selected live decoder.
namespace DecodeLoRaSelfTest {
struct Report {
  uint32_t passed=0,failed=0,firstFailure=0,frames=0,inputBlocks=0;
  uint32_t capturedFrames=0,randomFrames=0,maxPushSf7Us=0,maxPushSf8Us=0,maxPushSf9Us=0;
  uint32_t maxPushUs=0,cooperations=0; // Feed-side yields; core analysis also invokes the hook.
  uint64_t totalPushUs=0;
};
inline void check(Report &r,bool good,uint32_t id){if(good)++r.passed;else{++r.failed;if(!r.firstFailure)r.firstFailure=id;}}
inline void received(const DecodeLoRa::Result &value,void *context){auto &report=*static_cast<Report*>(context);++report.frames;++report.capturedFrames;check(report,value.payloadLength==sizeof(ExpectedPayload)&&!std::memcmp(value.payload,ExpectedPayload,sizeof(ExpectedPayload))&&value.sf==7&&value.bandwidth==15625,100+report.frames);check(report,std::strlen(value.hex)==sizeof(ExpectedPayload)*3-1&&std::strlen(value.text)<=512,200+report.frames);}
struct RandomContext {Report *report;uint8_t sf;float bandwidth;};
inline void receivedRandom(const DecodeLoRa::Result &value,void *context){auto &expected=*static_cast<RandomContext*>(context);auto &report=*expected.report;++report.frames;++report.randomFrames;check(report,value.payloadLength==sizeof(RandomPayload)&&!std::memcmp(value.payload,RandomPayload,sizeof(RandomPayload))&&value.sf==expected.sf&&value.bandwidth==expected.bandwidth,10000+report.frames);check(report,std::strlen(value.hex)==sizeof(RandomPayload)*3-1&&std::strlen(value.text)<=512,11000+report.frames);}
inline bool runFixtureTests(DecodeLoRa::Engine &engine,Report &report,void(*cooperate)()=nullptr,uint32_t(*clockUs)()=nullptr){
  struct Restore {DecodeLoRa::Engine &engine;DecodeLoRa::ResultCallback callback;void *context;DecodeLoRa::CooperateCallback hook;~Restore(){engine.stop();engine.setCallback(callback,context);engine.setCooperate(hook);}} restore{engine,engine.callback(),engine.callbackContext(),engine.cooperateCallback()};
  report=Report{};engine.stop();engine.setCallback(received,&report);engine.setCooperate(cooperate);
  const bool configured=engine.configure({1,1,15625,7});check(report,configured,1);if(!configured)return false;
  FixtureReader reader;
  int16_t block[224*2];
  auto feed = [&](const auto &wave, size_t samples, uint8_t sf) {
    bool accepted = true;
    uint32_t sampleAt = 0;
    const bool complete = reader.visit(wave, samples, [&](const int8_t *iq, size_t available) {
      for (size_t at = 0; at < available; at += 224) {
        const size_t count = std::min(size_t(224), available - at);
        for (size_t n = 0; n < count * 2; ++n) block[n] = int16_t(int(iq[at * 2 + n]) * 256);
        const uint32_t began = clockUs ? clockUs() : 0;
        accepted = engine.push(block, count, sampleAt, 433920000) && accepted;
        sampleAt += count;
        const uint32_t elapsed = clockUs ? uint32_t(clockUs() - began) : 0;
        report.totalPushUs += elapsed;
        report.maxPushUs = std::max(report.maxPushUs, elapsed);
        auto &maximum = sf == 7 ? report.maxPushSf7Us : sf == 8 ? report.maxPushSf8Us : report.maxPushSf9Us;
        maximum = std::max(maximum, elapsed);
        ++report.inputBlocks;
        if (cooperate) { cooperate(); ++report.cooperations; }
      }
    });
    return complete && accepted;
  };
  const bool accepted=feed(FixtureIQ,FixtureSamples,7);check(report,accepted,2);check(report,report.frames==1,3);check(report,engine.stats().decoded==1&&engine.stats().gaps==0,4);
  unsigned index=0;for(const auto &fixture:RandomFixtures){const uint32_t before=report.frames;RandomContext context{&report,fixture.sf,fixture.bandwidth};engine.setCallback(receivedRandom,&context);const bool ready=engine.configure({1,2+index,fixture.bandwidth,fixture.sf});check(report,ready,1000+index*10);if(!ready)continue;check(report,feed(fixture.iq,fixture.samples,fixture.sf),1001+index*10);check(report,report.frames==before+1,1002+index*10);check(report,engine.stats().decoded==1&&engine.stats().gaps==0,1003+index*10);++index;}
  return report.failed==0&&report.capturedFrames==1&&report.randomFrames==sizeof(RandomFixtures)/sizeof(RandomFixtures[0]);
}
}
