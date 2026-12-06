// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

// Explicit diagnostic capture of the selected32k complex channel. This never
// retunes, changes protocol settings or sends samples over the viewer link.
namespace DecodeCapture {
constexpr size_t RecordBytes=936,HeaderBytes=48;
struct Status {
  bool recording=false,ready=false,aborted=false,preparing=false;
  uint32_t generation=0,records=0,target=0,startedAt=0,requestedMs=0;
  uint64_t frequencyHz=0;
};
struct View {const uint8_t *data=nullptr;size_t bytes=0;Status status;};
// Lazy bounded PSRAM allocation. One1..20-second capture; active readers pin
// immutable data until release(). All records include their RFI1 gap counters.
const char *arm(unsigned seconds,uint32_t generation,uint64_t frequencyHz);
void append(const uint8_t *packet,size_t bytes,uint32_t generation);
void finish(bool aborted=true,uint32_t requiredGeneration=0);
Status status();
bool acquire(View &view);
void release(View &view);
bool clear();
void encodeHeader(const Status &status,uint8_t (&header)[HeaderBytes]);
}
