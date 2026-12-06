// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include "receiver_config.h"

// Device-owned decoding. HTTP and a future touch menu use this same interface.
// No browser session, speaker or network connection is needed after START.
namespace DecodeService {
enum class Mode:uint8_t {Pocsag,Fsk,Gfsk,Adsb,LoRa,Flex,Aprs,Same,Dtmf};
enum class Polarity:uint8_t {Auto,Normal,Invert};
struct Settings {
  bool enabled=false;
  Mode mode=Mode::Pocsag;
  uint64_t frequencyHz=0;
  double bandwidth=25000;
  uint32_t baud=0; // POCSAG auto; FLEX/data auto/fixed; FSK/GFSK needs a baud.
  Polarity polarity=Polarity::Auto;
  uint8_t sf=7;
};
struct Message {
  uint32_t sequence=0,at=0,generation=0,baud=0;
  uint64_t frequencyHz=0;
  Mode mode=Mode::Pocsag;
  double bandwidth=0;
  uint64_t unixMs=0; // Zero if optional network time has not been acquired.
  int32_t address=-1,function=-1;
  uint16_t correctedBits=0,payloadLength=0;
  uint8_t sf=0,cr=0;
  // FLEX capcodes may exceed JavaScript's exact integer range. Their decimal
  // representation is authoritative; the POCSAG numeric address stays intact.
  char addressText[21]{};
  uint32_t symbolRate=0,fiw=0,biw=0,vector=0;
  uint16_t codewords=0;
  uint8_t levels=0,phase=0,cycle=0,frame=0,messageType=0;
  bool supported=false,fragmented=false,longAddress=false;
  bool truncated=false,verified=false,hasSnr=false;
  float snrDb=0,cfoHz=0;
  char text[513]{},hex[769]{},integrity[40]{};
};
struct Stats {
  Settings settings;
  bool available=false,narrowAvailable=false,adsbAvailable=false,loraAvailable=false,flexAvailable=false,dataAvailable=false;
  bool enabled=false,ready=false;
  uint32_t generation=1,receiverRevision=0,samples=0,inputPackets=0,inputGaps=0,decoded=0;
  uint32_t processUs=0,maxProcessUs=0,lastInputAt=0,lastResultAt=0;
  uint32_t latestSequence=0,oldestSequence=0,retainedMessages=0,evictedMessages=0;
  uint32_t inputDrops=0,stackFreeBytes=0;
  uint32_t outputDrops=0;
  bool synchronized=false;
  uint32_t detectedBaud=0,syncs=0,codewords=0,bchErrors=0,completedBatches=0,preambleHits=0,nearSyncMinBits=32;
  float signalDb=-120,frequencyOffsetHz=0;
  uint32_t flexLevels=0,flexFrames=0,flexFiwErrors=0,flexParityErrors=0,flexVectorErrors=0,flexUnsupported=0;
  uint64_t dataAudioSamples=0;
  uint32_t dataErasures=0;
  bool selfTestRunning=false;
  int selfTestPassed=0,selfTestFailed=0;
  char reason[80]="Off";
};
const char *modeName(Mode mode);
const char *polarityName(Polarity polarity);
bool begin();
// Serializes complete audio/decoder START handoffs, including callbacks. STOP
// remains nonblocking and can cancel an in-progress start. Recursive so a UI
// adapter may guard a read/modify/configure transaction around configure().
class InputGuard {
public:
  InputGuard();~InputGuard();
  InputGuard(const InputGuard&)=delete;InputGuard&operator=(const InputGuard&)=delete;
private:bool held_=false;
};
// Called before an enabled configuration, outside all service locks. The app
// uses this to retire browser/native audio before acquiring the one IQ tap.
void setAudioStopCallback(void (*stopAudio)());
// Returns a bounded static error string, or nullptr on success. Invalid
// requests leave the current decoder running. Configure never tunes the radio.
const char *configure(const Settings &settings,const RxConfig &receiver,bool paused,uint32_t expectedGeneration=0);
void stop(const char *reason="Stopped");
// Disabled, stopped generation observed, no fixture/configuration/packet DSP
// still executing. STOP is nonblocking; maintenance waits on this separately.
bool quiescent();
void sync(const RxConfig &receiver,bool paused);
Stats snapshot();
void diagnostics();
// Bounded RAM-only log, oldest first. Sequence numbers survive CLEAR. Results
// retain their own mode/carrier/generation across subsequent configurations.
size_t copyMessages(uint32_t after,Message *destination,size_t capacity,bool &missed,bool &more);
void clearMessages();
void requestSelfTest();
}
