// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

// Actual normalized demodulated PCM, after the squelch ramp and before volume.
// One multiply/add per sample; logarithms run only on completed 50 ms windows.
namespace LocalAudioLevels {
constexpr uint32_t SampleRate=32000,WindowSamples=1600,WindowMs=50,FreshMs=300;
constexpr float FloorDb=-120.f;
struct Reading {float rmsDb=FloorDb,peakDb=FloorDb;uint32_t samples=0;bool valid=false;};
class Accumulator {
  float energy=0,peak=0;
  uint32_t samples=0;
public:
  void reset(){energy=peak=0;samples=0;}
  bool push(float sample,Reading &out){
    if(!std::isfinite(sample)){reset();out={};return false;}
    energy+=sample*sample;peak=std::max(peak,std::fabs(sample));
    if(++samples<WindowSamples)return false;
    out.rmsDb=std::max(FloorDb,10.f*std::log10(std::max(energy/WindowSamples,1e-12f)));
    out.peakDb=std::max(FloorDb,20.f*std::log10(std::max(peak,1e-6f)));
    out.samples=samples;out.valid=true;reset();return true;
  }
};
constexpr uint32_t age(uint32_t now,uint32_t at){const uint32_t delta=now-at;return int32_t(delta)<0?0:delta;}
constexpr bool fresh(uint32_t now,uint32_t at,bool valid){return valid&&age(now,at)<=FreshMs;}
}
