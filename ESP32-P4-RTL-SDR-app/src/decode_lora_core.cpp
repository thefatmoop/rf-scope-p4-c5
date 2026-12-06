/* Portable C++ adaptation of the tested browser LoRa PHY and Alex Beal's
 * lora_decode.py, revision0e71835dbc08315523dc209915beeb303d717194:
 * https://github.com/beala/lr2021-re
 *
 * MIT License
 * Copyright (c) 2026 Alex Beal
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#include "decode_lora_core.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace DecodeLoRa {
namespace {
constexpr float Pi=3.14159265358979323846f,Tau=2*Pi;
constexpr unsigned MaxFFT=512,MaxChips=62500,MaxFour=250000,MaxMetrics=82*MaxFFT,MaxRaw=512;
int mod(int v,int n){v%=n;return v<0?v+n:v;}
float modulo(float v,float n){v=std::fmod(v,n);return v<0?v+n:v;}
uint8_t bit(uint16_t v,unsigned n){return(v>>n)&1;}
void deinterleave(const uint16_t *block,unsigned sf,unsigned length,uint16_t *out){
  std::fill(out,out+sf,0);for(unsigned i=0;i<length;i++)for(unsigned j=0;j<sf;j++)out[mod(int(i)-int(j)-1,sf)]|=bit(block[i],sf-1-j)<<(length-1-i);
}
bool valid(const Config &c){return(c.bandwidth==7812.5f||c.bandwidth==15625.f)&&c.sf>=7&&c.sf<=9;}
bool syncWord(unsigned a,unsigned b){return(a==8&&b==16)||(a==24&&b==32)||(a==16&&b==32)||(a==48&&b==64)||(a==32&&b==64)||(a==96&&b==128);}
}
uint16_t crc16(const uint8_t *data,size_t count){uint16_t crc=0;for(size_t n=0;n<count;n++){uint8_t b=data[n];for(unsigned j=0;j<8;j++){crc=uint16_t((crc<<1)^((((crc&0x8000)>>8)^(b&0x80))?0x1021:0));b<<=1;}}return crc;}
uint8_t headerChecksum(const uint8_t *h){auto b=[&](unsigned n,unsigned k){return(h[n]>>k)&1;};const unsigned c4=b(0,3)^b(0,2)^b(0,1)^b(0,0),c3=b(0,3)^b(1,3)^b(1,2)^b(1,1)^b(2,0),c2=b(0,2)^b(1,3)^b(1,0)^b(2,3)^b(2,1),c1=b(0,1)^b(1,2)^b(1,0)^b(2,2)^b(2,1)^b(2,0),c0=b(0,0)^b(1,1)^b(2,3)^b(2,2)^b(2,1)^b(2,0);return(c4<<4)|(c3<<3)|(c2<<2)|(c1<<1)|c0;}
uint8_t hamming(uint16_t word,uint8_t cr){if(cr<1||cr>4)return 0;uint8_t c[8]{};unsigned parity=0;for(unsigned i=0;i<cr+4;i++){c[i]=bit(word,cr+3-i);parity+=c[i];}uint8_t d=c[3]*8+c[2]*4+c[1]*2+c[0];if(cr>=3&&!(cr==4&&parity%2==0)){const unsigned s=(c[0]^c[1]^c[2]^c[4])+((c[1]^c[2]^c[3]^c[5])<<1)+((c[0]^c[1]^c[3]^c[6])<<2);switch(s){case 5:d^=1;break;case 7:d^=2;break;case 3:d^=4;break;case 6:d^=8;break;}}return d;}
bool decodeSymbols(const uint16_t *raw,size_t count,uint8_t sf,Result &out,SymbolInfo *info){
  SymbolInfo s{};out=Result{};out.sf=sf;
  auto done=[&](Outcome outcome){s.outcome=outcome;if(info)*info=s;return outcome==Outcome::Frame;};
  if(!raw||sf<7||sf>9)return done(Outcome::Unsupported);if(count<8)return done(Outcome::Truncated);
  const unsigned N=1u<<sf;uint16_t block[8]{},words[9]{};uint8_t hn[7]{};
  for(unsigned i=0;i<8;i++){const unsigned v=mod(int(raw[i])-1,N)/4;block[i]=v^(v>>1);}deinterleave(block,sf-2,8,words);for(unsigned i=0;i<sf-2;i++)hn[i]=hamming(words[i],4);
  const unsigned length=hn[0]*16+hn[1],cr=hn[2]>>1;out.cr=cr;s.hasCRC=hn[2]&1;s.headerOK=headerChecksum(hn)==((hn[3]&1)<<4)+hn[4];
  if(!s.headerOK||cr<1||cr>4||length<2)return done(Outcome::HeaderRejected);
  const unsigned need=2*length+(s.hasCRC?4:0);uint8_t nibbles[520]{};unsigned filled=0;for(unsigned i=5;i<sf-2;i++)nibbles[filled++]=hn[i];
  s.expectedSymbols=8+((need>filled?(need-filled+sf-1)/sf:0)*(cr+4));unsigned k=8;
  while(filled<need&&k+cr+4<=count){for(unsigned i=0;i<cr+4;i++){const unsigned v=mod(int(raw[k+i])-1,N);block[i]=v^(v>>1);}deinterleave(block,sf,cr+4,words);for(unsigned i=0;i<sf&&filled<sizeof(nibbles);i++)nibbles[filled++]=hamming(words[i],cr);k+=cr+4;}
  if(filled<need)return done(Outcome::Truncated);s.usedSymbols=k;uint8_t whitening=255;out.payloadLength=length;
  for(unsigned j=0;j<length;j++){out.payload[j]=((nibbles[j*2+1]^(whitening>>4))<<4)|(nibbles[j*2]^(whitening&15));whitening=uint8_t(whitening<<1)|(((whitening>>7)^(whitening>>5)^(whitening>>4)^(whitening>>3))&1);}
  if(!s.hasCRC)return done(Outcome::CRCRejected);const unsigned rx0=(nibbles[length*2+1]<<4)|nibbles[length*2],rx1=(nibbles[length*2+3]<<4)|nibbles[length*2+2],calculated=crc16(out.payload,length-2)^out.payload[length-1]^(out.payload[length-2]<<8);
  s.crcOK=calculated==(rx0|(rx1<<8))||calculated==((rx0<<8)|rx1);return done(s.crcOK?Outcome::Frame:Outcome::CRCRejected);
}
bool Engine::begin(void *memory,size_t bytes,ResultCallback callback,void *context){
  ready_=enabled_=false;if(!memory||bytes<WorkBytes)return false;uintptr_t p=reinterpret_cast<uintptr_t>(memory),end=p+bytes;
  auto allocate=[&](size_t size,size_t alignment)->void*{p=(p+alignment-1)&~uintptr_t(alignment-1);if(p>end||size>end-p)return nullptr;void *result=reinterpret_cast<void*>(p);p+=size;return result;};
  ringI_=static_cast<float*>(allocate(MaxSamples*sizeof(float),alignof(float)));ringQ_=static_cast<float*>(allocate(MaxSamples*sizeof(float),alignof(float)));fourI_=static_cast<float*>(allocate(MaxFour*sizeof(float),alignof(float)));fourQ_=static_cast<float*>(allocate(MaxFour*sizeof(float),alignof(float)));power_=static_cast<float*>(allocate(MaxChips*sizeof(float),alignof(float)));metrics_=static_cast<Metric*>(allocate(MaxMetrics*2*sizeof(Metric),alignof(Metric)));
  fftR_=static_cast<float*>(allocate(MaxFFT*sizeof(float),alignof(float)));fftI_=static_cast<float*>(allocate(MaxFFT*sizeof(float),alignof(float)));refR_=static_cast<float*>(allocate(MaxFFT*sizeof(float),alignof(float)));refI_=static_cast<float*>(allocate(MaxFFT*sizeof(float),alignof(float)));twR_=static_cast<float*>(allocate(MaxFFT/2*sizeof(float),alignof(float)));twI_=static_cast<float*>(allocate(MaxFFT/2*sizeof(float),alignof(float)));weights_=static_cast<float*>(allocate(125*16*sizeof(float),alignof(float)));detI_=static_cast<float*>(allocate(MaxFFT*sizeof(float),alignof(float)));detQ_=static_cast<float*>(allocate(MaxFFT*sizeof(float),alignof(float)));gatedBin_=static_cast<uint16_t*>(allocate(2*MaxFFT*sizeof(uint16_t),alignof(uint16_t)));gatedCount_=static_cast<uint8_t*>(allocate(2*MaxFFT,alignof(uint8_t)));if(!gatedCount_)return false;
  callback_=callback;context_=context;ready_=true;
  for(unsigned phase=0;phase<125;phase++){const float fraction=float(phase)/125;float sum=0;for(int tap=0;tap<16;tap++){const float t=fraction-(tap-7),sinc=std::abs(t)<1e-7f?1.f:std::sin(Pi*t)/(Pi*t),w=sinc*(.5f+.5f*std::cos(Pi*t/8));weights_[phase*16+tap]=w;sum+=w;}for(unsigned tap=0;tap<16;tap++)weights_[phase*16+tap]/=sum;}
  return true;
}
bool Engine::configure(const Config &config){if(!ready_||!valid(config))return false;config_=config;n_=1u<<config.sf;symbolSamples_=n_*32000.f/config.bandwidth;stats_=Stats{};enabled_=true;haveCounter_=haveCarrier_=false;initializeTables();clearPartial();return true;}
void Engine::initializeTables(){for(unsigned n=0;n<n_;n++){const double a=3.14159265358979323846*(double(n)*n/n_-n);refR_[n]=std::cos(a);refI_[n]=std::sin(a);}for(unsigned n=0;n<n_/2;n++){const float a=-Tau*n/n_;twR_[n]=std::cos(a);twI_[n]=std::sin(a);}}
void Engine::clearPartial(){total_=0;nextScan_=uint64_t(std::ceil(symbolSamples_));streak_=0;haveBin_=false;candidate_=syncSeen_=false;attempts_=0;stats_.receiving=false;}
void Engine::reset(){clearPartial();haveCounter_=haveCarrier_=false;++stats_.resets;}
void Engine::stop(){enabled_=false;reset();}
float Engine::source(bool imaginary,int index)const{if(index<0||size_t(index)>=sourceCount_)return 0;if(externalI_)return imaginary?externalQ_[index]:externalI_[index];uint32_t at=sourceOffset_+uint32_t(index);if(at>=MaxSamples)at-=MaxSamples;return imaginary?ringQ_[at]:ringI_[at];}
void Engine::resample(){const unsigned step=config_.bandwidth==15625.f?64:128;fourCount_=std::min<unsigned>(unsigned(sourceCount_)*125u/step,MaxFour);uint32_t position=0;
  // All coordinates are bounded by128000 input samples. Use32-bit rational
  // phases and contiguous16-tap reads, not millions of software64-bit modulos
  // on the P4. Interior weights are pre-normalized; only edges need division.
  for(unsigned n=0;n<fourCount_;n++,position+=step){const int center=position/125;const float *w=weights_+(position%125)*16;float a=0,b=0;
    if(center>=7&&size_t(center+8)<sourceCount_){
      const float *i=nullptr,*q=nullptr;uint32_t at=0;
      if(externalI_){i=externalI_+center-7;q=externalQ_+center-7;}
      else{at=sourceOffset_+uint32_t(center-7);if(at>=MaxSamples)at-=MaxSamples;if(at+16<=MaxSamples){i=ringI_+at;q=ringQ_+at;}}
      if(i){for(unsigned tap=0;tap<16;tap++){a+=i[tap]*w[tap];b+=q[tap]*w[tap];}}
      else for(unsigned tap=0;tap<16;tap++){uint32_t p=at+tap;if(p>=MaxSamples)p-=MaxSamples;a+=ringI_[p]*w[tap];b+=ringQ_[p]*w[tap];}
    }else{float sum=0;for(int tap=0;tap<16;tap++){const int at=center+tap-7;if(at<0||size_t(at)>=sourceCount_)continue;a+=source(false,at)*w[tap];b+=source(true,at)*w[tap];sum+=w[tap];}a/=sum?sum:1;b/=sum?sum:1;}
    fourI_[n]=a;fourQ_[n]=b;if(cooperate_&&(n&4095)==4095)cooperate_();}
  chipCount_=fourCount_/4;
}
void Engine::fft(){const unsigned N=n_;auto *r=fftR_,*im=fftI_;const auto *wr=twR_,*wi=twI_;for(unsigned i=1,j=0;i<N;i++){unsigned b=N>>1;for(;j&b;b>>=1)j^=b;j^=b;if(i<j){std::swap(r[i],r[j]);std::swap(im[i],im[j]);}}for(unsigned length=2;length<=N;length<<=1){const unsigned half=length/2,stride=N/length;for(unsigned start=0;start<N;start+=length)for(unsigned j=0;j<half;j++){const unsigned a=start+j,b=a+half,k=j*stride;const float tr=wr[k]*r[b]-wi[k]*im[b],ti=wr[k]*im[b]+wi[k]*r[b];r[b]=r[a]-tr;im[b]=im[a]-ti;r[a]+=tr;im[a]+=ti;}}}
Engine::Spectrum Engine::peak(){fft();Spectrum out;for(unsigned n=0;n<n_;n++){const float p=fftR_[n]*fftR_[n]+fftI_[n]*fftI_[n];out.total+=p;if(p>out.power){out.power=p;out.peak=n;}}if(cooperate_&&++fftSinceCooperate_>=64){fftSinceCooperate_=0;cooperate_();}return out;}
Engine::Spectrum Engine::spectrum(int start,bool up,float correction,unsigned phase){if(start<0||uint32_t(start+n_-1)*4+phase>=fourCount_)return Spectrum{};float ar=1,ai=0,wr=1,wi=0;if(correction){const float angle=-Tau*correction/n_;ar=std::cos(angle*start);ai=std::sin(angle*start);wr=std::cos(angle);wi=std::sin(angle);}
  for(unsigned n=0;n<n_;n++){const unsigned at=(start+n)*4+phase;const float a=fourI_[at],b=fourQ_[at],c=refR_[n],d=up?refI_[n]:-refI_[n],x=a*c-b*d,y=a*d+b*c;fftR_[n]=x*ar-y*ai;fftI_[n]=x*ai+y*ar;if(correction){const float next=ar*wr-ai*wi;ai=ar*wi+ai*wr;ar=next;}}return peak();}
Engine::Metric Engine::metric(int start,bool up){if(start<0||uint64_t(start+n_)*4>fourCount_)return Metric{};const int index=start-metricBase_;if(index<0||unsigned(index)>=metricCount_){const auto s=spectrum(start,up);return Metric{s.power,s.peak,0};}auto &value=metrics_[index*2+up];if(value.peak==0xffff){const auto s=spectrum(start,up);value.power=s.power;value.peak=s.peak;}return value;}
unsigned Engine::walk(int start,uint16_t tail[2]){unsigned count=0;tail[0]=tail[1]=0;for(unsigned n=0;n<80;n++){const auto a=metric(start+n*n_),b=metric(start+n*n_,true);if(a.peak==0xffff||b.peak==0xffff||b.power>4*a.power)break;tail[0]=tail[1];tail[1]=a.peak;++count;}return count;}
void Engine::finishResult(Result &out){out.sf=config_.sf;out.bandwidth=config_.bandwidth;static constexpr char hex[]="0123456789ABCDEF";size_t pos=0;for(unsigned n=0;n<out.payloadLength;n++){const uint8_t b=out.payload[n];if(n)out.hex[pos++]=' ';out.hex[pos++]=hex[b>>4];out.hex[pos++]=hex[b&15];out.text[n]=b>=32&&b<=126?char(b):'.';}out.hex[pos]=0;out.text[out.payloadLength]=0;}
bool Engine::analyze(Result &out){
  resample();out=Result{};stats_.last=Outcome::NoSync;if(chipCount_<20*n_){stats_.last=Outcome::Truncated;return false;}
  float sum=0,maximum=0;for(unsigned k=0;k<chipCount_+n_/2;k++){if(k<chipCount_)sum+=fourI_[k*4]*fourI_[k*4]+fourQ_[k*4]*fourQ_[k*4];if(k>=n_&&k-n_<chipCount_)sum-=fourI_[(k-n_)*4]*fourI_[(k-n_)*4]+fourQ_[(k-n_)*4]*fourQ_[(k-n_)*4];const int p=int(k)-int(n_/2);if(p>=0&&unsigned(p)<chipCount_){power_[p]=std::max(0.f,sum/n_);maximum=std::max(maximum,power_[p]);}}
  if(maximum<1e-10f){stats_.last=Outcome::NoSignal;return false;}const unsigned percentile=chipCount_/20;std::nth_element(power_,power_+percentile,power_+chipCount_);const float noise=power_[percentile],threshold=(noise+maximum)/2;unsigned start=chipCount_;sum=0;
  for(unsigned k=0;k<chipCount_+n_/2;k++){if(k<chipCount_)sum+=fourI_[k*4]*fourI_[k*4]+fourQ_[k*4]*fourQ_[k*4];if(k>=n_&&k-n_<chipCount_)sum-=fourI_[(k-n_)*4]*fourI_[(k-n_)*4]+fourQ_[(k-n_)*4]*fourQ_[(k-n_)*4];if(k>=n_/2&&sum/n_>threshold){start=k-n_/2;break;}}
  if(start==chipCount_)return false;const unsigned base=start>n_?start-n_:0,limit=std::min(start+n_,chipCount_-8*n_);metricBase_=base;metricCount_=std::min<unsigned>(MaxMetrics,82*n_);for(unsigned i=0;i<metricCount_*2;i++)metrics_[i].peak=0xffff;
  const unsigned grids=limit>base?std::min(limit-base,2*n_):0;for(unsigned n=0;n<grids;n++){gatedBin_[n]=0xffff;gatedCount_[n]=0xff;}
  auto gate=[&](unsigned index){if(index>=grids)return false;if(gatedCount_[index]!=0xff)return gatedBin_[index]!=0xffff;gatedCount_[index]=0;const unsigned g=base+index;uint16_t bins[4];for(unsigned n=0;n<4;n++)bins[n]=metric(g+(n+2)*n_).peak;unsigned chosen=0,best=0;for(unsigned a=0;a<4;a++){unsigned count=0;for(unsigned b=0;b<4;b++)count+=bins[a]==bins[b];if(count>best){best=count;chosen=a;}}if(best<3||bins[chosen]==0xffff)return false;uint16_t tail[2];const unsigned count=walk(g,tail),u=bins[chosen];if(count<6||count>78||!syncWord(mod(int(tail[0])-int(u),n_),mod(int(tail[1])-int(u),n_)))return false;gatedBin_[index]=u;gatedCount_[index]=count;return true;};
  // Probe32 coarse phases, then recover the exact integer-chip boundaries of
  // each gated run. A second half-stride pass is bounded and only needed when
  // the first pass finds no sync. Payload still tries quarter-chip alignment.
  Candidate representatives[8]{};unsigned candidates=0;const unsigned stride=std::max(1u,n_/16);
  auto acquire=[&](unsigned offset){unsigned first=grids,last=grids;auto finish=[&](){if(first==grids||candidates>=8)return;unsigned left=first,right=last;for(unsigned j=1;j<stride&&j<=first;j++){if(!gate(first-j))break;left=first-j;}for(unsigned j=1;j<stride&&last+j<grids;j++){if(!gate(last+j))break;right=last+j;}unsigned middle=(left+right)/2;if(!gate(middle))middle=first+((last-first)/(2*stride))*stride;representatives[candidates++]={base+middle,gatedBin_[middle],gatedCount_[middle]};};for(unsigned index=offset;index<grids;index+=stride){if(gate(index)){if(first==grids)first=index;last=index;}else if(first!=grids){finish();first=last=grids;}}finish();};
  acquire(0);if(!candidates&&stride>1)acquire(stride/2);
  bool bestHeader=false;for(unsigned candidate=0;candidate<candidates;candidate++){const auto c=representatives[candidate];float correction=c.bin<n_/2?float(c.bin):float(int(c.bin)-int(n_)),accRe=0,accIm=0;
    for(unsigned j=1;j+2<c.count;j++)for(unsigned n=0;n<n_;n++){const unsigned a=(c.grid+j*n_+n)*4,b=a+n_*4;accRe+=fourI_[a]*fourI_[b]+fourQ_[a]*fourQ_[b];accIm+=fourI_[a]*fourQ_[b]-fourQ_[a]*fourI_[b];}correction+=std::atan2(accIm,accRe)/Tau;
    static constexpr float offsets[]={0,-1,1,-2,2,.25,.5,.75,-.25,-.5,-.75};for(float offset:offsets){const unsigned phase=mod(int(std::lround(offset*4)),4);const int dataStart=int(c.grid+c.count*n_+n_*9/4)+int(std::floor(offset));uint16_t raw[MaxRaw];unsigned rawCount=0;auto demodulate=[&](unsigned wanted){wanted=std::min(wanted,MaxRaw);while(rawCount<wanted){const int g=dataStart+int(rawCount*n_);if(g<0||uint32_t(g+n_-1)*4+phase>=fourCount_)break;raw[rawCount++]=spectrum(g,false,correction,phase).peak;}};
      // Reject a wrong timing phase after its eight header symbols instead of
      // FFT-decoding an entire payload/tail eleven times. Only a checked header
      // supplies a bounded payload extent; CRC remains mandatory for emission.
      demodulate(8);SymbolInfo info;Result result;bool good=decodeSymbols(raw,rawCount,config_.sf,result,&info);if(info.headerOK&&info.expectedSymbols>8){demodulate(info.expectedSymbols);good=decodeSymbols(raw,rawCount,config_.sf,result,&info);}result.sf=config_.sf;result.bandwidth=config_.bandwidth;result.cfoHz=correction*config_.bandwidth/n_;result.snrDb=10*std::log10(std::max(maximum-noise,1e-12f)/std::max(noise,1e-12f));
      if(good){out=result;finishResult(out);stats_.last=Outcome::Frame;return true;}if(info.headerOK&&(!bestHeader||info.outcome==Outcome::Truncated)){bestHeader=true;out=result;stats_.last=info.outcome;const uint32_t step=config_.bandwidth==15625.f?256:512,expected=(uint32_t(std::max(dataStart,0))+info.expectedSymbols*n_)*step;nextAttempt_=candidateAt_+(expected+124)/125+(n_*step+124)/125;}
    }
  }return false;
}
bool Engine::analyzeCapture(const float *i,const float *q,size_t count,Result &out){if(!enabled_||!i||!q||count>MaxSamples)return false;externalI_=i;externalQ_=q;sourceCount_=count;const bool ok=analyze(out);externalI_=externalQ_=nullptr;return ok;}
void Engine::scan(){
  // Both supported sample/chip ratios have denominator125. Integer phases
  // avoid software-double division per chip and preserve timing after hours.
  const uint32_t step=config_.bandwidth==15625.f?256:512,ringOffset=uint32_t(total_%MaxSamples);int32_t position=(int32_t(ringOffset)-2)*125-int32_t(n_*step);const bool complete=total_>=uint64_t((n_*step+124)/125+2);
  for(unsigned n=0;n<n_;n++,position+=step){int32_t at=position/125,remainder=position%125;if(remainder<0){--at;remainder+=125;}if(!complete&&position<0){detI_[n]=detQ_[n]=0;continue;}if(at<0)at+=MaxSamples;if(at>=int32_t(MaxSamples))at-=MaxSamples;const uint32_t next=uint32_t(at+1)==MaxSamples?0:uint32_t(at+1);const float t=float(remainder)/125;detI_[n]=ringI_[at]*(1-t)+ringI_[next]*t;detQ_[n]=ringQ_[at]*(1-t)+ringQ_[next]*t;}
  auto detector=[&](bool up){for(unsigned n=0;n<n_;n++){const float a=detI_[n],b=detQ_[n],c=refR_[n],d=up?refI_[n]:-refI_[n];fftR_[n]=a*c-b*d;fftI_[n]=a*d+b*c;}return peak();};const auto a=detector(false),b=detector(true);const uint32_t phase=(uint32_t(total_-2)*125u)&(step*n_-1);const float grid=float(phase)/step,bin=modulo(a.peak-grid,n_),distance=haveBin_?std::abs(modulo(bin-lastBin_+n_/2,n_)-n_/2):0;
  if(a.total>1e-7f&&a.power/a.total>.25f&&a.power>4*b.power&&distance<3){if(!streak_){const uint32_t before=(2*n_*step+124)/125+2;streakStart_=total_>before?total_-before:0;}streak_++;lastBin_=bin;haveBin_=true;if(streak_>=5&&!candidate_){candidate_=true;syncSeen_=false;candidateAt_=streakStart_;nextAttempt_=candidateAt_+uint64_t(std::ceil(20.5*symbolSamples_));attempts_=0;stats_.receiving=true;++stats_.candidates;}}
  else{if(candidate_&&!syncSeen_&&b.total>1e-7f&&b.power/b.total>.25f&&b.power>4*a.power){syncSeen_=true;nextAttempt_=std::max(nextAttempt_,total_+uint64_t(std::ceil(10.5*symbolSamples_)));}streak_=0;haveBin_=false;}
}
void Engine::attempt(){if(!candidate_)return;const uint64_t count=total_-candidateAt_,oldest=total_>MaxSamples?total_-MaxSamples:0;if(count>MaxSamples||candidateAt_<oldest){candidate_=false;stats_.receiving=false;streak_=0;haveBin_=false;return;}if(!syncSeen_||total_<nextAttempt_)return;sourceStart_=candidateAt_;sourceOffset_=uint32_t(candidateAt_%MaxSamples);sourceCount_=count;externalI_=externalQ_=nullptr;const bool good=analyze(result_);++attempts_;if(good){++stats_.decoded;candidate_=false;stats_.receiving=false;streak_=0;haveBin_=false;if(callback_)callback_(result_,context_);}else if(stats_.last==Outcome::Truncated){nextAttempt_=std::max(nextAttempt_,total_+uint64_t(std::ceil(symbolSamples_)));}else if(attempts_<2)nextAttempt_=total_+uint64_t(std::ceil(4*symbolSamples_));else{candidate_=false;stats_.receiving=false;streak_=0;haveBin_=false;}}
bool Engine::push(const int16_t *iq,size_t count,uint32_t counter,uint64_t carrier,bool gap){if(!enabled_||!iq||!count||count>1024)return false;if(gap||(haveCounter_&&counter!=expectedCounter_)||(haveCarrier_&&carrier!=carrier_)){++stats_.gaps;clearPartial();++stats_.resets;}haveCounter_=haveCarrier_=true;expectedCounter_=counter+uint32_t(count);carrier_=carrier;uint32_t write=uint32_t(total_%MaxSamples);
  for(size_t n=0;n<count;n++){ringI_[write]=iq[n*2]/32768.f;ringQ_[write]=iq[n*2+1]/32768.f;if(++write==MaxSamples)write=0;++total_;if(total_>=nextScan_){scan();nextScan_=total_+uint64_t(std::ceil(symbolSamples_/2));}}stats_.samples+=count;attempt();return true;
}
}
