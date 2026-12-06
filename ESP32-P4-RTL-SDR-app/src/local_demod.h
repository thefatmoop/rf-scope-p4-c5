// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "listen_dsp_core.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

// Native mono demodulator. RF mixing/decimation runs at the original sample
// clock; demodulation and gain control retain state across input blocks.
// All storage is fixed size and every mode emits exactly 32000 mono samples/s.
namespace LocalDemod {
enum class Mode {AM,FM,WFM,LSB,USB};
constexpr float Pi=3.14159265358979323846f;
constexpr uint32_t OutputRate=32000;
// Equivalent to lroundf for finite PCM-range values, without a software math
// call per256kHz WFM sample. Compare the fractional part after truncation rather
// than adding0.5f: that addition can round a value just below a half up by1LSB.
inline int32_t roundBounded(float value){
  const int32_t whole=int32_t(value);const float fraction=value-float(whole);
  return whole+int32_t(fraction>=.5f)-int32_t(fraction<=-.5f);
}

// WFM needs a phase discriminator256000times/s. A ninth-order atan polynomial
// on[0,1], folded across octants, avoids a software transcendental per RF sample.
// Measured error is<2e-5rad across all quadrants; zero power has zero phase.
inline float fastAtan2(float y,float x){
  const float ax=std::fabs(x),ay=std::fabs(y),maximum=std::max(ax,ay);
  if(!(maximum>0)||!std::isfinite(maximum))return 0;
  const float z=std::min(ax,ay)/maximum,z2=z*z;
  float angle=z*(.9998660f+z2*(-.3302995f+z2*(.1801410f+z2*(-.0851330f+z2*.0208351f))));
  if(ay>ax)angle=Pi/2-angle;
  if(x<0)angle=Pi-angle;
  return y<0?-angle:angle;
}

inline constexpr float rfHalfWidth(Mode m){return m==Mode::WFM?100000.f:m==Mode::FM?6250.f:m==Mode::AM?5000.f:3000.f;}

class ComplexFir {
  static constexpr unsigned N=161,Ring=256;
  float hi[Ring]{},hq[Ring]{},ci[N]{},cq[N]{};
  unsigned at=0;bool realOnly=false;
public:
  void reset(float low,float high){
    at=0;realOnly=low==-high;std::fill(hi,hi+Ring,0);std::fill(hq,hq+Ring,0);
    // Blackman windowed complex bandpass. Centering zero gives a real LPF.
    const float width=(high-low)/2,center=(high+low)/2;
    float sum=0;
    for(unsigned n=0;n<N;++n){const float x=float(n)-float(N-1)/2;
      const float window=.42f-.5f*std::cos(2*Pi*n/(N-1))+.08f*std::cos(4*Pi*n/(N-1));
      const float value=(x==0?2*width/OutputRate:std::sin(2*Pi*width*x/OutputRate)/(Pi*x))*window;
      ci[n]=value;sum+=value;
    }
    for(unsigned n=0;n<N;++n){const float phase=2*Pi*center*(float(n)-float(N-1)/2)/OutputRate,value=ci[n]/sum;ci[n]=value*std::cos(phase);cq[n]=value*std::sin(phase);}
  }
  void push(float &i,float &q){
    hi[at]=i;hq[at]=q;
    const unsigned center=(at-N/2)&(Ring-1);float a=ci[N/2]*hi[center],b=ci[N/2]*hq[center];
    // Real coefficients are symmetric and imaginary coefficients antisymmetric.
    // Pair both ends: half as many multiplies, with masked SRAM ring indexing.
    for(unsigned n=0;n<N/2;++n){const unsigned l=(at-n)&(Ring-1),r=(at-(N-1-n))&(Ring-1);
      a+=ci[n]*(hi[l]+hi[r]);b+=ci[n]*(hq[l]+hq[r]);
      if(!realOnly){a-=cq[n]*(hq[l]-hq[r]);b+=cq[n]*(hi[l]-hi[r]);}
    }
    at=(at+1)&(Ring-1);i=a;q=b;
  }
};

// WFM stays complex at256kHz until after the frequency discriminator. Applying
// the existing32kHz narrow channelizer before discrimination would destroy FM.
class WideChannel {
  static constexpr unsigned N=31,Ring=32;
  int16_t hi[Ring]{},hq[Ring]{},coeff[N]{};
  ListenCore::Cic4 cic;
  ListenCore::CicCompensation compensation;
  uint32_t phase=0,step=0;
  unsigned at=0;bool useCic=false;
public:
  void reset(uint32_t rate,int32_t offset){
    std::fill(hi,hi+Ring,0);std::fill(hq,hq+Ring,0);at=phase=0;step=ListenCore::phaseStep(rate,offset);
    const unsigned factor=rate/256000;useCic=factor>1;cic.reset(factor);compensation.reset(factor);
    float values[N],sum=0;
    for(unsigned n=0;n<N;++n){const float x=float(n)-float(N-1)/2,window=.42f-.5f*std::cos(2*Pi*n/(N-1))+.08f*std::cos(4*Pi*n/(N-1));values[n]=(x==0?190000.f/256000:std::sin(2*Pi*95000*x/256000)/(Pi*x))*window;sum+=values[n];}
    int total=0;for(unsigned n=0;n<N;++n){coeff[n]=int16_t(std::lround(values[n]/sum*32768));total+=coeff[n];}coeff[N/2]+=32768-total;
  }
  bool push(uint8_t inI,uint8_t inQ,float &outI,float &outQ){
    const int32_t a=(int32_t(inI)*2-255)*64,b=(int32_t(inQ)*2-255)*64;
    const auto packed=ListenCore::oscillator(phase);phase+=step;const int32_t co=int16_t(packed),si=int16_t(packed>>16);
    int16_t i=ListenCore::saturate(ListenCore::roundedQ15(a*co-b*si)),q=ListenCore::saturate(ListenCore::roundedQ15(a*si+b*co));
    if(useCic){if(!cic.push(i,q,i,q))return false;compensation.push(i,q);}
    hi[at]=i;hq[at]=q;
    // Symmetric real coefficients share one multiply between paired samples.
    int32_t ai=int32_t(hi[(at-N/2)&(Ring-1)])*coeff[N/2],aq=int32_t(hq[(at-N/2)&(Ring-1)])*coeff[N/2];
    for(unsigned n=0;n<N/2;++n){const unsigned l=(at-n)&(Ring-1),r=(at-(N-1-n))&(Ring-1);ai+=(int32_t(hi[l])+hi[r])*coeff[n];aq+=(int32_t(hq[l])+hq[r])*coeff[n];}
    at=(at+1)&(Ring-1);outI=ListenCore::roundedQ15(ai)/32768.f;outQ=ListenCore::roundedQ15(aq)/32768.f;return true;
  }
};

class Engine {
  ListenCore::Channelizer narrow;
  WideChannel wide;
  ComplexFir channel;
  ListenCore::Halfband<15,16> audioEarly[2];
  ListenCore::Halfband<47,64> audioFinal;
  float delay[480]{};unsigned delayAt=0;
  Mode mode=Mode::AM;uint32_t rate=0;
  float power=0,agcPower=0,gain=1,previousI=0,previousQ=0,hpPrevious=0,hp=0,deemphasis=0;
  unsigned warmup=0;float fade=0;bool havePrevious=false;
  static float frequency(float i,float q,float pi,float pq){return std::atan2(pi*q-pq*i,pi*i+pq*q);}
public:
  bool reset(uint32_t inputRate,int32_t offsetHz,Mode selected){
    rate=0;mode=selected;
    const int64_t offset=offsetHz,half=inputRate/2;
    if(!ListenCore::validRate(inputRate)||offset-int64_t(rfHalfWidth(mode))<=-half||offset+int64_t(rfHalfWidth(mode))>=half)return false;
    if(mode!=Mode::AM&&mode!=Mode::FM&&mode!=Mode::WFM&&mode!=Mode::LSB&&mode!=Mode::USB)return false;
    if(mode==Mode::WFM)wide.reset(inputRate,offsetHz);
    else{
      if(!narrow.reset(inputRate,offsetHz))return false;
      if(mode==Mode::LSB)channel.reset(-3000,-100);else if(mode==Mode::USB)channel.reset(100,3000);else channel.reset(-rfHalfWidth(mode),rfHalfWidth(mode));
    }
    rate=inputRate;power=agcPower=0;gain=1;previousI=previousQ=hpPrevious=hp=deemphasis=0;havePrevious=false;
    warmup=640;fade=0;delayAt=0;std::fill(delay,delay+480,0);
    for(auto &f:audioEarly)f.reset();audioFinal.reset();return true;
  }
  float signalDb()const{return 10.f*std::log10(std::max(power,1e-12f));}
  bool push(uint8_t inI,uint8_t inQ,float &audio){
    if(!rate)return false;float i,q;
    if(mode==Mode::WFM){if(!wide.push(inI,inQ,i,q))return false;}
    else{int16_t a,b;if(!narrow.push(inI,inQ,a,b))return false;i=a/32768.f;q=b/32768.f;channel.push(i,q);}
    const float p=i*i+q*q;power+=(mode==Mode::WFM?.0001953f:.0015613f)*(p-power);
    float value=0;
    if(mode==Mode::FM||mode==Mode::WFM){
      const float fs=mode==Mode::WFM?256000.f:32000.f,dev=mode==Mode::WFM?75000.f:2500.f;
      if(havePrevious){
        const float phase=mode==Mode::WFM?fastAtan2(previousI*q-previousQ*i,previousI*i+previousQ*q):frequency(i,q,previousI,previousQ);
        value=phase*fs/(2*Pi*dev)*.35f;
      }
      previousI=i;previousQ=q;havePrevious=true;
      if(mode==Mode::WFM){
        int16_t a=ListenCore::saturate(roundBounded(std::clamp(value,-.98f,.98f)*32767)),b=0;
        if(!audioEarly[0].push(a,b,ListenCore::EarlyCoefficients,a,b))return false;
        if(!audioEarly[1].push(a,b,ListenCore::EarlyCoefficients,a,b))return false;
        if(!audioFinal.push(a,b,ListenCore::FinalCoefficients,a,b))return false;
        value=a/32768.f;
        // US broadcast75us mono deemphasis. Pilot/stereo/RDS are not decoded.
        deemphasis+=.3407594f*(value-deemphasis);value=deemphasis;
      }
    }else{
      constexpr float attack=.0103626f,release=.00007812195f;
      agcPower+=(p>agcPower?attack:release)*(p-agcPower);
      const float wanted=std::clamp(.2f/std::sqrt(std::max(agcPower*(mode==Mode::AM?1.f:.5f),1e-12f)),.05f,200.f);
      gain=wanted<gain?wanted:gain+release*(wanted-gain);
      const float delayed=delay[delayAt];delay[delayAt]=mode==Mode::AM?std::sqrt(p):i;if(++delayAt==480)delayAt=0;value=delayed*gain;
    }
    const float alpha=mode==Mode::WFM?.9941268f:mode==Mode::FM?.9709784f:.9863491f;
    hp=alpha*(hp+value-hpPrevious);hpPrevious=value;
    if(warmup){--warmup;fade=0;}else fade=std::min(1.f,fade+1.f/320);
    audio=std::isfinite(hp)?std::clamp(hp*fade,-.95f,.95f):0;return true;
  }
};
}
