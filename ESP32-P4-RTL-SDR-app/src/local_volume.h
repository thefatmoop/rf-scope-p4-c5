// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
namespace LocalVolume {
// Display 0..100%; full scale is the former 10% speaker level.
inline constexpr float gain(int percent){return (percent<0?0:percent>100?100:percent)/1000.f;}
inline int16_t pcm(float sample){
  if(!std::isfinite(sample))return 0;
  const float scaled=std::clamp(sample,-.95f,.95f)*32767.f;
  const int32_t whole=int32_t(scaled);const float fraction=scaled-whole;
  return int16_t(whole+(fraction>=.5f)-(fraction<=-.5f));
}
}
