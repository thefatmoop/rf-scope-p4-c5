// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

// Portable, allocation-free narrowband decoder. The caller owns serialization,
// receiver admission, IQ transport and the bounded result queue. Feed contiguous
// complex signed I16/Q16 at exactly32000 samples/second, never FFT magnitudes.
namespace DecodeNarrow {
constexpr uint32_t SampleRate=32000;
enum class Mode:uint8_t {Pocsag,Fsk,Gfsk};
enum class Polarity:uint8_t {Auto,Normal,Invert};
struct Config {
  Mode mode=Mode::Pocsag;
  uint32_t baud=1200; // POCSAG:0 auto,512,1200,2400. Generic:100..9600.
  uint32_t bandwidth=12500; // Complete complex channel width,1000..30000Hz.
  Polarity polarity=Polarity::Auto;
};
struct Result {
  char protocol[12]{},text[513]{},hex[769]{},encoding[40]{},integrity[24]{};
  uint32_t baud=0,address=0;
  uint16_t correctedBits=0,codewords=0;
  uint8_t function=0;
  bool truncated=false,framed=false;
};
struct Stats {
  uint64_t samples=0;
  uint32_t gaps=0,decoded=0,resultDrops=0,baud=0;
  // Acquisition counters aggregate all candidate baud paths in AUTO mode.
  uint32_t syncs=0,codewords=0,bchErrors=0,completedBatches=0,preambleHits=0;
  uint32_t nearSyncMinBits=32,detectedBaud=0;
  float signalDb=-120,frequencyOffsetHz=0;
  bool configured=false,synchronized=false;
};
using ResultCallback=void(*)(const Result&,void*);

// Corrects at most two bits of the extended BCH(31,21)+even parity word.
// Returns false for an uncorrectable word; output arguments then stay unchanged.
bool decodeCodeword(uint32_t raw,uint32_t &word,uint8_t &correctedBits);

class Engine {
public:
  static constexpr size_t StorageBytes=16384;
  Engine();
  ~Engine();
  Engine(const Engine&)=delete;
  Engine& operator=(const Engine&)=delete;
  void setCallback(ResultCallback callback,void *context=nullptr);
  bool configure(const Config &config);
  void stop(); // Discard partial state and disable feed; retain callback/counters.
  void reset(bool gap=false);
  void feed(const int16_t *interleavedIq,size_t complexSamples,uint32_t nowMs,bool gap=false);
  Stats stats() const;
  // A result reference is borrowed only for the callback. Copy it if retained.
  // Limits:64 payload words/page,8 deferred late-join pages,8 results/second.
  // Broken words, missing next sync and carrier erasures may emit only an
  // already trusted BCH-qualified prefix, explicitly marked truncated.
  // Explicit feed gaps/reset/stop always discard partial pages instead.
  // Unknown protocols remain unframed bits; no framing or CRC is invented.
private:
  struct Impl;
  alignas(8) uint8_t storage_[StorageBytes];
  Impl &impl();
  const Impl &impl() const;
};
}
