// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
namespace RtlCapture {
constexpr uint32_t FullSpan=3200000;
// Full-width reception needs every FFT bin. Fs/16 offset tuning would move
// one edge outside the actual capture, so only this mode uses a centered LO.
inline constexpr bool fullWidth(uint32_t span){return span==FullSpan;}
inline constexpr uint32_t rateFor(uint32_t span){return fullWidth(span)?FullSpan:span==2000000?2400000:span<=200000?256000:span<=500000?1024000:2048000;}
inline constexpr uint32_t loOffset(uint32_t span,uint32_t rate){return fullWidth(span)?0:rate/16;}
inline constexpr double centerBin(uint32_t span){return fullWidth(span)?0.5:0.4375;}
}
