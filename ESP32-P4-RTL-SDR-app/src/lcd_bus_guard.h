#pragma once

#include <stdint.h>

// The LCD consumes PSRAM continuously, even when the application is idle.
// Keep its DW-GDMA reads ahead of bursty graphics/encoder traffic and observe
// the real DSI underrun interrupt (DMA completions alone cannot detect this).
namespace LcdBusGuard {
struct Snapshot {
  uint32_t underruns;
  uint32_t vsyncs;
  uint32_t lastUnderrunMs;
  uint32_t fifoDepth;
  uint32_t readQos;
  uint32_t writeQos;
  bool monitoring;
  bool faulted;
  bool bridgeEnabled;
  bool dpiEnabled;
};

// Call before creating the DPI panel. Reapply after opening hardware codecs,
// which may configure their own bus priorities during initialization.
void begin();
void protectScanout();
Snapshot snapshot();

// The main-loop display owner brackets public DPI deletion/recreation. Ignore
// underruns caused by an intentional stop; retain the genuine fault history.
// Offscreen-only video is allowed while physical scanout is intentionally off.
void setScanoutExpected(bool expected);

// An underrun is latched: the current SDK acknowledges it without recovering
// the physical display. Stop adding encoder traffic until LCD recovery/reboot.
bool videoAllowed();
}
