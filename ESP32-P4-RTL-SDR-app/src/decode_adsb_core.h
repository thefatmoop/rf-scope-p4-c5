// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

// Portable, allocation-free Mode S extended-squitter decoder. Call from the
// low-priority DecodeService worker after dequeuing a complete RFA1 candidate.
// Never run the PPM timing search or field interpretation in the USB reader.
namespace DecodeAdsbCore {
constexpr uint32_t Magic=0x31414652,InputRate=2048000,FrequencyHz=1090000000;
constexpr size_t HeaderBytes=40,SamplesPerFrame=264,FrameBytes=568,MessageBytes=14;
enum AltitudeSource:uint8_t {NoAltitude=0,Barometric=1,Gnss=2};
struct Result {
  uint32_t generation=0,sequence=0,revision=0,frequencyHz=FrequencyHz,firstSample=0;
  char text[512]{},hex[29]{},address[7]{},icao[7]{},callsign[9]{};
  uint8_t df=0,typeCode=0,controlField=0,category=0,subtype=0;
  bool crcValid=false,hasIcao=false,hasCallsign=false,hasAltitude=false;
  bool hasVelocity=false,hasVerticalRate=false,hasCpr=false,cprOdd=false;
  int32_t altitudeFeet=0,verticalRateFeetPerMinute=0;
  uint32_t groundSpeedKnots=0,cprLatitude=0,cprLongitude=0;
  float trackDegrees=0,confidence=0;
  AltitudeSource altitudeSource=NoAltitude;
};
// Returns only CRC24-valid112-bit DF17/18 frames. No bit-flip correction,
// aircraft guessing, or inferred position from one unpaired CPR message.
// The caller owns session/generation/revision validation before publication.
bool decodeFrame(const uint8_t *frame,size_t bytes,Result &result);
// Portable reference/validation entry point; exactly28 hexadecimal characters.
bool decodeHex(const char *hex,Result &result);
uint32_t crc24(const uint8_t *bytes,size_t count);
}
