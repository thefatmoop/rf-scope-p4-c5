// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

// Waveshare ESP32-P4-WIFI6-Touch-LCD-5: ES8311 -> NS4150B -> speaker.
// begin() and write() belong to one audio task. mute(true) may be called by
// another task: it immediately disables the amplifier, without I2C or waits.
namespace SpeakerOutput {
constexpr unsigned SampleRate=48000,MaxFrames=960;
struct Stats {bool ready=false,muted=true;uint32_t frames=0,writes=0,failures=0,lastWriteAt=0;};
// Call after Wire.begin(7,8). No test tone; startup always remains muted.
bool begin();
// Signed16 mono, already volume-scaled. At most20ms of data per call; a full
// call has a40ms whole-call wait budget, including scheduling preemption.
// Failure immediately mutes the speaker.
bool write(const int16_t *mono,size_t frames);
void mute(bool muted);
bool ready();
Stats stats();
void diagnostics();
}
