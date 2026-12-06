// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

// Portable device-owned data decoders. The caller serializes the engine and
// feeds only contiguous selected-channel32k I16/Q16, never speaker samples.
namespace DecodeData {
constexpr uint32_t SampleRate=32000,PcmRate=16000;
enum class Mode:uint8_t {Aprs,Same,Dtmf};
struct Config {Mode mode=Mode::Aprs;uint32_t bandwidth=25000;};
struct Result {
  char protocol[12]{},text[513]{},hex[769]{},integrity[40]{};
  // verified means an actual packet FCS passed (APRS only). SAME uses format
  // and repeated-header agreement; DTMF is tone detection, neither has a CRC.
  bool verified=false,framed=false,truncated=false;
};
struct Stats {
  uint64_t samples=0,audioSamples=0;
  uint32_t gaps=0,erasures=0,decoded=0,resultDrops=0;
  float signalDb=-120,frequencyOffsetHz=0;
  bool configured=false;
};
using ResultCallback=void(*)(const Result&,void*);
class Engine {
public:
  static constexpr size_t StorageBytes=32768;
  Engine();~Engine();
  Engine(const Engine&)=delete;Engine& operator=(const Engine&)=delete;
  void setCallback(ResultCallback callback,void *context=nullptr);
  bool configure(const Config &config); // Fixed protocol rates;12.5/25kHz.
  void stop();
  void reset(bool gap=false); // Real gaps discard all partial framing/votes.
  void feed(const int16_t *interleavedIq,size_t complexSamples,uint32_t nowMs,bool gap=false);
  Stats stats()const;
private:
  struct Impl;
  alignas(8) uint8_t storage_[StorageBytes];
  Impl &impl();const Impl &impl()const;
};
}
