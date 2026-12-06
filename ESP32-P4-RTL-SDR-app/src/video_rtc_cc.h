// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <stdint.h>

namespace RtcRate {
constexpr uint32_t FLOOR=1000000,MEDIA_FLOOR=600000,START=1400000,MAXIMUM=8000000;
inline uint32_t bound(uint32_t rate){return std::clamp<uint32_t>(rate,FLOOR,MAXIMUM);}
// The peer task owns this state. Only the published target/counters cross tasks.
struct Controller {
  uint32_t rate=START,ceiling=4000000,feedbackAt=0,stableAt=0,lastRiseAt=0,lastCutAt=0;
  uint32_t bucketAt=0,bucketPackets=0,bucketLoss=0,badAt=0;
  bool badRecent=false;
  uint32_t remb=0,rembAt=0,twcc=0,lossPermille=0,rembReports=0,twccReports=0,cuts=0,rises=0;
  void reset(uint32_t cap,uint32_t now){*this=Controller{};ceiling=bound(cap);rate=std::min<uint32_t>(START,ceiling);bucketAt=stableAt=lastRiseAt=lastCutAt=now;}
  void connected(uint32_t now){stableAt=lastRiseAt=now;}
  void reduce(uint32_t candidate,uint32_t now){
    candidate=std::clamp<uint32_t>(candidate,MEDIA_FLOOR,ceiling);stableAt=now;
    if(candidate<rate){rate=candidate;lastCutAt=now;++cuts;}
  }
  void receiveRemb(uint32_t bps,uint32_t now){
    if(!bps)return;remb=bps;rembAt=feedbackAt=now;++rembReports;
    const uint32_t safe=uint32_t(uint64_t(bps)*9/10);
    if(safe<rate)reduce(safe,now);
  }
  void receiveTwcc(uint32_t bps,uint32_t lostPermille,uint32_t packets,uint32_t now){
    if(!packets)return;
    twcc=bps;feedbackAt=now;++twccReports;
    // Small feedback reports are the norm for a paced LAN viewer. Weight them by
    // packet count rather than throwing away all reports shorter than 20 packets.
    const uint32_t n=std::min<uint32_t>(4096,packets);
    bucketPackets+=n;bucketLoss+=n*std::min<uint32_t>(1000,lostPermille);
    if(bucketPackets<256&&(uint32_t(now-bucketAt)<250||bucketPackets<12))return;
    lossPermille=bucketLoss/bucketPackets;bucketAt=now;bucketLoss=bucketPackets=0;
    if(lossPermille>=15)stableAt=now;
    if(lossPermille>30){
      stableAt=now;
      // A packet that arrives late in the next feedback interval can appear
      // lost in this one. React immediately to a large burst, otherwise
      // require repeated evidence before trading smooth video for a rate cut.
      bool repeated=badRecent&&uint32_t(now-badAt)<=1800;
      badAt=now;badRecent=true;
      if((lossPermille>=100||repeated)&&(!cuts||uint32_t(now-lastCutAt)>=1100)){
        uint32_t candidate=uint32_t(uint64_t(rate)*8/10);
        reduce(candidate,now);
      }
    }
  }
  uint32_t step(uint32_t cap,uint32_t now){
    ceiling=bound(cap);rate=std::clamp<uint32_t>(rate,MEDIA_FLOOR,ceiling);
    // Missing/stale feedback is not proof of spare bandwidth. Probe by at most
    // 8% per second after two seconds of fresh, low-loss reports.
    const bool fresh=(rembReports||twccReports)&&uint32_t(now-feedbackAt)<=1500;
    if(fresh&&lossPermille<15&&uint32_t(now-stableAt)>=2000&&uint32_t(now-lastRiseAt)>=1000){
      uint32_t capNow=ceiling;
      if(rembReports&&uint32_t(now-rembAt)<=4000)capNow=std::clamp<uint32_t>(uint32_t(uint64_t(remb)*9/10),MEDIA_FLOOR,capNow);
      uint32_t probe=rate+std::max<uint32_t>(75000,rate*8/100);
      uint32_t next=std::min<uint32_t>(capNow,probe);
      if(next>rate){rate=next;lastRiseAt=now;++rises;}
    }return rate;
  }
};
}
