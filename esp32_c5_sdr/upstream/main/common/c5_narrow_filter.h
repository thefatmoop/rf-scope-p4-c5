/* SPDX-License-Identifier: GPL-3.0-or-later
 * P4 1 MHz view: 20 MS/s -> filtered 2 MS/s, decimation by ten.
 * Q15 equiripple FIR, passband +/-500 kHz, first displayed-band aliases
 * start at +/-1.5 MHz. Quantized response: <0.34 dB passband variation,
 * >53 dB stopband rejection. See scripts/check_narrow_filter.py.
 */
#pragma once
#include <stdint.h>
#define C5_NARROW_DECIMATION 10u
#define C5_NARROW_TAPS 48u
static const int16_t c5_narrow_taps[C5_NARROW_TAPS] = {
    21,-29,-52,-89,-137,-193,-250,-301,-335,-342,-311,-231,
    -95,101,357,666,1019,1399,1785,2156,2487,2758,2950,3050,
    3050,2950,2758,2487,2156,1785,1399,1019,666,357,101,-95,
    -231,-311,-342,-335,-301,-250,-193,-137,-89,-52,-29,21
};
static inline int32_t c5_i(uint32_t w) { return ((int32_t)(w<<22))>>22; }
static inline int32_t c5_q(uint32_t w) { return ((int32_t)(w<<12))>>22; }
static inline int32_t c5_round_iq(int32_t acc) {
    int32_t v=acc>=0?(acc+16384)/32768:-((-acc+16384)/32768);
    return v>511?511:v< -512?-512:v;
}
/* Packed IQ10, in place. Output j never overwrites a future input j*10.
 * 512 * sum(abs(taps)) < 2^31, including symmetric-pair accumulation. */
static void c5_filter_iq(uint32_t *w,unsigned n,unsigned decimation,const int16_t *taps,unsigned count) {
    uint32_t gain=w[0]&0xfff00000u;
    for(unsigned j=0;j<n;++j) {
        const uint32_t *p=w+j*decimation;
        int32_t si=0,sq=0;
        for(unsigned k=0;k<count/2;++k) {
            uint32_t a=p[k],b=p[count-1-k];
            si+=(c5_i(a)+c5_i(b))*taps[k];
            sq+=(c5_q(a)+c5_q(b))*taps[k];
        }
        w[j]=gain|((uint32_t)c5_round_iq(si)&1023u)|
             (((uint32_t)c5_round_iq(sq)&1023u)<<10);
    }
}

static const int16_t c5_taps_5mhz[] = {
43,48,69,92,112,127,133,126,103,61,2,-74,-163,-256,-347,-422,
-472,-484,-446,-352,-194,28,309,643,1015,1408,1802,2175,2505,2773,2962,3059,
3059,2962,2773,2505,2175,1802,1408,1015,643,309,28,-194,-352,-446,-484,-472,
-422,-347,-256,-163,-74,2,61,103,126,133,127,112,92,69,48,43};
static const int16_t c5_taps_10mhz[] = {
79,154,233,255,162,-75,-425,-781,-976,-823,-190,939,2427,4003,5324,6077,
6077,5324,4003,2427,939,-190,-823,-976,-781,-425,-75,162,255,233,154,79};
static const int16_t c5_taps_20mhz[] = {
65,160,161,-10,-304,-407,-75,571,901,319,-1035,-1981,-1038,2300,6778,9980,
9980,6778,2300,-1038,-1981,-1035,319,901,571,-75,-407,-304,-10,161,160,65};
typedef struct {unsigned divider,decimation,count;const int16_t *taps;} c5_filter_profile;
static c5_filter_profile c5_profile(unsigned rate) {
    if(rate==6)return (c5_filter_profile){2,10,48,c5_narrow_taps};
    if(rate==7)return (c5_filter_profile){0,10,64,c5_taps_5mhz};
    if(rate==8)return (c5_filter_profile){0,5,32,c5_taps_10mhz};
    return (c5_filter_profile){0,3,32,c5_taps_20mhz};
}
/* Positive mixer shift: C5 I+jQ has reversed RF frequency orientation.
 * 800 phases give exact 100 kHz steps at 80 MS/s, or 4 steps at 20 MS/s.
 * The PLL stays on the calibrated whole-MHz path in both RF bands. */
static void c5_mix_iq(uint32_t *w,unsigned n,int step,const int16_t *sine) {
    if(!step)return;
    int32_t mi=0,mq=0;
    for(unsigned j=0;j<n;j++){mi+=c5_i(w[j]);mq+=c5_q(w[j]);}
    mi=mi>=0?(mi+(int)n/2)/(int)n:-((-mi+(int)n/2)/(int)n);
    mq=mq>=0?(mq+(int)n/2)/(int)n:-((-mq+(int)n/2)/(int)n);
    unsigned phase=0;
    for(unsigned j=0;j<n;j++) {
        const int32_t i=c5_i(w[j])-mi,q=c5_q(w[j])-mq;
        const int32_t sn=sine[phase],cs=sine[(phase+200)%800];
        w[j]=(w[j]&0xfff00000u)|((uint32_t)c5_round_iq(i*cs-q*sn)&1023u)|
             (((uint32_t)c5_round_iq(i*sn+q*cs)&1023u)<<10);
        int next=(int)phase+step;phase=next<0?next+800:next>=800?next-800:next;
    }
}
