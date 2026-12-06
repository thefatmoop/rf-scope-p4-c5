// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

// Allow a USB handover, silent-module reset, boot and handshake retry before RTL.
// Only matching, applied receiver revisions count as live (never stale samples).
class OptionalSourceGuard {
  uint32_t since_=0, revision_=0;
  bool started_=false;
public:
  static constexpr uint32_t timeoutMs=15000;
  bool update(uint32_t now,bool optional,bool live,uint32_t revision) {
    if(!started_||!optional||live||revision!=revision_) {
      started_=true;since_=now;revision_=revision;return false;
    }
    return uint32_t(now-since_)>=timeoutMs;
  }
};
