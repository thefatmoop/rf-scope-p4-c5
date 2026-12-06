// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <algorithm>
#include <initializer_list>
#include "rtl_capture_policy.h"
#include "../../shared/rf_sweep.h"
struct RxConfig {uint64_t center=433920000;uint32_t span=500000;int gain=297;int threshold=-55;int fftSize=1024;uint32_t revision=1;int source=0;int ifGain=163,rtlAgc=0;};
namespace Sources {
inline constexpr bool rtl(int source){return source==0||source==4;}
inline constexpr int host(int source){return rtl(source)?0:source;}
inline constexpr uint64_t offset(int source){return source==4?125000000ULL:0;}
inline constexpr uint64_t hardwareCenter(const RxConfig &c){return c.center+offset(c.source);}
inline constexpr const char *name(int source){return source==4?"Nooelec + HamItUpV2":source==3?"ESP32-C5":source==2?"LR2021":source==1?"ESP32-S3":"NOOELEC";}
// C5 ranges are experimentally measured LO ranges, not guaranteed sensitivity.
inline constexpr uint64_t low(int source){return source==4?300ULL:source==3?2130000000ULL:source==2?100000000ULL:source?1850000000ULL:24000000ULL;}
inline constexpr uint64_t high(int source){return source==4?65000000ULL:source==3?5990000000ULL:source==2?2700000000ULL:source?2750000000ULL:1765000000ULL;}
inline constexpr bool validCenter(int source,uint64_t hz){return source>=0&&source<=4&&hz>=low(source)&&hz<=high(source)&&(source!=3||hz<=2730000000ULL||hz>=4790000000ULL);}
inline constexpr uint64_t clampCenter(int source,int64_t hz){hz=std::clamp<int64_t>(hz,low(source),high(source));if(source==3&&hz>2730000000LL&&hz<4790000000LL)hz=hz<3760000000LL?2730000000LL:4790000000LL;return uint64_t(hz);}
inline constexpr uint64_t tune(int source,int64_t hz){auto v=clampCenter(source,hz);uint64_t step=source==3?100000:!rtl(source)?1000:1;return ((v+step/2)/step)*step;}
inline constexpr int maxGain(int source){return source==3?100:source==2?13:!rtl(source)?82:496;}
inline constexpr bool c5LowBand(uint64_t hz){return hz>=2130000000ULL&&hz<=2730000000ULL;}
inline constexpr bool rtlSweep(const RxConfig &c){return rtl(c.source)&&(c.span==5000000||c.span==10000000||c.span==30000000);}
inline constexpr bool sweeping(const RxConfig &c){return rtlSweep(c)||(c.source==3&&c.span>40000000);}
inline constexpr bool spanInBand(int source,uint32_t span,uint64_t center){return validCenter(source,center)&&(!rtl(source)||span<=RtlCapture::FullSpan||(center>=low(source)+span/2&&center<=high(source)-span/2))&&(source!=3||span<=40000000||(center>=((center<3000000000ULL)?2130000000ULL:4790000000ULL)+span/2&&center<=((center<3000000000ULL)?2730000000ULL:5990000000ULL)-span/2));}
inline constexpr void normalizeBand(RxConfig &c){
  if(rtl(c.source)&&c.span==100000000)c.span=30000000;
  if(rtlSweep(c)){
    c.center=std::clamp<uint64_t>(c.center,low(c.source)+c.span/2,high(c.source)-c.span/2);
  }else if(sweeping(c)){
    const bool lowBand=c.center<3000000000ULL;
    if(lowBand&&c.span>600000000)c.span=600000000;
    uint64_t lo=lowBand?2130000000ULL:4790000000ULL,hi=lowBand?2730000000ULL:5990000000ULL;
    c.center=std::clamp<uint64_t>(((c.center+500000)/1000000)*1000000,lo+c.span/2,hi-c.span/2);
  }else if(!spanInBand(c.source,c.span,c.center))c.span=5000000;
}
inline constexpr uint32_t rate(const RxConfig &c){return c.source==3?(c.span==1000000?2000000:c.span==5000000?8000000:c.span==10000000?16000000:c.span==20000000?26666667:80000000):c.source==2?125000:!rtl(c.source)?(c.span==1000000?2000000:c.span<=10000000?16000000:c.span<=20000000?40000000:80000000):RtlCapture::rateFor(c.span);}
inline constexpr int bin(int x,const RxConfig &c){return sweeping(c)?std::clamp(x*2,0,2048):std::clamp(int(c.fftSize*(!rtl(c.source)?0.5:RtlCapture::centerBin(c.span))+(double(x)/1024-0.5)*c.fftSize*c.span/rate(c)),0,c.fftSize-1);}
inline constexpr int end(int x,const RxConfig &c){return rtl(c.source)&&RtlCapture::fullWidth(c.span)&&x==1023?c.fftSize:std::max(bin(x,c)+1,bin(x+1,c));}
inline constexpr bool validSpan(int source,uint32_t span){if(source==3)return span==1000000||span==5000000||span==10000000||span==20000000||span==40000000||span==80000000||span==160000000||span==320000000||span==600000000||span==1200000000;if(source==2)return span==25000||span==50000||span==100000;if(!rtl(source)){for(auto s:{1000000,2000000,5000000,10000000,20000000,40000000,60000000})if(span==s)return true;}else{for(auto s:{25000,50000,100000,200000,500000,1000000,1600000,2000000,3200000,5000000,10000000,30000000})if(span==s)return true;}return false;}
}
