/* SPDX-License-Identifier: GPL-2.0-or-later
 * Native16k fixed-storage adaptation of multimon-ng demod_dtmf.c.
 * Copyright (C)1996 Thomas Sailer, (C)2024 Jason Lingohr.
 * Original source and full license retained in validation/data-20261107.
 * Changes: callbacks instead of printing/JSON;16000Hz/160sample blocks;
 * fixed512-entry sine table; require a complete40ms window, reset last=-1,
 * and reject sub−50dBFS windows. Energy/dominance/twist tests retain upstream.
 */
#include "dtmf.h"
#include <math.h>
#include <string.h>
static const char digits[]="123A456B789C*0#D";
static int maximum(const float *values){
    int best=-1;float peak=0;for(int n=0;n<4;++n)if(values[n]>peak){peak=values[n];best=n;}
    if(best<0)return -1;for(int n=0;n<4;++n)if(n!=best&&values[n]>peak*.1f)return -1;return best;
}
void dtmf_reset(dtmf_ctx_t *s){
    memset(s->energy,0,sizeof(s->energy));memset(s->tone,0,sizeof(s->tone));memset(s->phase,0,sizeof(s->phase));s->samples=s->blocks=0;s->last=-1;
}
void dtmf_init(dtmf_ctx_t *s,dtmf_callback_t callback,void *user){
    memset(s,0,sizeof(*s));s->callback=callback;s->user=user;
    static const unsigned frequencies[]={1209,1336,1477,1633,697,770,852,941};
    for(unsigned n=0;n<512;++n)s->sine[n]=sinf(6.283185307179586f*n/512);
    for(unsigned n=0;n<8;++n)s->increment[n]=(uint16_t)(frequencies[n]*65536u/16000u);
    dtmf_reset(s);
}
static int block(dtmf_ctx_t *s){
    float energy=0,correlations[16]={0};for(int n=0;n<4;++n){energy+=s->energy[n];for(int k=0;k<16;++k)correlations[k]+=s->tone[n][k];}
    for(int k=0;k<8;++k)correlations[k]=correlations[k]*correlations[k]+correlations[k+8]*correlations[k+8];
    memmove(s->energy+1,s->energy,3*sizeof(float));s->energy[0]=0;
    memmove(s->tone+1,s->tone,3*sizeof(s->tone[0]));memset(s->tone[0],0,sizeof(s->tone[0]));
    if(s->blocks<4||energy<640.0f*1e-5f)return -1;
    const int high=maximum(correlations),low=maximum(correlations+4);if(high<0||low<0)return -1;
    if(energy*(640*.5f)*.4f>correlations[high]+correlations[low+4])return -1;
    if(correlations[high]*3<correlations[low+4]||correlations[low+4]*3<correlations[high])return -1;
    return high|(low<<2);
}
void dtmf_process(dtmf_ctx_t *s,const int16_t *pcm,size_t count){
    for(size_t n=0;n<count;++n){
        const float value=pcm[n]/32768.0f;s->energy[0]+=value*value;
        for(unsigned k=0;k<8;++k){const unsigned phase=s->phase[k]>>7;
            s->tone[0][k]+=s->sine[(phase+128)&511]*value;s->tone[0][k+8]+=s->sine[phase]*value;
            s->phase[k]=(uint16_t)(s->phase[k]+s->increment[k]);}
        if(++s->samples==160){s->samples=0;if(s->blocks<4)++s->blocks;const int digit=block(s);
            if(digit>=0&&digit!=s->last&&s->callback)s->callback(digits[digit],s->user);s->last=digit;}
    }
}
