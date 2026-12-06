// SPDX-License-Identifier: GPL-3.0-or-later
#include "decode_adsb_core.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

// Independent implementation. Protocol and public reference vectors checked
// against Junzi Sun's1090MHz Riddle and antirez/dump1090; no source copied:
// https://mode-s.org/1090mhz/content/ads-b/2-identification.html
// https://mode-s.org/1090mhz/content/ads-b/3-airborne-position.html
// https://mode-s.org/1090mhz/content/ads-b/5-airborne-velocity.html
// https://github.com/antirez/dump1090
namespace DecodeAdsbCore {
uint32_t crc24(const uint8_t *bytes,size_t count){
  if(!bytes&&count)return UINT32_MAX;
  uint32_t crc=0;
  for(size_t n=0;n<count;++n){crc^=uint32_t(bytes[n])<<16;
    for(unsigned bit=0;bit<8;++bit)crc=((crc<<1)^((crc&0x800000)?0xfff409:0))&0xffffff;
  }
  return crc;
}
namespace {
constexpr float SamplesPerUs=2.048f,Half=SamplesPerUs*.5f;
constexpr unsigned TimingCount=161;
static uint16_t get16(const uint8_t *p){return uint16_t(p[0])|(uint16_t(p[1])<<8);}
static uint32_t get32(const uint8_t *p){return uint32_t(get16(p))|(uint32_t(get16(p+2))<<16);}
static uint32_t bits(const uint8_t *bytes,unsigned first,unsigned count){
  uint32_t value=0;for(unsigned n=0;n<count;++n){const unsigned at=first+n;value=(value<<1)|((bytes[at>>3]>>(7-(at&7)))&1);}return value;
}
static void append(char *text,size_t capacity,const char *suffix){
  const size_t used=std::strlen(text);if(used<capacity)std::snprintf(text+used,capacity-used,"%s",suffix);
}
static bool interpret(const uint8_t *bytes,Result &out){
  const unsigned df=bytes[0]>>3;if((df!=17&&df!=18)||crc24(bytes,MessageBytes))return false;
  static constexpr char hexDigits[]="0123456789ABCDEF";
  for(unsigned n=0;n<MessageBytes;++n){out.hex[n*2]=hexDigits[bytes[n]>>4];out.hex[n*2+1]=hexDigits[bytes[n]&15];}out.hex[28]=0;
  std::memcpy(out.address,out.hex+2,6);out.address[6]=0;
  out.df=uint8_t(df);out.typeCode=bytes[4]>>3;out.crcValid=true;out.controlField=bytes[0]&7;
  if(df==17){out.hasIcao=true;std::memcpy(out.icao,out.address,sizeof(out.icao));}
  std::snprintf(out.text,sizeof(out.text),"%s %s",out.hasIcao?"ICAO":"Address",out.address);
  char extra[96]{};const unsigned tc=out.typeCode;
  if(tc>=1&&tc<=4){
    static constexpr char chars[]="#ABCDEFGHIJKLMNOPQRSTUVWXYZ##### ###############0123456789######";
    for(unsigned n=0;n<8;++n){char c=chars[bits(bytes,40+n*6,6)];out.callsign[n]=c=='#'?'?':c;}
    out.callsign[8]=0;
    size_t first=0;while(out.callsign[first]==' ')++first;
    if(first)std::memmove(out.callsign,out.callsign+first,9-first);
    size_t length=std::strlen(out.callsign);while(length&&out.callsign[length-1]==' ')out.callsign[--length]=0;
    out.hasCallsign=length!=0;out.category=uint8_t(bits(bytes,37,3));
    std::snprintf(extra,sizeof(extra)," / %s",out.hasCallsign?out.callsign:"Identification");
  }else if((tc>=9&&tc<=18)||(tc>=20&&tc<=22)){
    const uint32_t altitude=bits(bytes,40,12);out.altitudeSource=tc<=18?Barometric:Gnss;
    if(tc<=18&&(altitude&16)){
      out.hasAltitude=true;out.altitudeFeet=int32_t(((altitude&0xfe0)>>1)|(altitude&15))*25-1000;
      std::snprintf(extra,sizeof(extra)," / %ld ft",long(out.altitudeFeet));
    }else std::snprintf(extra,sizeof(extra)," / %s position",tc<=18?"barometric":"GNSS");
    out.hasCpr=true;out.cprOdd=bits(bytes,53,1)!=0;out.cprLatitude=bits(bytes,54,17);out.cprLongitude=bits(bytes,71,17);
  }else if(tc==19){
    out.subtype=uint8_t(bits(bytes,37,3));
    if(out.subtype==1||out.subtype==2){
      const int ewRaw=int(bits(bytes,46,10)),nsRaw=int(bits(bytes,57,10)),factor=out.subtype==2?4:1;
      if(ewRaw&&nsRaw){
        const float ew=float((ewRaw-1)*factor*(bits(bytes,45,1)?-1:1)),ns=float((nsRaw-1)*factor*(bits(bytes,56,1)?-1:1));
        out.hasVelocity=true;out.groundSpeedKnots=uint32_t(std::lround(std::sqrt(ew*ew+ns*ns)));
        out.trackDegrees=std::atan2(ew,ns)*(180.0f/3.14159265358979323846f);if(out.trackDegrees<0)out.trackDegrees+=360;
        std::snprintf(extra,sizeof(extra)," / %lu kt / %ld deg",static_cast<unsigned long>(out.groundSpeedKnots),std::lround(out.trackDegrees));
      }
    }
    const unsigned vertical=bits(bytes,69,9);if(vertical){out.hasVerticalRate=true;out.verticalRateFeetPerMinute=int32_t(vertical-1)*64*(bits(bytes,68,1)?-1:1);}
    if(!extra[0])std::snprintf(extra,sizeof(extra)," / Velocity");
  }else std::snprintf(extra,sizeof(extra)," / DF%u / TC%u",df,tc);
  append(out.text,sizeof(out.text),extra);return true;
}
struct Powers {
  uint16_t values[SamplesPerFrame];
  uint32_t sums[SamplesPerFrame+1];
  explicit Powers(const uint8_t *p){sums[0]=0;for(unsigned n=0;n<SamplesPerFrame;++n){values[n]=get16(p+n*2);sums[n+1]=sums[n]+values[n];}}
  float integrate(float start,float length) const{
    const float end=start+length;
    if(start<0||length<0||end>SamplesPerFrame)return std::numeric_limits<float>::quiet_NaN();
    const unsigned first=unsigned(start),last=unsigned(end);
    if(first==last)return first<SamplesPerFrame?length*values[first]:0;
    // Integer prefix sums avoid cancellation between large float prefixes
    // when comparing a weak first/second pulse near the end of the record.
    float sum=(1-(start-first))*values[first]+float(sums[last]-sums[first+1]);
    if(last<SamplesPerFrame)sum+=(end-last)*values[last];return sum;
  }
};
struct Timing {float start,score;};
static float overlap(float a,float b,float c,float d){return std::max(0.0f,std::min(b,d)-std::max(a,c));}
static bool ppmSequence(const Powers &power,float start,uint8_t *bytes){
  constexpr float pulses[]={0,1,3.5f,4.5f};
  float sx=0,sy=0,sxx=0,sxy=0;unsigned count=0;
  for(unsigned n=unsigned(start);n<unsigned(start+8*SamplesPerUs);++n){
    if(n>=SamplesPerFrame)return false;float x=0;
    for(float time:pulses)x+=overlap(float(n),float(n+1),start+time*SamplesPerUs,start+time*SamplesPerUs+Half);
    sx+=x;sy+=power.values[n];sxx+=x*x;sxy+=x*power.values[n];++count;
  }
  const float denominator=count*sxx-sx*sx;if(denominator<=0)return false;
  const float amplitude=(count*sxy-sx*sy)/denominator,baseline=(sy-amplitude*sx)/count;
  // Envelope units are unsigned-IQ8 magnitude squared. A weak, high-SNR
  // burst can have only a few units of pulse power; CRC/SNR validate it.
  if(amplitude<2)return false;
  const float inverse=1/amplitude;float previous[2]={0,0};uint8_t path[112*2]{};
  for(unsigned bit=0;bit<112;++bit){
    const float begin=start+(8+bit)*SamplesPerUs,end=begin+SamplesPerUs;
    float current[2]={std::numeric_limits<float>::infinity(),std::numeric_limits<float>::infinity()};
    for(unsigned value=0;value<2;++value)for(unsigned old=0;old<2;++old){
      float cost=previous[old];const float pulse=begin+(value?0:Half),oldPulse=begin-SamplesPerUs+(old?0:Half);
      // A sample bin can straddle adjacent symbols. Two path states preserve
      // that dependency instead of failing at a half-sample timing offset.
      for(unsigned n=unsigned(begin);n<unsigned(end);++n){
        if(n>=SamplesPerFrame)return false;
        const float fraction=overlap(float(n),float(n+1),pulse,pulse+Half)+(bit?overlap(float(n),float(n+1),oldPulse,oldPulse+Half):0);
        const float residual=(power.values[n]-baseline)*inverse-fraction;cost+=residual*residual;
      }
      if(cost<current[value]){current[value]=cost;path[bit*2+value]=uint8_t(old);}
    }
    previous[0]=current[0];previous[1]=current[1];
  }
  std::memset(bytes,0,MessageBytes);unsigned value=previous[1]<previous[0]?1:0;
  for(int bit=111;bit>=0;--bit){if(value)bytes[unsigned(bit)>>3]|=uint8_t(1<<(7-(bit&7)));value=path[bit*2+value];}
  return true;
}
static int hexValue(char c){return c>='0'&&c<='9'?c-'0':c>='A'&&c<='F'?c-'A'+10:c>='a'&&c<='f'?c-'a'+10:-1;}
}
bool decodeHex(const char *hex,Result &out){
  out=Result{};if(!hex)return false;uint8_t bytes[MessageBytes];
  for(unsigned n=0;n<MessageBytes;++n){if(!hex[n*2]||!hex[n*2+1])return false;const int a=hexValue(hex[n*2]),b=hexValue(hex[n*2+1]);if(a<0||b<0)return false;bytes[n]=uint8_t(a*16+b);}
  return hex[MessageBytes*2]==0&&interpret(bytes,out);
}
bool decodeFrame(const uint8_t *frame,size_t length,Result &out){
  out=Result{};
  if(!frame||length!=FrameBytes||get32(frame)!=Magic||get16(frame+4)!=1||get16(frame+6)!=HeaderBytes||
     get32(frame+16)!=InputRate||get32(frame+20)!=SamplesPerFrame||get32(frame+32)!=FrequencyHz)return false;
  const Powers power(frame+HeaderBytes);Timing timing[TimingCount];unsigned count=0;
  constexpr float pulses[]={0,1,3.5f,4.5f};
  for(unsigned phase=0;phase<TimingCount;++phase){
    const float start=2+phase*(1.0f/32);float high=0,minimum=std::numeric_limits<float>::infinity();
    for(float time:pulses){const float p=power.integrate(start+time*SamplesPerUs,Half);high+=p;minimum=std::min(minimum,p);}
    const float low=power.integrate(start+.5f*SamplesPerUs,Half)+power.integrate(start+1.5f*SamplesPerUs,2*SamplesPerUs)+
                    power.integrate(start+4*SamplesPerUs,Half)+power.integrate(start+5*SamplesPerUs,3*SamplesPerUs);
    if(high*3<=low*1.6f||minimum*6<=low*.8f||high<Half*8)continue;
    timing[count++]={start,high*3-low};
  }
  std::sort(timing,timing+count,[](const Timing &a,const Timing &b){return a.score>b.score;});
  for(unsigned n=0;n<count;++n){
    uint8_t bytes[MessageBytes]{};float confidence=0;
    for(unsigned bit=0;bit<112;++bit){
      const float start=timing[n].start+(8+bit)*SamplesPerUs,a=power.integrate(start,Half),b=power.integrate(start+Half,Half);
      if(a>b)bytes[bit>>3]|=uint8_t(1<<(7-(bit&7)));confidence+=std::fabs(a-b)/(a+b+1);
    }
    if(!interpret(bytes,out)){
      if(!ppmSequence(power,timing[n].start,bytes)||!interpret(bytes,out))continue;
    }
    out.generation=get32(frame+8);out.sequence=get32(frame+12);out.firstSample=get32(frame+24);out.revision=get32(frame+36);
    out.confidence=confidence/112;return true;
  }
  return false;
}
}
