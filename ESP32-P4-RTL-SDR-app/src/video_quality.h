// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>

namespace VideoQuality {

struct FrameQuantizers { int dynamic,text,labels; };
constexpr FrameQuantizers frameQuantizers(int base,int previousText,bool key){
  const int text=key?42:previousText>28?previousText-2:26;
  return {key&&base<42?42:base,text,text<28?28:text};
}

// Application-side fixed-QP feedback. Hardware ROI chooses absolute QP; this
// controller never accesses the SDK's private rate-control state or RF pixels.
// Compare actual P-frame bytes with the nominal byte budget, not achieved FPS:
// slowing delivery must not grant each frame a larger budget and amplify a stall.
class Controller {
public:
  static constexpr int MIN_QP=28,MAX_QP=50;

  constexpr void reset(uint32_t rate,unsigned fps) {
    rate_=boundRate(rate);
    fps_=fps?fps:30;
    if(fps_>255)fps_=255;
    qp_=initialQp(rate_);
    lowFrames_=0;
  }

  constexpr int qp() const { return qp_; }

  constexpr int observe(uint32_t bytes,bool key,uint32_t rate) {
    const uint32_t next=boundRate(rate);
    // Congestion/quality reductions take effect promptly. Increases never
    // lower QP immediately: the size feedback must first prove spare capacity.
    if(next<rate_) {
      const int floor=initialQp(next);
      if(qp_<floor)qp_=floor;
      lowFrames_=0;
    }
    rate_=next;
    // IDRs have a different size distribution. Neither their bytes nor their
    // arrival advance a P-frame improvement streak.
    if(key)return qp_;

    // uint32 bytes * 8 * <=255 fits uint64, including pathological AU lengths.
    const uint64_t demand=uint64_t(bytes)*8*fps_;
    const uint64_t budget=rate_;
    if(demand>2*budget) {
      qp_+=2;
      lowFrames_=0;
    } else if(demand*4>budget*5) {
      ++qp_;
      lowFrames_=0;
    } else if(demand*10<budget*7) {
      if(++lowFrames_>=12) {
        --qp_;
        lowFrames_=0;
      }
    } else {
      lowFrames_=0;
    }
    if(qp_>MAX_QP)qp_=MAX_QP;
    if(qp_<MIN_QP)qp_=MIN_QP;
    return qp_;
  }

private:
  static constexpr uint32_t boundRate(uint32_t rate) {
    return rate<500000?500000:rate>8000000?8000000:rate;
  }
  static constexpr int initialQp(uint32_t rate) {
    // Presets 500K=44, 1M=42, 2M=40, 4M=38, 8M=36. Interpolation avoids
    // a large discontinuity when RTC feedback passes a preset boundary.
    if(rate<=500000)return 44;
    if(rate<=1000000)return 44-int(uint64_t(rate-500000)*2/500000);
    if(rate<=2000000)return 42-int(uint64_t(rate-1000000)*2/1000000);
    if(rate<=4000000)return 40-int(uint64_t(rate-2000000)*2/2000000);
    return 38-int(uint64_t(rate-4000000)*2/4000000);
  }

  uint32_t rate_=4000000,fps_=30;
  int qp_=38;
  unsigned lowFrames_=0;
};

}
