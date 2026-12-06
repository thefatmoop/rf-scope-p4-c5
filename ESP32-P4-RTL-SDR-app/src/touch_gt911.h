#pragma once
#include <Wire.h>
#include "touch_report.h"
#include <atomic>
// GT911 protocol from Waveshare's polling driver. No host reset/IRQ needed.
namespace TouchGT911 {
uint8_t address=0;
std::atomic<bool> online{false};
bool ready=false,down=false,cancelled=false;
bool multiContact=false;
uint16_t x=0,y=0;
uint32_t errors=0,packets=0,lastPoll=0,lastReport=0;
std::atomic<uint32_t> contacts{0};
bool read(uint16_t reg,uint8_t *data,size_t length) {
  Wire.beginTransmission(address);
  Wire.write(uint8_t(reg>>8));Wire.write(uint8_t(reg));
  if(Wire.endTransmission(false)!=0 || Wire.requestFrom(address,length)!=length) {
    while(Wire.available())Wire.read();++errors;return false;
  }
  for(size_t i=0;i<length;++i)data[i]=Wire.read();
  return true;
}
bool acknowledge() {
  Wire.beginTransmission(address);
  Wire.write(uint8_t(0x81));Wire.write(uint8_t(0x4e));Wire.write(uint8_t(0));
  if(Wire.endTransmission()!=0){++errors;return false;}return true;
}
void begin() {
  online=ready=false;down=false;cancelled=false;
  for(uint8_t candidate : {uint8_t(0x5d),uint8_t(0x14)}) {
    Wire.beginTransmission(candidate);
    if(Wire.endTransmission()!=0)continue;
    address=candidate;uint8_t id[4]{};
    if(read(0x8140,id,sizeof(id))) {
      online=ready=true;
      Serial.printf("TOUCH: GT911 family at 0x%02x product %.4s; 720x1280 full panel mapped to 412x733\n",address,id);
      uint8_t dimensions[4]{};
      if(read(0x8048,dimensions,sizeof(dimensions)))
        Serial.printf("TOUCH CONFIG: physical %ux%u\n",unsigned(dimensions[0]|(dimensions[1]<<8)),unsigned(dimensions[2]|(dimensions[3]<<8)));
      acknowledge();return;
    }
  }
  Serial.println("TOUCH: not responding; retrying in 2 seconds");
}
void poll(uint32_t now) {
  if(uint32_t(now-lastPoll)<(online?8u:2000u))return;
  lastPoll=now;
  if(!online){begin();return;}
  uint8_t status=0;
  if(!read(0x814e,&status,1)) {online=ready=false;down=false;cancelled=true;return;}
  if(!(status&0x80))return;
  const uint8_t count=status&15;
  uint8_t point[8]{};
  const bool valid=count<=5 && (!count||read(0x814f,point,sizeof(point)));
  const bool acknowledged=acknowledge();
  ++packets;lastReport=now;
  if(!valid||!acknowledged){down=false;cancelled=true;++errors;return;}
  // A second finger can change GT911's first contact. Cancel the old gesture
  // and wait for all fingers to lift before accepting another single touch.
  if(count>1)multiContact=true;
  if(multiContact){down=false;cancelled=count!=0;if(!count)multiContact=false;return;}
  cancelled=false;
  const bool wasDown=down;down=count!=0;
  if(down) {
    const TouchPoint decoded=decodeTouchReport(point,sizeof(point),true);
    // Reject malformed contacts outside the physical panel.
    if(!decoded.down){down=false;cancelled=true;return;}
    x=decoded.x;y=decoded.y;
    if(!wasDown)++contacts;
  }
}
}
