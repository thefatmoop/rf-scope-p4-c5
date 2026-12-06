// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "receiver.h"
namespace WebRemote {
// Boot-lifetime token, also returned by /api/state. Only expose after sameOrigin.
const char *controlToken();
enum Field : uint32_t {CENTER=1<<0,SPAN=1<<1,GAIN=1<<2,FFT=1<<3,SPEED=1<<4,PALETTE=1<<5,FLOOR=1<<6,RANGE=1<<7,THRESHOLD=1<<8,STEP=1<<9,PAUSED=1<<10,HOLD=1<<11,AUTO_LEVEL=1<<12,RESET_LEVELS=1<<13,CLEAR_HOLD=1<<14,SOURCE=1<<15,IF_GAIN=1<<16,RTL_AGC=1<<17};
struct Control {uint32_t mask=0,id=0,span=0;uint64_t center=0;int source=0,ifGain=163,rtlAgc=0,gain=0,fft=0,speed=0,palette=0,floor=0,range=0,threshold=0,step=0;bool paused=false,hold=false;};
struct State {
  uint32_t version=0,command=0,receiverRevision=0,viewEpoch=0,holdRevision=0,span=0,rate=0,at=0,rowAge=0,queueDrops=0;
  uint64_t center=0,dropped=0;int source=0,ifGain=163,rtlAgc=0,coverage=-1,gain=0,fft=0,speed=0,palette=0,floor=0,range=0,threshold=0,step=0,receiver=0;
  float fps=0,peak=-120,duty=-1;bool paused=false,hold=false,gaps=false,sourceFallback=false,capturePaused=false,settingsMenuOpen=false;
  uint32_t lcdFrames=0,lcdIntervalP95Us=0,lcdIntervalP99Us=0,lcdIntervalMaxUs=0,lcdRenderP99Us=0,lcdLateFrames=0,lcdMissedSlots=0;
};
struct NetworkInfo {
  bool enabled=true,connected=false,ap=false,hostAP=false,trying=false,scanning=false,hasPassword=false;
  char ssid[33]{},savedSsid[33]{},ip[16]{},apSsid[33]{},apPassword[17]{},apIp[16]{},message[112]{};int rssi=0;
  uint32_t version=0;unsigned clients=0;
  int scanCount=0;char networks[6][33]{};
};
struct WifiConfig {bool enabled=true,replacePassword=false,setupAP=false,temporary=false;char ssid[33]{},password[64]{};};
void begin();
bool healthy(); // HTTP worker heartbeat, serviced without blocking the UI.
bool networkReady(); // Fresh network evidence, rather than cached association alone.
void maintenanceDisplayReady(bool ready); // UI-task acknowledgment after display transitions.
void requestRecoveryAP(); // Trial-update recovery only; never persists mode/credentials.
bool hasViewer(); // A paused raw viewer still owns the remote display lease.
bool localControl();
void takeLocalControl();
void stopBrowserListening();
void resumeRemoteControl(); // Explicit authenticated reconnect only.
bool nextControl(Control &control);
void publishState(const State &state);
uint32_t nextEpoch();
bool streaming();
void publishSpectrum(const uint8_t *intensities,int fftSize,const RxConfig &cfg,const SpectrumRow &row);
// /stream defaults to RFSv2 chronological rows. WebSocket text "live" opts into
// RFSv3: row flags GAP=1, LIVE=2, HISTORY=4; one row may carry both roles.
// "next" or "next N" (1..8) returns bounded packet credits. /api/stream is a
// read-only HTTP-owner snapshot of enqueue, socket-byte, pacing and backlog data.
// RawRtc uses its own worker buffer and a nonblocking latest-only RFSv3 copy;
// its negotiating/connected peer shares the raw display lease and viewer limit.
NetworkInfo network();
bool configureWifi(const WifiConfig &config);
bool requestScan();
void serialWifi(const char *json);
void networkDiagnostics();
}
