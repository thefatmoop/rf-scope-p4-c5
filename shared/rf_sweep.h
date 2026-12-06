// SPDX-License-Identifier: GPL-3.0-or-later
// Shared C/C++ sweep geometry. All frequencies here are integer kHz.
#pragma once
#include <stdint.h>
#define RF_SWEEP_BINS 2048u
#define RF_SWEEP_RATE 80000000u
#define RF_SWEEP_STEP_KHZ 16000u
static inline int rf_sweep_width(uint32_t width) {
    return width==80000 || width==160000 || width==320000 || width==600000 || width==1200000;
}
static inline int rf_sweep_valid(uint32_t center,uint32_t width) {
    if(!rf_sweep_width(width) || center%1000) return 0;
    uint32_t half=width/2;
    return (center>=2130000+half && center<=2730000-half) ||
           (center>=4790000+half && center<=5990000-half);
}
static inline unsigned rf_sweep_hops(uint32_t width) { return (width+RF_SWEEP_STEP_KHZ-1)/RF_SWEEP_STEP_KHZ; }
static inline uint32_t rf_sweep_lo(uint32_t center,uint32_t width,unsigned hop) {
    return center-width/2+((width*(2*hop+1)/(2*rf_sweep_hops(width))+500)/1000)*1000;
}
typedef struct { uint16_t first,end; uint8_t hop; } rf_sweep_bin;
// Choose the nearest LO whose entire output cell avoids +/-2 native DC bins.
// Each cell peak-pools actual FFT bins; no interpolation or cross-hop averaging.
// Overlap supplies real measurements where another hop has its DC guard.
static inline rf_sweep_bin rf_sweep_map(uint32_t width,unsigned fft,unsigned x) {
    int64_t a=(int64_t)x*width, b=(int64_t)(x+1)*width;
    int64_t best=INT64_MAX;rf_sweep_bin result={0,0,0};
    for(unsigned h=0;h<rf_sweep_hops(width);h++) {
        int64_t lo=(int64_t)rf_sweep_lo(width/2,width,h)*RF_SWEEP_BINS;
        int64_t left=a-lo,right=b-lo;
        int64_t guard=(int64_t)160000*RF_SWEEP_BINS/fft;
        if(left< -18000LL*RF_SWEEP_BINS || right>18000LL*RF_SWEEP_BINS ||
           (left<guard && right> -guard))continue;
        int64_t distance=a+b-2*lo;if(distance<0)distance=-distance;
        if(distance>=best)continue;
        best=distance;
        const int64_t denom=80000LL*RF_SWEEP_BINS;
        result.first=(uint16_t)(((left+40000LL*RF_SWEEP_BINS)*fft)/denom);
        result.end=(uint16_t)(((right+40000LL*RF_SWEEP_BINS)*fft+denom-1)/denom);
        result.hop=(uint8_t)h;
    }
    return result;
}
