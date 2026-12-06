// SPDX-License-Identifier: GPL-3.0-or-later
#include "s3_receiver.h"
#include "s3_protocol.h"
#include "spectrum.h"
#include "web_remote.h"
#include <esp_rom_crc.h>
#include <esp_heap_caps.h>
#include <freertos/stream_buffer.h>
#include <freertos/idf_additions.h>

namespace Receiver { std::atomic<uint32_t> sweepUs{0}; }

namespace S3Receiver {
using namespace S3Protocol;
static usb_host_client_handle_t client;
static usb_device_handle_t device=nullptr;
static StreamBufferHandle_t input;
static usb_transfer_t *reads[4]{},*output=nullptr,*control=nullptr;
static std::atomic<bool> reading{false},lost{false},fault{false},outDone{false},ctlDone{false};
static std::atomic<int> pending{0};
static std::atomic<uint32_t> overflow{0};
static uint8_t inEp=0,outEp=0,iface=0;
static bool claimed=false,stream=false,ended=false,narrowSupported=false,sweepSupported=false;
static bool captureHeld=false;
static uint32_t retryAt=0,revision=0,lastPacket=0,lastRow=0,sequence=0,wireSequence=0;
static uint32_t resetRevision=0;
static bool resetReleasePending=false;
static uint32_t packets=0,crcErrors=0,usbErrors=0,sourceDrops=0;
static std::atomic<uint32_t> fftRate{0},dspMode{0},cpu0{0},cpu1{0},s3Heap{0},abandoned{0};
static constexpr size_t PacketCapacity=16384;
static uint8_t *buffer=nullptr,peaks[2048];static size_t used=0;
static bool havePeak=false,rowGap=false,haveSequence=false;
static String lastLine;
static RxConfig applied;

static void receive(usb_transfer_t *t){
  if(t->status==USB_TRANSFER_STATUS_COMPLETED){
    if(t->actual_num_bytes){size_t n=xStreamBufferSend(input,t->data_buffer,t->actual_num_bytes,0);if(n!=size_t(t->actual_num_bytes)){++overflow;fault=true;}}
  }else if(reading&&!lost){++usbErrors;fault=true;}
  if(reading&&!lost&&!fault){if(usb_host_transfer_submit(t)==ESP_OK)return;fault=true;}
  // Closing may free this transfer immediately after the last completion.
  // Retire ownership only after all callback reads/writes have finished.
  --pending;
}
static void outputComplete(usb_transfer_t*){outDone=true;}
static void controlComplete(usb_transfer_t*){ctlDone=true;}
static bool controlLines(uint8_t bits){
  if(!device||lost||!control||!ctlDone)return false;
  const uint8_t setup[]={0x21,0x22,bits,0,uint8_t(iface-1),0,0,0};
  memcpy(control->data_buffer,setup,8);control->num_bytes=8;ctlDone=false;
  esp_err_t result=usb_host_transfer_submit_control(client,control);
  if(result!=ESP_OK){ctlDone=true;Serial.printf("S3 USB control lines=%u submit failed: %s\n",bits,esp_err_to_name(result));return false;}
  uint32_t at=millis();while(!ctlDone&&millis()-at<1000)delay(1);
  if(!ctlDone||control->status!=USB_TRANSFER_STATUS_COMPLETED){Serial.printf("S3 USB control lines=%u failed: done=%d status=%d\n",bits,int(ctlDone.load()),control->status);return false;}
  return true;
}
static bool send(const String &line){
  if(!device||lost||line.length()>256)return false;
  outDone=false;memcpy(output->data_buffer,line.c_str(),line.length());output->num_bytes=line.length();
  esp_err_t result=usb_host_transfer_submit(output);
  if(result!=ESP_OK){outDone=true;Serial.printf("S3 USB command submit failed: %s\n",esp_err_to_name(result));return false;}
  uint32_t at=millis();while(!outDone&&millis()-at<1000)delay(1);
  if(!outDone){Serial.println("S3 USB command transfer timed out");fault=true;return false;}
  if(output->status!=USB_TRANSFER_STATUS_COMPLETED)Serial.printf("S3 USB command transfer failed: status=%d\n",output->status);
  return output->status==USB_TRANSFER_STATUS_COMPLETED;
}
static void processPacket(const uint8_t *p,size_t length){
  if(esp_rom_crc32_le(0,p,length-4)!=u32(p+length-4)){++crcErrors;rowGap=true;return;}
  if(!memcmp(p,"SWP1",4)){
    if(!stream||fault||!Sources::sweeping(applied))return;
    if(u32(p+8)!=applied.center/1000||u32(p+12)!=applied.span/1000||u16(p+24)!=applied.fftSize||u16(p+26)!=2048||u16(p+20)!=rf_sweep_hops(applied.span/1000)||!u32(p+16)||p[22]!=1){fault=true;havePeak=false;return;}
    uint32_t seq=u32(p+4);if(haveSequence&&seq!=wireSequence+1)rowGap=true;
    haveSequence=true;wireSequence=seq;memcpy(peaks,p+28,2048);havePeak=true;
    Receiver::sweepUs=u32(p+16);Receiver::coverage=-1;lastPacket=millis();++packets;Receiver::bytes+=length;Receiver::ffts+=u16(p+20);return;
  }
  if(Sources::sweeping(applied))return;
  if(p[2]=='S'){Receiver::coverage=u16(p+8);dspMode=u16(p+10);fftRate=u32(p+32);cpu0=u16(p+4);cpu1=u16(p+6);s3Heap=u32(p+12);abandoned=u32(p+20);return;}
  if(!stream||fault)return;
  if(applied.source==2&&!lrMetadata(p,applied.center,applied.fftSize,applied.gain)){
    Serial.println("LR2021 RF state mismatch; closing stream");fault=true;havePeak=false;return;
  }
  if(p[26]<8||p[26]>11||(1<<p[26])!=applied.fftSize||p[27]!=(applied.source==2?3:2))return;
  const unsigned n=applied.fftSize;const uint32_t seq=u32(p+4);
  if(haveSequence&&seq!=wireSequence+1)rowGap=true;
  haveSequence=true;wireSequence=seq;sourceDrops=u16(p+24);
  if(p[22]&4)rowGap=true; // Skipped FFT work is coverage, not USB corruption.
  for(unsigned x=0;x<n;++x)peaks[x]=std::max(peaks[x],(applied.source==2?p[28+x]:intensity(p[28+rfBin(x,n)])));
  havePeak=true;lastPacket=millis();++packets;Receiver::bytes+=length;Receiver::ffts+=u16(p+20);
}
static void pump(unsigned wait=0){
  Receiver::noteService();
  if(used==PacketCapacity){used=0;rowGap=true;++crcErrors;}
  used+=xStreamBufferReceive(input,buffer+used,PacketCapacity-used,pdMS_TO_TICKS(wait));
  size_t offset=0;
  while(offset<used){
    auto p=buffer+offset;size_t left=used-offset;
    if(left>=4&&(!memcmp(p,"SPC1",4)||!memcmp(p,"SPS1",4)||!memcmp(p,"SWP1",4))){
      if(left<28)break;size_t length=p[1]=='W'?(u16(p+26)==2048?2080:0):p[2]=='S'?40:((p[26]>=8&&p[26]<=11)?32+(1u<<p[26]):0);
      if(!length){++offset;++crcErrors;continue;}if(left<length)break;
      if(esp_rom_crc32_le(0,p,length-4)!=u32(p+length-4)){++offset;++crcErrors;rowGap=true;continue;}
      processPacket(p,length);offset+=length;continue;
    }
    // Replies and SPECEND can share transfers with binary packets. Preserve a
    // split magic/header, and never read a binary newline as a command reply.
    if(left<4&&(!memcmp(p,"SPC1",left)||!memcmp(p,"SPS1",left)||!memcmp(p,"SWP1",left)))break;
    if(p[0]>=32&&p[0]<127){auto nl=(uint8_t*)memchr(p,'\n',left);
      if(!nl){if(left<512)break;++offset;continue;}
      size_t len=nl-p;if(len<512){lastLine="";for(size_t i=0;i<len;++i)if(p[i]!='\r')lastLine+=char(p[i]);
        if(lastLine.startsWith("SPECEND")){stream=false;ended=true;Serial.printf("S3 %s\n",lastLine.c_str());}
        if(applied.source==2&&lastLine.startsWith("ERR")){fault=true;havePeak=false;}
      }offset+=len+1;
    }else ++offset;
  }
  if(offset){memmove(buffer,buffer+offset,used-offset);used-=offset;}
}
static bool reply(const String &command,const char *prefix,unsigned timeout=2200){
  lastLine="";if(!send(command+"\n"))return false;uint32_t at=millis();
  while(!lost&&!fault&&millis()-at<timeout){pump(2);if(lastLine.startsWith(prefix))return true;if(lastLine.startsWith("ERR")&&!command.startsWith("\n"))break;delay(1);}
  Serial.printf("S3 command failed: %s reply=%s\n",command.c_str(),lastLine.c_str());return false;
}
static bool stop(){
  if(!stream)return true;ended=false;if(!send("\n"))return false;uint32_t at=millis();
  while(!ended&&!lost&&!fault&&millis()-at<3000){pump(2);delay(1);}return ended;
}
static bool close(){
  reading=false;
  if(!device)return true;
  for(uint8_t ep:{inEp,outEp}){usb_host_endpoint_halt(device,ep);usb_host_endpoint_flush(device,ep);}
  uint32_t at=millis();while((pending||(!outDone&&output)||(!ctlDone&&control))&&millis()-at<1500)delay(1);
  // Retain buffers and device ownership if cancellation callbacks are late.
  if(pending||(!outDone&&output)||(!ctlDone&&control))return false;
  for(auto &t:reads)if(t){usb_host_transfer_free(t);t=nullptr;}
  if(output){usb_host_transfer_free(output);output=nullptr;}if(control){usb_host_transfer_free(control);control=nullptr;}
  if(claimed)usb_host_interface_release(client,device,iface);claimed=false;
  usb_host_device_close(client,device);device=nullptr;stream=false;captureHeld=false;revision=0;used=0;havePeak=false;haveSequence=false;
  xStreamBufferReset(input);return true;
}
static bool open(const RxConfig &cfg){
  // Parsing scratch belongs to the optional receiver, not the USB transfers.
  if(!buffer)buffer=static_cast<uint8_t*>(heap_caps_malloc(PacketCapacity,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  if(!buffer)return false;
  // CPU-only staging queue; DMA buffers remain separate. Static storage reserves one byte.
  if(!input)input=xStreamBufferCreateWithCaps(32768+1,1,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);if(!input){Serial.printf("S3 USB input allocation failed: free=%u largest=%u\n",ESP.getFreeHeap(),ESP.getMaxAllocHeap());return false;}
  uint8_t addresses[8];int count=0;usb_host_device_addr_list_fill(8,addresses,&count);
  for(int i=0;i<count;++i){usb_device_handle_t candidate=nullptr;
    esp_err_t result=usb_host_device_open(client,addresses[i],&candidate);
    if(result!=ESP_OK){Serial.printf("S3 USB open address=%u failed: %s\n",addresses[i],esp_err_to_name(result));continue;}
    const usb_device_desc_t *dd=nullptr;usb_host_get_device_descriptor(candidate,&dd);
    if(dd&&dd->idVendor==0x303a&&dd->idProduct==0x1001){device=candidate;break;}
    usb_host_device_close(client,candidate);
  }
  if(!device)return false;
  usb_device_info_t info{};
  if(usb_host_device_info(device,&info)==ESP_OK){
    char serial[64]{};const auto *desc=info.str_desc_serial_num;
    if(desc&&desc->bLength>=2){unsigned n=std::min<unsigned>((desc->bLength-2)/2,sizeof(serial)-1);for(unsigned j=0;j<n;++j)serial[j]=desc->wData[j]>=32&&desc->wData[j]<127?char(desc->wData[j]):'?';}
    Serial.printf("S3 USB device address=%u serial=%s\n",info.dev_addr,serial[0]?serial:"unavailable");
  }
  lost=false;fault=false;outDone=ctlDone=true;inEp=outEp=0;applied=cfg;
  const usb_config_desc_t *cd=nullptr;usb_host_get_active_config_descriptor(device,&cd);
  bool data=false;for(unsigned pos=0;cd&&pos+2<=cd->wTotalLength;){auto p=((const uint8_t*)cd)+pos;if(p[0]<2||pos+p[0]>cd->wTotalLength)break;
    if(p[1]==4&&p[0]>=9){data=p[5]==0x0a;if(data)iface=p[2];}
    if(data&&p[1]==5&&p[0]>=7&&(p[3]&3)==2){if(p[2]&0x80)inEp=p[2];else outEp=p[2];}pos+=p[0];
  }
  if(!inEp||!outEp){Serial.println("S3 USB CDC bulk endpoints missing");close();return false;}
  esp_err_t result=usb_host_interface_claim(client,device,iface,0);
  if(result!=ESP_OK){Serial.printf("S3 USB claim interface=%u failed: %s\n",iface,esp_err_to_name(result));close();return false;}claimed=true;
  if(usb_host_transfer_alloc(256,0,&output)!=ESP_OK||usb_host_transfer_alloc(16,0,&control)!=ESP_OK){Serial.println("S3 USB command buffer allocation failed");close();return false;}
  output->device_handle=device;output->bEndpointAddress=outEp;output->callback=outputComplete;
  control->device_handle=device;control->bEndpointAddress=0;control->callback=controlComplete;
  // If resetting disconnected USB before the release request completed,
  // release both lines first on re-enumeration so normal boot stays selected.
  if(resetReleasePending){if(!controlLines(0)){close();return false;}resetReleasePending=false;delay(200);}
  // Normal connections assert DTR only. RTS is reserved for bounded recovery.
  if(!controlLines(1)){close();return false;}
  reading=true;
  for(auto &t:reads){if(usb_host_transfer_alloc(4096,0,&t)!=ESP_OK){Serial.println("S3 USB receive buffer allocation failed");close();return false;}t->device_handle=device;t->bEndpointAddress=inEp;t->num_bytes=4096;t->callback=receive;++pending;result=usb_host_transfer_submit(t);if(result!=ESP_OK){Serial.printf("S3 USB receive submit failed: %s\n",esp_err_to_name(result));--pending;close();return false;}}
  // Fresh command lease also recovers an S3 left streaming by a former host.
  bool synced=false;
  if(cfg.source==3){
    // Stop a surviving stream before acquiring its lease. Keep the replies
    // separate: a reconnect may still be draining the previous SPECEND.
    if(send("\n")){
      uint32_t at=millis();while(!lost&&!fault&&millis()-at<300){pump(2);delay(1);}
      synced=reply("RELEASE","OK",3500)&&reply("SYNC 40961234","SYNC 40961234",1500);
    }
  }else synced=reply("\nRELEASE\nSYNC 40961234","SYNC 40961234",3500);
  if(!synced){
    // A powered USB Serial/JTAG device can enumerate while its application is
    // stuck. Use esptool's normal application-reset pulse once per revision,
    // only for a silent handshake. Never reset a responding wrong module.
    if(lastLine.isEmpty()&&!lost&&!fault&&resetRevision!=cfg.revision){
      resetRevision=cfg.revision;Serial.println("S3 recovery: silent handshake; one USB application reset");
      const bool idle=controlLines(0);
      if(idle)resetReleasePending=true;
      const bool asserted=idle&&controlLines(2); // DTR off, RTS on: EN low, BOOT released.
      if(idle)delay(200);
      const bool released=controlLines(0); // Always attempt release, even if assert failed.
      if(released)resetReleasePending=false;
      delay(200);Serial.printf("S3 USB application reset: idle=%d assert=%d release=%d\n",idle,asserted,released);
    }
    close();retryAt=millis()+750;return false;
  }
  if(!reply("INFO",cfg.source==3?"C5SDR 6 ":cfg.source==2?"LR2021SDR 1 ":"S3SDR 6")||(cfg.source==1&&!reply("DUAL 1","OK"))){close();return false;}
  if(cfg.source==2&&(lastLine.indexOf(" rf=4 ")<0||lastLine.indexOf(" init=0 ")<0||lastLine.indexOf(" bands=100-2700 ")<0)){Serial.println("LR2021 requires RF-state protocol 4, 100-2700 MHz firmware and successful initialization");close();return false;}
  if(cfg.source==3&&lastLine.indexOf(" p4=1")<0){Serial.println("C5 requires P4 receiver adapter protocol 1");close();return false;}
  // Older S3 firmware remains usable at wider spans. Never interpret its
  // native 16 MS/s bins as filtered 2 MS/s data.
  narrowSupported=cfg.source==1&&reply("NARROW?","NARROW 1 2000000 1000000",1000);
  if(cfg.source==3&&!reply("P4DSP?","P4DSP 1 100000 2000000 8000000 16000000 26666667",1000)){close();return false;}
  sweepSupported=cfg.source==3&&reply("P4SWEEP?","P4SWEEP 1 2048 80000000 16000",1000);
  Serial.printf("%s USB connected: CDC interface=%u IN=%02x OUT=%02x\n",Sources::name(cfg.source),iface,inEp,outEp);return true;
}
void begin(usb_host_client_handle_t c){client=c;}
void gone(usb_device_handle_t d){if(d==device)lost=true;}
bool suspend(){if(device){stop();if(!close())return false;}if(input){vStreamBufferDeleteWithCaps(input);input=nullptr;}Receiver::coverage=-1;return true;}
bool pauseCapture(){
  if(!device)return true;
  if(!captureHeld){
    if(!lost&&!fault&&!stop())return false;
    reading=false;
    for(uint8_t ep:{inEp,outEp}){usb_host_endpoint_halt(device,ep);usb_host_endpoint_flush(device,ep);}
    captureHeld=true;
  }
  // The USB client task completes the cancellations. Keep every transfer and
  // device handle owned until those callbacks have returned.
  if(pending||(!outDone&&output)||(!ctlDone&&control))return false;
  used=0;havePeak=false;haveSequence=false;rowGap=true;revision=0;stream=false;
  if(input)xStreamBufferReset(input);
  return true;
}
void diagnostics(){Serial.printf("S3 USB: connected=%d streaming=%d packets=%lu CRC=%lu USBerrors=%lu overflow=%lu drops=%lu coverage=%d/1000 pending=%d FFT/s=%lu DSPmode=%lu CPU=%lu/%lu heap=%lu abandoned=%lu narrow=%d\n",device!=nullptr,stream,(unsigned long)packets,(unsigned long)crcErrors,(unsigned long)usbErrors,(unsigned long)overflow.load(),(unsigned long)sourceDrops,Receiver::coverage.load(),pending.load(),(unsigned long)fftRate.load(),(unsigned long)dspMode.load(),(unsigned long)cpu0.load(),(unsigned long)cpu1.load(),(unsigned long)s3Heap.load(),(unsigned long)abandoned.load(),narrowSupported);}
void tick(const RxConfig &cfg){
  if(lost||fault){Receiver::state=-1;Receiver::coverage=-1;if(!close()){delay(20);return;}lost=false;fault=false;++Receiver::recoveries;retryAt=millis()+500;}
  if(!device){Receiver::state=0;Receiver::coverage=-1;if(int32_t(millis()-retryAt)<0){delay(10);return;}retryAt=millis()+1500;if(!open(cfg)){delay(10);return;}}
  if(captureHeld){
    // No reconnect or application reset is needed after a normal menu hold.
    if(pending){delay(1);return;}
    if(usb_host_endpoint_clear(device,inEp)!=ESP_OK||usb_host_endpoint_clear(device,outEp)!=ESP_OK){fault=true;return;}
    reading=true;captureHeld=false;
    for(auto t:reads){++pending;if(usb_host_transfer_submit(t)!=ESP_OK){--pending;reading=false;fault=true;return;}}
    lastRow=lastPacket=millis();
  }
  if(revision!=cfg.revision){
    Receiver::state=1;bool ok=stop();
    const uint32_t rate=Sources::rate(cfg);
    applied=cfg;used=0;haveSequence=false;memset(peaks,0,sizeof(peaks));havePeak=false;rowGap=true;Receiver::coverage=-1;Receiver::sweepUs=0;
    const String expected="SPEC "+String(cfg.fftSize)+" "+String(rate)+" ";
    if(cfg.source==2){
      const int gain=cfg.gain<0?0:cfg.gain;
      const String config="CONFIG "+String(cfg.center)+" "+String(gain);
      const String rfExpected="CONFIG "+String(cfg.center)+(cfg.center>=1500000000u?" HF 4 ":" LF 0 ")+String(gain)+" 1";
      if(ok)ok=reply(config,rfExpected.c_str())&&lastLine==rfExpected;
      const String specExpected=expected+String(cfg.center);
      if(ok)ok=reply("SPEC "+String(cfg.fftSize),specExpected.c_str())&&lastLine==specExpected;
    }else if(Sources::sweeping(cfg)){
      const String command="P4SWEEP "+String(cfg.center/1000)+" "+String(cfg.span/1000)+" "+String(cfg.gain)+" "+String(cfg.fftSize);
      if(!sweepSupported){Serial.println("C5 sweep requires updated C5 firmware");ok=false;}
      if(ok)ok=reply(command,(command+" 2048").c_str())&&lastLine==command+" 2048";
    }else if(cfg.source==3){
      const unsigned khz=unsigned(cfg.center/1000),mhz=(khz+500)/1000;
      const unsigned filter=cfg.span<=10000000?11:cfg.span<=20000000?20:40;
      const unsigned code=cfg.span==1000000?6:cfg.span==5000000?7:cfg.span==10000000?8:cfg.span==20000000?9:0;
      const String command="P4CONFIGK "+String(khz)+" "+String(cfg.gain)+" "+String(filter);
      if(ok)ok=reply(command,(command+" ").c_str());
      unsigned gotKHz=0,gotFilter=0,index=0,maximum=0,gotMHz=0;int gain=-2,offset=0;char extra;
      if(ok)ok=sscanf(lastLine.c_str(),"P4CONFIGK %u %d %u %u %u %u %d %c",&gotKHz,&gain,&gotFilter,&index,&maximum,&gotMHz,&offset,&extra)==7&&gotKHz==khz&&gain==cfg.gain&&gotFilter==filter&&gotMHz==mhz&&offset==int(khz)-int(mhz)*1000&&maximum>0&&maximum<90&&index<=maximum&&(gain<0||index==(unsigned(gain)*maximum+50)/100);
      if(ok){const String exact=expected+String(cfg.fftSize)+" "+String(mhz);
        ok=reply(String(code?"NSPEC":"SPEC")+" 0 1 1 1 "+String(code)+" "+String(cfg.fftSize)+" 1",exact.c_str())&&lastLine==exact;}
    }else{
      if(ok)ok=reply("FOFS "+String((cfg.center%1000000)/1000),"OK")&&reply("FREQ "+String(cfg.center/1000000),"OK");
      if(ok)ok=reply(cfg.gain<0?"GAIN HARDWARE":"GAIN MANUAL "+String(cfg.gain),"OK");
      const bool narrow=rate==2000000;
      if(narrow&&!narrowSupported){Serial.println("S3 1 MHz capture requires updated S3 firmware");ok=false;}
      int filter=rate<=16000000?13:rate==40000000?30:0;
      if(ok)ok=reply("BANDWIDTH "+String(filter),"OK");
      if(ok)ok=reply(String(narrow?"NSPEC":"SPEC")+" 0 1 1 1 "+String(rate<=16000000?6:rate==40000000?1:0)+" "+String(cfg.fftSize)+" 1",expected.c_str());
    }
    if(!ok){fault=true;return;}stream=true;revision=cfg.revision;Receiver::configApplied=revision;Receiver::actualRate=rate;Receiver::actualGain=cfg.gain;lastRow=lastPacket=millis();xQueueReset(Receiver::rows);
  }
  pump(2);
  if(fault){Receiver::state=-1;Receiver::coverage=-1;return;}
  if(!stream||millis()-lastPacket>(Sources::sweeping(cfg)?10000u:2000u)){Serial.println("S3 recovery: spectrum stream stopped or timed out");fault=true;return;}
  uint32_t now=millis();if(havePeak&&now-lastRow>=16){SpectrumRow row{};row.revision=revision;row.sequence=++sequence;row.at=now;row.intervalUs=(now-lastRow)*1000;row.gap=rowGap;row.dropped=sourceDrops+overflow.load();
    uint8_t peak=0;for(int x=0;x<1024;++x){uint8_t value=0;for(int j=Sources::bin(x,cfg);j<Sources::end(x,cfg);++j)value=std::max(value,peaks[j]);row.bins[x]=value;peak=std::max(peak,value);}row.peak=Spectrum::decode(peak);
    WebRemote::publishSpectrum(peaks,cfg.fftSize,cfg,row);
    if(xQueueSend(Receiver::rows,&row,0)!=pdTRUE){SpectrumRow old;xQueueReceive(Receiver::rows,&old,0);row.gap=true;++Receiver::queueDrops;xQueueSend(Receiver::rows,&row,0);}
    memset(peaks,0,sizeof(peaks));havePeak=false;rowGap=false;lastRow=now;Receiver::state=2;
  }
  delay(1);
}
}
