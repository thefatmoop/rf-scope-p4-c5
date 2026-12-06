// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include "receiver_config.h"

namespace ListenDsp {
constexpr uint32_t OutputRate=32000;
constexpr size_t SamplesPerPacket=224,HeaderBytes=40,PacketBytes=HeaderBytes+SamplesPerPacket*4;
enum Flag:uint32_t {Gap=1,HardGap=2};
struct Stats {
  bool enabled=false,ready=false,sourceValid=false;
  uint64_t frequencyHz=0;
  uint32_t generation=0,rate=OutputRate,inputRate=0,receiverRevision=0;
  uint32_t packets=0,samples=0,inputDrops=0,outputDrops=0,gaps=0;
  uint32_t lastInputAt=0,lastOutputAt=0,queuedFrames=0,inputQueued=0;
  uint32_t maxProcessUs=0,processUs=0,maxInputQueued=0,maxQueuedFrames=0;
  char reason[48]="Disabled";
};
// Allocate once before SDR startup. Input/output payload pools live in PSRAM;
// a small4096-byte internal task stack and fixed SRAM FIR delay lines are used.
bool begin();
// Nonblocking enabled flag for the receiver's off-state fast path.
bool active();
// A transport-owned pending packet must still belong to the enabled, validated
// source generation immediately before send/retry. Session/lease checks remain
// the transport owner's responsibility; this function does not dequeue data.
bool generationCurrent(uint32_t generation);
// No receiver tuning or allocation. Generation0 chooses a fresh nonzero value;
// nonzero receiverRevision rejects stale configuration races in ingest().
bool configure(bool enabled,uint64_t carrierHz,uint32_t generation=0,uint32_t receiverRevision=0,int source=0);
// Opt in only for the native LoRa decoder: retain up to512 packets (3.584s)
// in the private PSRAM queue, discarding frames older than4000ms. The expected
// active generation is checked atomically; every configure() restores the
// ordinary audio policy of16 packets /140ms, including failed/off requests.
bool enableDecoderRetention(uint32_t requiredGeneration);
void invalidate(const char *reason);
// Compare and retire under the same queue lock. A retiring owner cannot stop
// a newer audio/decoder generation, including during its first-sample warmup.
bool invalidateIfGeneration(uint32_t expected,const char *reason);
// One existing SDR reader supplies original contiguous unsigned8-bit I+jQ.
// Never call from USB callbacks/ISR; never wait for the DSP/network consumer.
void ingest(const uint8_t *iq,size_t complexSamples,const RxConfig &cfg,uint32_t actualRate,bool gap=false);
// One consumer, destructive oldest-first dequeue. Normal audio retains16frames
// (112ms); stale>140ms frames are discarded with GAP rather than replayed.
// enableDecoderRetention() explicitly extends this bounded policy for native
// LoRa work. Zero means unavailable or capacity too small. RFI1:
// LE magic0x31494652,u16version1,u16header40,u32generation,sequence,rate,count,
// first output sample counter,flags; u64RF carrier;224 pairs of signedI16/Q16.
// HardGap=2 accompanies Gap=1 for unknown USB sample loss; a positive counter
// gap alone accounts only for known local software drops/partial-packet loss.
size_t copyFrame(uint8_t *destination,size_t capacity,uint32_t &cursor,uint32_t requiredGeneration=0);
Stats snapshot();
// processUs/maxProcessUs measure elapsed DSP processing including preemption;
// use RTOS task runtime stats for actual CPU percentages (task "listen-ddc").
// The worker yields while busy and disables listening after more than20 input
// drops in a2-second window. The primary receiver/waterfall keeps running.
}
