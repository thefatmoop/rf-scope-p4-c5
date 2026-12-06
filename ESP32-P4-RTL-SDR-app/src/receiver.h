// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>
#include <atomic>
#include <algorithm>
#include <freertos/queue.h>
#include "receiver_config.h"
struct SpectrumRow {
  uint8_t bins[1024]; uint32_t revision,sequence,at,intervalUs;uint64_t dropped;
  uint16_t active,total;bool gap;float peak;
};
namespace Receiver {
extern QueueHandle_t rows;
extern std::atomic<int> state; // 0 waiting, 1 configuring, 2 live, -1 fault
extern std::atomic<uint32_t> bytes,ffts,queueDrops,configApplied;
extern std::atomic<uint32_t> recoveries;
extern std::atomic<int> actualGain;
extern std::atomic<uint32_t> actualRate;
extern std::atomic<int> coverage;
extern std::atomic<uint32_t> sweepUs;
void start(const RxConfig &initial);void configure(const RxConfig &config);
// Request is nonblocking. Applied is true only after the receiver task owns no
// active capture transfers; wait for it before maintenance flash operations.
void setCapturePaused(bool paused);
bool capturePaused();
bool capturePauseApplied();
bool serviceHealthy();
uint32_t serviceAgeMs();
bool capturePauseSelfTest();
// Receiver-task/optional transport implementation only; never synthesize this
// heartbeat from the UI/HTTP task when checking post-update boot health.
void noteService();
void diagnostics();
void profile();
void capture();
void recoveryCheck(int mode);
}
