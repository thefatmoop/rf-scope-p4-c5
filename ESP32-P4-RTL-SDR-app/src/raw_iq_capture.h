// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include "receiver_config.h"

// Passive, finite recording of the receiver's ORIGINAL unsigned I,Q bytes.
// The ordinary FFT is the trigger detector; there is no second reader/FFT.
namespace RawIqCapture {
constexpr uint32_t MaxDurationMs=500,MaxPretriggerMs=64,MaxRate=2048000;
constexpr size_t MaxBytes=size_t(MaxRate)*MaxDurationMs*2/1000;
enum class Phase {Idle,Preparing,Armed,Recording,Complete,Aborted};
struct Request {uint32_t durationMs=250,pretriggerMs=32,timeoutMs=60000;bool immediate=false;float triggerDb=-28;};
struct Status {
  Phase phase=Phase::Idle;uint32_t generation=0,receiverRevision=0,rate=0;
  Request request;int source=0,gain=0,ifGain=0,rtlAgc=0,fft=0;uint32_t span=0;
  uint64_t nominalCenterHz=0,rfCenterHz=0,hardwareCenterHz=0;
  uint32_t targetSamples=0,capturedSamples=0,pretriggerSamples=0;
  uint32_t armedAtMs=0,firstSampleAtMs=0,triggerAtMs=0,completedAtMs=0;
  uint64_t firstSample=0,triggerSample=0,usbDropped=0;
  float triggerPeakDb=-120;char reason[80]="Idle";
};
// Two chronological immutable spans avoid a megabyte rotation at the trigger.
struct View {const uint8_t *first=nullptr,*second=nullptr;size_t firstBytes=0,secondBytes=0;Status status;};
const char *phaseName(Phase);
bool active(); // A single atomic branch when not armed.
uint32_t token(); // Latch before a USB read; stale producers cannot rearm.
const char *arm(const Request&,const RxConfig&,uint32_t actualRate,uint32_t now);
void tick(uint32_t now);
void abort(const char *reason);
bool cancel();
bool clear();
Status status(uint32_t now);
// Receiver-task only, immediately after the EXISTING FFT. firstSample is the
// original sample index since this receiver configuration was applied. Peak
// covers the displayed passband. Any unknown USB loss or index/config change
// aborts instead of concatenating unrelated samples.
void ingest(const uint8_t *iq,size_t samples,const RxConfig&,uint32_t rate,
            uint64_t firstSample,uint64_t usbDropped,bool gap,float peakDb,
            uint32_t readCompletedAtMs,uint32_t requiredGeneration);
bool acquire(View&);
void release(View&);
}
