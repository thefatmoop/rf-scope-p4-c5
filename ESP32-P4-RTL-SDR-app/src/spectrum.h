// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cmath>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include "rtl_capture_policy.h"
#ifdef ESP_PLATFORM
#include <dsps_fft2r.h>
extern "C" esp_err_t rf_fft2r_sc16_arp4_(int16_t *data,int size,int16_t *twiddles);
#endif
namespace Spectrum {
constexpr int N=1024, MAX_N=4096, WIDTH=1024;
constexpr float kPi=3.14159265358979323846f;
#ifdef ESP_PLATFORM
using Power=uint32_t;
// Positive float bits preserve ordering for fast integer peak aggregation.
inline float normalizedPower(Power p){return __builtin_bit_cast(float,p);}
#else
using Power=float;
inline float normalizedPower(Power p){return p;}
#endif
inline bool validSize(int n){return n==256||n==512||n==1024||n==2048||n==4096;}
struct FFT {
  int size=N;
#ifdef ESP_PLATFORM
  alignas(16) int16_t fixed[MAX_N*2];
  int16_t windowQ15[MAX_N];
#else
  float data[MAX_N*2],window[MAX_N];
#endif
  Power power[MAX_N];uint16_t reversed[MAX_N];
  FFT(){setSize(N);}
  void setSize(int n){
    size=validSize(n)?n:N;
    int bits=0;for(int v=size;v>1;v>>=1)++bits;
    for(int i=0;i<size;++i){
#ifdef ESP_PLATFORM
      windowQ15[i]=lroundf((0.5f-0.5f*cosf(2*kPi*i/size))*32767);
#else
      window[i]=(0.5f-0.5f*cosf(2*kPi*i/size))*(1.0f/128);
#endif
      unsigned v=i,r=0;
      for(int j=0;j<bits;++j){r=(r<<1)|(v&1);v>>=1;}
      reversed[i]=r;
    }
  }
#ifdef ESP_PLATFORM
  // Wi-Fi and scanout evict flash instructions from the shared cache. Keep
  // the complete hot FFT path in internal instruction RAM.
  __attribute__((section(".iram1"),noinline))
#endif
  void run(const uint8_t *iq){
    const int n=size;
#ifdef ESP_PLATFORM
    int dcI=0,dcQ=0,loI=255,loQ=255,hiI=0,hiQ=0;
    for(int i=0;i<n;++i){int a=iq[2*i],b=iq[2*i+1];dcI+=a;dcQ+=b;loI=std::min(loI,a);loQ=std::min(loQ,b);hiI=std::max(hiI,a);hiQ=std::max(hiQ,b);}
    dcI=dcI*128/n;dcQ=dcQ*128/n;
    int extent=std::max({dcI-loI*128,hiI*128-dcI,dcQ-loQ*128,hiQ*128-dcQ}),shift=0;
    while(extent<=16383&&shift<8){extent*=2;++shift;}
    const int scale=1<<shift;
    // Block floating input uses available Q15 headroom at low tuner gains.
    // Undo this exact power-of-two scale before combining different blocks.
    for(int i=0;i<n;++i){fixed[2*i]=(((int(iq[2*i])*128-dcI)*scale*windowQ15[i])+16384)>>15;fixed[2*i+1]=(((int(iq[2*i+1])*128-dcQ)*scale*windowQ15[i])+16384)>>15;}
    const uint32_t normalizationExponent=uint32_t(26+2*shift)<<23;
    rf_fft2r_sc16_arp4_(fixed,n,dsps_fft_w_table_sc16);
#else
    float dcI=0,dcQ=0;for(int i=0;i<n;++i){dcI+=iq[2*i];dcQ+=iq[2*i+1];}dcI/=n;dcQ/=n;
    for(int i=0;i<n;++i){int j=2*reversed[i];data[j]=(iq[2*i]-dcI)*window[i];data[j+1]=(iq[2*i+1]-dcQ)*window[i];}
    for(int length=2;length<=n;length*=2){int half=length/2;
      for(int j=0;j<half;++j){float wr=cosf(-2*kPi*j/length),wi=sinf(-2*kPi*j/length);
        for(int base=0;base<n;base+=length){int a=2*(base+j),b=2*(base+j+half);
          float tr=wr*data[b]-wi*data[b+1],ti=wr*data[b+1]+wi*data[b];
          data[b]=data[a]-tr;data[b+1]=data[a+1]-ti;data[a]+=tr;data[a+1]+=ti;}}}
#endif
    const float norm=4.0f/(n*n);
    for(int i=0;i<n;++i){int shifted=(i+n/2)&(n-1);
#ifdef ESP_PLATFORM
      int j=2*reversed[shifted];
      int r=fixed[j],q=fixed[j+1];
      uint32_t p=uint32_t(r*r)+uint32_t(q*q);
      // A power-of-two normalization changes only the float exponent. Use a
      // bit cast: memcpy generated four byte stores per bin on this target.
      power[i]=p?__builtin_bit_cast(uint32_t,float(p))-normalizationExponent:0;
#else
      int j=2*shifted;
      power[i]=(data[j]*data[j]+data[j+1]*data[j+1])*norm;
#endif
    }
  }
};
inline constexpr uint32_t rateFor(uint32_t span){return RtlCapture::rateFor(span);}
inline constexpr int binFor(int x,uint32_t span,uint32_t rate,int n=N){return std::clamp(int(n*float(RtlCapture::centerBin(span))+(float(x)/WIDTH-0.5f)*n*span/rate),0,n-1);}
// Half-open bin intervals: repeat a bin when zoomed in; peak-pool only the
// covered bins when zoomed out. No interpolation and no neighboring-bin bleed.
inline constexpr int binEndFor(int x,uint32_t span,uint32_t rate,int n=N){return RtlCapture::fullWidth(span)&&x==WIDTH-1?n:std::max(binFor(x,span,rate,n)+1,binFor(x+1,span,rate,n));}
inline float db(float power){return 10*log10f(std::max(power,1.0e-12f));}
inline uint8_t encode(float db){return uint8_t(std::clamp(int((db+120)*2),0,255));}
inline float decode(uint8_t value){return value*0.5f-120;}
// The upper float bits locate a bucket narrower than 0.5 dB. One exact
// boundary comparison finishes quantization, with no per-bin log or search.
struct PowerQuantizer {
  uint32_t thresholds[256];
  static constexpr uint32_t BASE=0x2b800000u>>19;
  uint8_t buckets[704];
  PowerQuantizer(){for(int i=0;i<256;++i){float p=powf(10.0f,(i*0.5f-120.0f)/10.0f);thresholds[i]=__builtin_bit_cast(uint32_t,p);}
    unsigned code=0;for(unsigned i=0;i<sizeof(buckets);++i){uint32_t bits=(BASE+i)<<19;while(code<255&&bits>=thresholds[code+1])++code;buckets[i]=code;}}
  uint8_t encode(float power)const{
    uint32_t bits=__builtin_bit_cast(uint32_t,power);
    if((bits&0x80000000u)||bits>0x7f800000u)return 0;
    if(bits<thresholds[0])return 0;if(bits>=thresholds[255])return 255;
    unsigned code=buckets[(bits>>19)-BASE];return uint8_t(code+(bits>=thresholds[code+1]));
  }
};
inline uint16_t rgb(int r,int g,int b){return uint16_t(((r&248)<<8)|((g&252)<<3)|(b>>3));}
inline uint16_t color(float value){
  const int stops[5][3]={{2,7,25},{8,44,137},{0,132,209},{139,207,112},{255,232,63}};
  value=std::clamp(value,0.0f,1.0f)*4;int a=std::min(int(value),3);float t=value-a;
  return rgb(stops[a][0]+t*(stops[a+1][0]-stops[a][0]),stops[a][1]+t*(stops[a+1][1]-stops[a][1]),stops[a][2]+t*(stops[a+1][2]-stops[a][2]));
}
}
