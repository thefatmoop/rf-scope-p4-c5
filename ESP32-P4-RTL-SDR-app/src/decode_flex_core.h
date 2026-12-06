// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

// Real FLEX framing adapted from multimon-ng, not LakeShark's simplified
// synthetic FLEX fixture format. Contiguous complex signed I16 at32ks/s only.
namespace DecodeFlex {
constexpr uint32_t SampleRate=32000;
enum class Polarity:uint8_t {Auto,Normal,Invert};
struct Config {
  uint32_t baud=0; //0auto, or1600/3200/6400 aggregate bits/s; sync determines levels.
  uint32_t bandwidth=25000;
  Polarity polarity=Polarity::Auto;
};
struct Result {
  char protocol[12]{},text[513]{},hex[769]{},encoding[40]{},integrity[32]{};
  uint64_t address=0;
  uint32_t baud=0,symbolRate=0,fiw=0,biw=0,vector=0;
  uint16_t correctedBits=0,codewords=0;
  uint8_t levels=0,phase=0,cycle=0,frame=0,messageType=0;
  bool truncated=false,framed=false,supported=false,fragmented=false,longAddress=false;
};
struct Stats {
  uint64_t samples=0;
  uint32_t gaps=0,decoded=0,resultDrops=0,syncs=0,fiwErrors=0,bchErrors=0,codewords=0;
  uint32_t parityErrors=0,vectorErrors=0,unsupported=0,frames=0;
  uint32_t erasures=0; //Contiguous exact/nearzero undefined-IQ phase runs.
  uint32_t detectedRate=0,levels=0;
  float signalDb=-120,frequencyOffsetHz=0;
  bool configured=false,synchronized=false;
};
using ResultCallback=void(*)(const Result&,void*);
// Full32-bit FLEX BCH(31,21)+even-parity correction, at most2 errors total.
// Failure leaves output arguments unchanged. Data occupies low21bits.
bool decodeCodeword(uint32_t raw,uint32_t &data,uint8_t &correctedBits);
class Engine {
public:
  static constexpr size_t StorageBytes=32768;
  Engine();
  ~Engine();
  Engine(const Engine&)=delete;
  Engine&operator=(const Engine&)=delete;
  void setCallback(ResultCallback callback,void *context=nullptr);
  bool configure(const Config&config);
  void stop();
  void reset(bool gap=false);
  void feed(const int16_t *interleavedIq,size_t complexSamples,uint32_t nowMs,bool gap=false);
  Stats stats()const;
private:
  struct Impl;
  alignas(8) uint8_t storage_[StorageBytes];
  Impl&impl();
  const Impl&impl()const;
};
}
