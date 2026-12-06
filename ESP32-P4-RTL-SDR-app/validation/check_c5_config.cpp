#include "../src/receiver_config.h"
#include <limits>
static_assert(sizeof(RxConfig::center)==8);
static_assert(Sources::validCenter(3,5800000000ULL));
static_assert(Sources::validCenter(3,2130000000ULL)&&Sources::validCenter(3,2730000000ULL));
static_assert(Sources::validCenter(3,4790000000ULL)&&Sources::validCenter(3,5990000000ULL));
static_assert(!Sources::validCenter(3,2730000001ULL)&&!Sources::validCenter(3,4789999999ULL));
static_assert(!Sources::validCenter(3,5990000001ULL)&&!Sources::validCenter(3,2129999999ULL));
static_assert(!Sources::validCenter(3,4294967295ULL));
static_assert(Sources::tune(3,5800123000LL)==5800100000ULL);
static_assert(Sources::tune(3,5800600000LL)==5800600000ULL);
static_assert(Sources::tune(3,3000000000LL)==2730000000ULL);
static_assert(Sources::tune(3,4000000000LL)==4790000000ULL);
static_assert(Sources::tune(3,-1)==2130000000ULL);
static_assert(!Sources::validCenter(2,5800000000ULL)&&!Sources::validCenter(1,5800000000ULL));
static_assert(Sources::tune(2,929600123)==929600000ULL);
static_assert(Sources::tune(0,929600123)==929600123ULL);
static_assert(Sources::maxGain(3)==100&&Sources::maxGain(2)==13&&Sources::maxGain(1)==82);
constexpr bool plotBounds(){
 for(int fft:{256,512,1024,2048})for(uint32_t span:{1000000u,5000000u,10000000u,20000000u,40000000u}){
  RxConfig c;c.source=3;c.fftSize=fft;c.span=span;
  if(!Sources::validSpan(3,span)||Sources::rate(c)<span)return false;
  for(int x=0;x<1024;x++)if(Sources::bin(x,c)<0||Sources::end(x,c)>fft||Sources::end(x,c)<=Sources::bin(x,c))return false;
 }return true;
}
static_assert(plotBounds());
static_assert(Sources::validSpan(3,1000000)&&!Sources::validSpan(3,60000000));
// RFS1 v2 low/high words reconstruct a 5.8 GHz center exactly.
constexpr uint64_t hz=5800000000ULL;
static_assert(uint64_t(uint32_t(hz))+(uint64_t(uint32_t(hz>>32))<<32)==hz);

static_assert(Sources::spanInBand(3,1000000,2350000000ULL));
static_assert(Sources::spanInBand(3,1000000,5800000000ULL));
constexpr bool narrowTransition(){RxConfig c;c.source=3;c.center=2350000000ULL;c.span=1000000;c.fftSize=2048;if(Sources::rate(c)!=2000000)return false;c.center=5800000000ULL;Sources::normalizeBand(c);return c.span==1000000&&Sources::rate(c)==2000000;}
static_assert(narrowTransition());
