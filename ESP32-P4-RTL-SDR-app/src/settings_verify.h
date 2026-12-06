// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <limits>

// Read back the exact key/type layout written by main.cpp. This helper never
// loads a source into live RAM, normalizes a value, writes NVS, or changes state.
namespace SettingsVerify {
namespace Detail {
struct SourceKeys {const char *center,*span,*gain,*fft,*floor,*range,*step,*ifGain,*rtlAgc;};
inline constexpr SourceKeys keys[]={
  {"center","span","gain","fft","floor2","range2","step","ifGain","rtlAgc"},
  {"scenter","sspan","sgain","sfft","sfloor","srange","sstep",nullptr,nullptr},
  {"lrcenter","lrspan","lrgain","lrfft","lrfloor","lrrange","lrstep",nullptr,nullptr},
  {"c5center","c5span","c5gain","c5fft","c5floor","c5range","c5step",nullptr,nullptr},
  {"hcenter","hspan","hgain","hfft","hfloor","hrange","hstep","hifGain","hrtlAgc"}
};
template<class Prefs> bool integer(Prefs &prefs,const char *key,int32_t expected){
  const int32_t different=expected==std::numeric_limits<int32_t>::min()?std::numeric_limits<int32_t>::max():std::numeric_limits<int32_t>::min();
  return prefs.isKey(key)&&prefs.getInt(key,different)==expected;
}
template<class Prefs> bool unsignedInteger(Prefs &prefs,const char *key,uint32_t expected){
  return prefs.isKey(key)&&prefs.getUInt(key,~expected)==expected;
}
template<class Prefs> bool wideInteger(Prefs &prefs,const char *key,uint64_t expected){
  return prefs.isKey(key)&&prefs.getULong64(key,~expected)==expected;
}
template<class Prefs> bool boolean(Prefs &prefs,const char *key,bool expected){
  return prefs.isKey(key)&&prefs.getBool(key,!expected)==expected;
}
}
// Expected has the SourceSettings members from main.cpp. IF/RTL controls are
// persisted only for the physical RTL receiver's plain/upconverter profiles.
template<class Prefs,class Expected> bool verifySource(Prefs &prefs,int source,const Expected &s){
  if(source<0||source>=5)return false;
  const auto &key=Detail::keys[source];
  if(source==3){if(!Detail::wideInteger(prefs,key.center,uint64_t(s.center)))return false;}
  else if(uint64_t(s.center)>std::numeric_limits<uint32_t>::max()||!Detail::unsignedInteger(prefs,key.center,uint32_t(s.center)))return false;
  return Detail::unsignedInteger(prefs,key.span,uint32_t(s.span))&&
    Detail::integer(prefs,key.gain,s.gain)&&Detail::integer(prefs,key.fft,s.fft)&&
    Detail::integer(prefs,key.floor,s.floor)&&Detail::integer(prefs,key.range,s.range)&&
    Detail::integer(prefs,key.step,s.step)&&
    ((source!=0&&source!=4)||(Detail::integer(prefs,key.ifGain,s.ifGain)&&Detail::integer(prefs,key.rtlAgc,s.rtlAgc)));
}
// Expected has GlobalSettings's source/threshold/seconds/palette/hold members.
template<class Prefs,class Expected> bool verifyGlobals(Prefs &prefs,const Expected &s){
  return Detail::integer(prefs,"source",s.source)&&Detail::integer(prefs,"threshold",s.threshold)&&
    Detail::integer(prefs,"seconds",s.seconds)&&Detail::integer(prefs,"palette",s.palette)&&Detail::boolean(prefs,"hold",s.hold);
}
}
