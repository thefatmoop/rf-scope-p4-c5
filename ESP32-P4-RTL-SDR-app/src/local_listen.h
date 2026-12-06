// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "receiver_config.h"
#include "local_demod.h"
#include <cstddef>
namespace LocalListen {
using Mode=LocalDemod::Mode;
inline constexpr Mode AM=Mode::AM,FM=Mode::FM,WFM=Mode::WFM,LSB=Mode::LSB,USB=Mode::USB;
struct Settings {bool enabled=false;Mode mode=Mode::AM;int volume=2,squelch=-100;uint64_t frequencyHz=0;bool browser=false;};
struct Status {
  bool enabled=false,ready=false;Mode mode=Mode::AM;uint64_t frequencyHz=0;
  bool available=false,browser=false,maintenancePaused=false,buffering=false;
  uint32_t generation=0,receiverRevision=0,queuedMs=0,inputQueued=0,rebuffers=0;
  uint32_t dspResets=0,gapResets=0,resetUs=0,maxResetUs=0;
  float audioRmsDb=-120,audioPeakDb=-120;
  bool audioLevelValid=false;
  uint32_t audioLevelAt=0,audioLevelAgeMs=0,audioLevelSamples=0,audioLevelWindowMs=50;
  int volume=2,squelch=-100;
  float signalDb=-120;uint32_t inputDrops=0,outputDrops=0,underruns=0,samples=0,blocks=0,processUs=0,maxProcessUs=0;
  char reason[48]="Off";
};
void begin();
Settings settings();Status status();
void configure(const Settings&);
// The HTTP adapter supplies an authenticated, strictly parsed request. A stale
// owner/config must never stop or overwrite a newer local/remote user action.
const char *configureFromBrowser(const Settings&,uint32_t expectedGeneration,uint32_t expectedReceiverRevision);
// Wi-Fi/OTA suspension preserves the latest enabled intent; STOP still wins.
void setMaintenancePaused(bool);
void sync(const RxConfig&,bool paused,bool remote);
bool active();
// Maintenance acknowledgment: stopped admission and no in-flight DSP/I2S work.
// Pair with Receiver::capturePauseApplied() to retire the producer's IQ copy.
bool quiescent();
void invalidate(const char *reason);
void stopForBrowser();
void ingest(const uint8_t*,size_t,const RxConfig&,uint32_t rate,bool gap);
void diagnostics();
// Quiet target-side CPU check. Caller pauses RF capture; never opens I2S.
void benchmark();
}
