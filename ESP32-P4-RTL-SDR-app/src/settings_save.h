// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstdint>
namespace SettingsSave {
constexpr uint32_t DELAY_MS=5000;
// UI and network tasks each own their pending data, sharing the quiet period.
inline std::atomic<uint32_t> lastChange{0};
inline void changed(uint32_t now){lastChange.store(now);}
inline constexpr uint32_t elapsedSince(uint32_t now,uint32_t last){
    const uint32_t elapsed=now-last;
    // A different task may have just published a timestamp newer than now.
    return int32_t(elapsed)<0?0:elapsed;
}
inline uint32_t idle(uint32_t now){return elapsedSince(now,lastChange.load());}
inline bool ready(uint32_t now){return idle(now)>=DELAY_MS;}
}
