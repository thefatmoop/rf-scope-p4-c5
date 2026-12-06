// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

// Presentation only: the native audio worker already supplies real gated,
// pre-volume PCM levels. Sample at 10 Hz, then retire the tiny changed region
// independently in each physical framebuffer as it rotates into service.
namespace LocalLcdAudioMeter {
constexpr unsigned Segments=24,Buffers=3;
constexpr uint32_t UpdateMs=100,FreshMs=300;
enum class State:uint8_t {Off,Wait,Paused,Live,Muted,Squelched};
struct Input {
  bool enabled=false,available=false,ready=false,paused=false;
  bool valid=false,muted=false,squelched=false;
  float rmsDb=-120,peakDb=-120;
  uint32_t ageMs=0,generation=0;
};
struct Reading {
  State state=State::Off;
  int rmsDb=-120;
  uint8_t segments=0,peak=0;
  bool valid=false,showPeak=false;
  bool operator==(const Reading &other)const{
    return state==other.state&&rmsDb==other.rmsDb&&segments==other.segments&&
      peak==other.peak&&valid==other.valid&&showPeak==other.showPeak;
  }
};
inline State state(const Input &in){
  if(!in.enabled)return State::Off;
  if(in.paused)return State::Paused;
  if(!in.available||!in.ready||!in.valid||in.ageMs>FreshMs||
     !std::isfinite(in.rmsDb)||!std::isfinite(in.peakDb))return State::Wait;
  if(in.squelched)return State::Squelched;
  return in.muted?State::Muted:State::Live;
}
inline Reading reading(const Input &in,State current){
  Reading out;out.state=current;
  out.valid=current==State::Live||current==State::Muted||current==State::Squelched;
  if(!out.valid)return out;
  const float rms=std::clamp(in.rmsDb,-120.f,0.f),peak=std::clamp(in.peakDb,-120.f,0.f);
  out.rmsDb=int(std::lround(rms));
  out.segments=uint8_t(std::clamp(int((rms+60.f)*Segments/60.f),0,int(Segments)));
  out.showPeak=peak>=-60.f;
  out.peak=uint8_t(std::clamp(int((peak+60.f)*(Segments-1)/60.f),0,int(Segments-1)));
  return out;
}
inline const char *label(State value){
  switch(value){case State::Off:return "OFF";case State::Wait:return "WAIT";
    case State::Paused:return "PAUSED";case State::Muted:return "MUTED";
    case State::Squelched:return "SQUELCH";default:return "LIVE";}
}
class Cache {
  Reading current{},rendered[Buffers]{};
  bool sampled=false,drawn[Buffers]{};
  uint32_t sampledAt=0,generation=0;
public:
  const Reading &update(uint32_t now,const Input &in){
    const State next=state(in);
    // Safety/ownership transitions are immediate, even between meter ticks.
    // The next three serviced buffers must not revive a stale valid bar.
    if(!sampled||generation!=in.generation||current.state!=next||uint32_t(now-sampledAt)>=UpdateMs){
      current=reading(in,next);sampledAt=now;generation=in.generation;sampled=true;
    }
    return current;
  }
  bool needsDraw(unsigned buffer)const{return buffer<Buffers&&(!drawn[buffer]||!(rendered[buffer]==current));}
  void didDraw(unsigned buffer){if(buffer<Buffers){rendered[buffer]=current;drawn[buffer]=true;}}
  void invalidate(unsigned buffer){if(buffer<Buffers)drawn[buffer]=false;}
};
}
