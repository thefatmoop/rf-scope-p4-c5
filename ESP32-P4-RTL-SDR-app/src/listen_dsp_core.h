// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#ifdef ESP_PLATFORM
#include <esp_attr.h>
#define LISTEN_TABLE DRAM_ATTR
#define LISTEN_INLINE __attribute__((always_inline))
#else
#define LISTEN_TABLE
#define LISTEN_INLINE
#endif

// Portable fixed-point DDC. No allocation, RTOS, FFT windows, or block-local
// oscillator/filter resets. U8 input gets 6 dB mixing headroom; output is signed
// Q15 I+jQ. The browser owns the final USB/LSB/NFM demodulation and audio gain.
namespace ListenCore {
constexpr uint32_t OutputRate=32000;
LISTEN_TABLE constexpr int16_t EarlyCoefficients[15]={-14,0,358,0,-1958,0,9806,16384,9806,0,-1958,0,358,0,-14};
LISTEN_TABLE constexpr int16_t FinalCoefficients[47]={-3,0,13,0,-35,0,77,0,-148,0,261,0,-433,0,693,0,-1096,0,1787,0,-3290,0,10366,16384,10366,0,-3290,0,1787,0,-1096,0,693,0,-433,0,261,0,-148,0,77,0,-35,0,13,0,-3};
// Windowed-sinc halfbands, Kaiser beta6.5/7.0, quantized to Q15. Alternate
// coefficients are exactly zero and the symmetric correction keeps sum32768.
// validate_listen_dsp.py checks passband/alias rejection after quantization.
constexpr int16_t QuarterSine[257]={
  0, 201, 402, 603, 804, 1005, 1206, 1407, 1608, 1809, 2009, 2210, 2410, 2611, 2811, 3012,
  3212, 3412, 3612, 3811, 4011, 4210, 4410, 4609, 4808, 5007, 5205, 5404, 5602, 5800, 5998, 6195,
  6393, 6590, 6786, 6983, 7179, 7375, 7571, 7767, 7962, 8157, 8351, 8545, 8739, 8933, 9126, 9319,
  9512, 9704, 9896, 10087, 10278, 10469, 10659, 10849, 11039, 11228, 11417, 11605, 11793, 11980, 12167, 12353,
  12539, 12725, 12910, 13094, 13279, 13462, 13645, 13828, 14010, 14191, 14372, 14553, 14732, 14912, 15090, 15269,
  15446, 15623, 15800, 15976, 16151, 16325, 16499, 16673, 16846, 17018, 17189, 17360, 17530, 17700, 17869, 18037,
  18204, 18371, 18537, 18703, 18868, 19032, 19195, 19357, 19519, 19680, 19841, 20000, 20159, 20317, 20475, 20631,
  20787, 20942, 21096, 21250, 21403, 21554, 21705, 21856, 22005, 22154, 22301, 22448, 22594, 22739, 22884, 23027,
  23170, 23311, 23452, 23592, 23731, 23870, 24007, 24143, 24279, 24413, 24547, 24680, 24811, 24942, 25072, 25201,
  25329, 25456, 25582, 25708, 25832, 25955, 26077, 26198, 26319, 26438, 26556, 26674, 26790, 26905, 27019, 27133,
  27245, 27356, 27466, 27575, 27683, 27790, 27896, 28001, 28105, 28208, 28310, 28411, 28510, 28609, 28706, 28803,
  28898, 28992, 29085, 29177, 29268, 29358, 29447, 29534, 29621, 29706, 29791, 29874, 29956, 30037, 30117, 30195,
  30273, 30349, 30424, 30498, 30571, 30643, 30714, 30783, 30852, 30919, 30985, 31050, 31113, 31176, 31237, 31297,
  31356, 31414, 31470, 31526, 31580, 31633, 31685, 31736, 31785, 31833, 31880, 31926, 31971, 32014, 32057, 32098,
  32137, 32176, 32213, 32250, 32285, 32318, 32351, 32382, 32412, 32441, 32469, 32495, 32521, 32545, 32567, 32589,
  32609, 32628, 32646, 32663, 32678, 32692, 32705, 32717, 32728, 32737, 32745, 32752, 32757, 32761, 32765, 32766,
  32767,
};
LISTEN_INLINE constexpr int32_t roundedQ15(int32_t value){
  return value>=0?(value+16384)/32768:-((-value+16384)/32768);
}
LISTEN_INLINE constexpr int16_t saturate(int32_t value){
  return int16_t(value>32767?32767:value<-32768?-32768:value);
}
LISTEN_INLINE constexpr int16_t sine(uint32_t phase){
  uint32_t offset=phase&0x3fffffffU;
  if(phase&0x40000000U)offset=0x40000000U-offset;
  const unsigned index=offset>>22;
  int32_t value=QuarterSine[index];
  const uint32_t fraction=(offset>>6)&65535U;
  if(index<256&&fraction){
    const int32_t difference=int32_t(QuarterSine[index+1])-value;
    value+=(difference*int32_t(fraction)+32768)/65536;
  }
  return int16_t(phase&0x80000000U?-value:value);
}
constexpr bool validRate(uint32_t rate){return rate==256000||rate==1024000||rate==2048000;}
constexpr uint32_t phaseStep(uint32_t inputRate,int32_t selectedOffsetHz){
  if(!inputRate)return 0;
  const int64_t scaled=-int64_t(selectedOffsetHz)*INT64_C(4294967296);
  return uint32_t((scaled+(scaled>=0?int64_t(inputRate/2):-int64_t(inputRate/2)))/inputRate);
}
constexpr uint32_t packedOscillatorPoint(unsigned index){
  const uint32_t phase=uint32_t(index&4095U)<<20;
  return uint32_t(uint16_t(sine(phase+0x40000000U)))|(uint32_t(uint16_t(sine(phase)))<<16);
}
#ifdef ESP_PLATFORM
// Initialized once before the worker can be enabled. One packed32-bit SRAM
// lookup replaces two quadrant/interpolation calculations per input sample.
extern uint32_t OscillatorTable[4096];
LISTEN_INLINE inline uint32_t oscillator(uint32_t phase){return OscillatorTable[phase>>20];}
#else
// Exact production lookup quantization for portable constexpr tests, without
// allocating a separate4096-entry host table or changing DDS frequency steps.
constexpr uint32_t oscillator(uint32_t phase){return packedOscillatorPoint(phase>>20);}
#endif

struct InputTimeline {
  uint64_t next=0;
  constexpr void reset(){next=0;}
  constexpr uint64_t reserve(uint32_t samples){const uint64_t first=next;next+=samples;return first;}
};
constexpr uint32_t outputPosition(uint64_t inputPosition,uint32_t rate){
  return validRate(rate)?uint32_t(inputPosition/(rate/OutputRate)):0;
}
constexpr uint32_t gapFlags(uint32_t existing,bool gap,bool hardUnknown){
  return existing|((gap||hardUnknown)?1U:0U)|(hardUnknown?2U:0U);
}

template<unsigned Taps,unsigned Ring>
struct Halfband {
  static_assert((Ring&(Ring-1))==0&&Ring>=Taps,"Delay ring must cover all taps");
  int16_t real[Ring]{},imag[Ring]{};
  unsigned position=0;
  bool odd=false;
  constexpr void reset(){
    for(unsigned i=0;i<Ring;++i)real[i]=imag[i]=0;
    position=0;odd=false;
  }
  LISTEN_INLINE constexpr bool push(int16_t inI,int16_t inQ,const int16_t (&coefficients)[Taps],int16_t &outI,int16_t &outQ){
    const unsigned current=position;
    real[current]=inI;imag[current]=inQ;position=(position+1)&(Ring-1);
    odd=!odd;if(odd)return false;
    // Only even taps and the center survive. Symmetric samples share one
    // multiply; the center is exactly1/2. Quantized abs coefficient sums are
    // <=53176, so every int32 accumulator remains below2^31 even at full scale.
    constexpr unsigned center=Taps/2;
    int32_t sumI=int32_t(real[(current-center)&(Ring-1)])*16384;
    int32_t sumQ=int32_t(imag[(current-center)&(Ring-1)])*16384;
    for(unsigned tap=0;tap<center;tap+=2){
      const unsigned a=(current-tap)&(Ring-1),b=(current-(Taps-1-tap))&(Ring-1);
      sumI+=(int32_t(real[a])+real[b])*coefficients[tap];
      sumQ+=(int32_t(imag[a])+imag[b])*coefficients[tap];
    }
    outI=saturate(roundedQ15(sumI));outQ=saturate(roundedQ15(sumQ));return true;
  }
};
// Fourth-order CIC. Unsigned arithmetic deliberately implements modulo2^32:
// integrators may wrap indefinitely, while four combs cancel that wrap. The
// recovered result is bounded by full-scale*R^4 (<2^28 atR8), so signed recovery
// and gain correction are exact. No signed-overflow assumptions are needed.
struct Cic4 {
  uint32_t integratorI[4]{},integratorQ[4]{},combI[4]{},combQ[4]{};
  unsigned factor=1,shift=0,count=0;
  constexpr void reset(unsigned decimation){
    for(unsigned i=0;i<4;++i)integratorI[i]=integratorQ[i]=combI[i]=combQ[i]=0;
    factor=decimation;shift=decimation==8?12:decimation==4?8:0;count=0;
  }
  static constexpr int32_t signedValue(uint32_t value){return value<=INT32_MAX?int32_t(value):-1-int32_t(~value);}
  static constexpr int16_t normalized(uint32_t value,unsigned shift){
    const int32_t signedSum=signedValue(value),half=int32_t(1U<<(shift-1));
    return saturate(signedSum>=0?(signedSum+half)/int32_t(1U<<shift):-((-signedSum+half)/int32_t(1U<<shift)));
  }
  LISTEN_INLINE constexpr bool push(int16_t i,int16_t q,int16_t &outI,int16_t &outQ){
    if(factor==1){outI=i;outQ=q;return true;}
    integratorI[0]+=uint32_t(int32_t(i));integratorI[1]+=integratorI[0];integratorI[2]+=integratorI[1];integratorI[3]+=integratorI[2];
    integratorQ[0]+=uint32_t(int32_t(q));integratorQ[1]+=integratorQ[0];integratorQ[2]+=integratorQ[1];integratorQ[3]+=integratorQ[2];
    if(++count<factor)return false;count=0;
    uint32_t a=integratorI[3],b=integratorQ[3];
    for(unsigned n=0;n<4;++n){const uint32_t previousI=combI[n],previousQ=combQ[n];combI[n]=a;combQ[n]=b;a-=previousI;b-=previousQ;}
    outI=normalized(a,shift);outQ=normalized(b,shift);return true;
  }
};
struct CicCompensation {
  int16_t previousI=0,previousQ=0,olderI=0,olderQ=0;
  int32_t coefficient=0;
  constexpr void reset(unsigned factor){previousI=previousQ=olderI=olderQ=0;coefficient=factor==8?5376:factor==4?5120:0;}
  LISTEN_INLINE constexpr void push(int16_t &i,int16_t &q){
    // [-a,1+2a,-a], a=(1-1/R^2)/6. Only one multiply per component at256k.
    const int16_t nextI=saturate(int32_t(previousI)+roundedQ15((2*int32_t(previousI)-i-olderI)*coefficient));
    const int16_t nextQ=saturate(int32_t(previousQ)+roundedQ15((2*int32_t(previousQ)-q-olderQ)*coefficient));
    olderI=previousI;olderQ=previousQ;previousI=i;previousQ=q;i=nextI;q=nextQ;
  }
};
class Channelizer {
  Halfband<15,16> early[2]{};
  Halfband<47,64> final{};
  Cic4 cic{};
  CicCompensation compensation{};
  uint32_t inputRate=0,phase=0,step=0;
  bool useCic=false;
public:
  constexpr bool reset(uint32_t rate,int32_t selectedOffsetHz){
    inputRate=0;phase=0;step=0;useCic=false;
    for(auto &stage:early)stage.reset();final.reset();
    if(!validRate(rate)||int64_t(selectedOffsetHz)<=-int64_t(rate/2)||int64_t(selectedOffsetHz)>=int64_t(rate/2))return false;
    inputRate=rate;step=phaseStep(rate,selectedOffsetHz);
    const unsigned factor=rate/256000;useCic=factor>1;cic.reset(factor);compensation.reset(factor);
    return true;
  }
  LISTEN_INLINE constexpr bool push(uint8_t inI,uint8_t inQ,int16_t &outI,int16_t &outQ){
    if(!inputRate)return false;
    const int32_t a=(int32_t(inI)*2-255)*64,b=(int32_t(inQ)*2-255)*64;
    const uint32_t packed=oscillator(phase);phase+=step;
    const int32_t co=int16_t(packed),si=int16_t(packed>>16);
    int16_t i=saturate(roundedQ15(a*co-b*si)),q=saturate(roundedQ15(a*si+b*co));
    if(useCic){if(!cic.push(i,q,i,q))return false;compensation.push(i,q);}
    if(!early[0].push(i,q,EarlyCoefficients,i,q))return false;
    if(!early[1].push(i,q,EarlyCoefficients,i,q))return false;
    return final.push(i,q,FinalCoefficients,outI,outQ);
  }
  constexpr uint32_t oscillatorPhase()const{return phase;}
  constexpr uint32_t decimation()const{return inputRate?inputRate/OutputRate:0;}
};
}
#undef LISTEN_TABLE
#undef LISTEN_INLINE

