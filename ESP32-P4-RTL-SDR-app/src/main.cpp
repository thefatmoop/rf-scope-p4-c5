// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <Preferences.h>
#include <Wire.h>
#include "p4_scanout.h"
#include "touch_gt911.h"
#include "glcdfont.h"
#include "spectrum.h"
#include "peak_readout.h"
#include "receiver.h"
#include "waterfall_palette.h"
#include "waterfall_levels.h"
#include "web_remote.h"
#include "video_remote.h"
#include "raw_rtc.h"
#include "source_guard.h"
#include "settings_save.h"
#include "settings_verify.h"
#include "local_listen.h"
#include "local_lcd_audio_meter.h"
#include "decode_service.h"
#include "decode_capture.h"
#include "capture_maintenance.h"
#include "ota_update.h"
#include <tuple>
namespace UI {
constexpr int W=1280,H=720,SIDE=256,PLOT=1024,TOP=240,RING=448;
constexpr int LISTEN_WIDTH=224,COMPACT_PLOT=PLOT-LISTEN_WIDTH;
bool listenPanelOpen=false;String listenPanelState[3];
LocalLcdAudioMeter::Cache listenAudioMeter;
uint16_t *compactHistory=nullptr;
int plotLeft(){return SIDE+(listenPanelOpen?LISTEN_WIDTH:0);}
int plotWidth(){return listenPanelOpen?COMPACT_PLOT:PLOT;}
int colorScaleWidth(){return listenPanelOpen?178:258;}
int colorScaleLeft(){return W-114-colorScaleWidth();}
unsigned plotFirst(unsigned x,unsigned width){return x*PLOT/width;}
unsigned plotEnd(unsigned x,unsigned width){return (x+1)*PLOT/width;}
uint8_t pooledBin(const uint8_t *bins,unsigned x,unsigned width){uint8_t peak=0;for(unsigned i=plotFirst(x,width);i<plotEnd(x,width);++i)peak=std::max(peak,bins[i]);return peak;}
constexpr uint16_t BG=0x0021,PANEL=0x0863,WHITE=0xef7e,MUTED=0x7c50,YELLOW=0xff47,CYAN=0x3e9f,AMBER=0xfd25,GRID=0x18e6,BORDER=0x2949;
constexpr uint16_t SPECTRUM_BLUE=0x867f;
uint16_t *fb,*history;uint8_t *rawHistory;bool historyGap[RING]{};uint16_t palette[256];int head=0,filled=0;
int paletteId=1;bool peakHold=false;uint8_t heldPeak[PLOT]{};
PeakReadout numericPeak;
uint8_t pending[PLOT]{};float advance=0;bool pendingGap=false;
bool sourceAutoLevel=false;int sourceRows=0;
OptionalSourceGuard sourceGuard;bool sourceFallback=false;
RxConfig cfg;SpectrumRow latest{};Preferences prefs;
int floorDb=-75,rangeDb=45,historySeconds=10,stepIndex=1;
const uint32_t steps[]={1000,10000,100000,1000000,25000000};
const uint32_t c5sweeps[]={80000000,160000000,320000000,600000000,1200000000};
const uint32_t c5spans[]={1000000,5000000,10000000,20000000,40000000};
const uint32_t s3spans[]={1000000,2000000,5000000,10000000,20000000,40000000,60000000};
const uint32_t spans[]={25000,50000,100000,200000,500000,1000000,1600000,2000000,3200000};
const int gains[]={0,9,14,27,37,77,87,125,144,157,166,197,207,229,254,280,297,328,338,364,372,386,402,421,434,439,445,480,496};
bool sideDirty[3]={true,true,true};String sideStatus[3];
bool paused=false,dirty=true;int modal=0;String input,error;uint32_t lastInteraction=0;
bool uploadNoticeRendered=false;
constexpr uint32_t SCREEN_DIM_IDLE_MS=10u*60u*1000u;
uint32_t lastPhysicalTouch=0;bool screenDimmed=false;
void dimScreen(unsigned percent=10){screenDimmed=true;P4Display::setBrightness(percent);}
bool backlightTick(uint32_t now,bool touching){
  if(touching){
    lastPhysicalTouch=now;
    if(screenDimmed){screenDimmed=false;P4Display::setBrightness(100);return true;}
  }else if(!screenDimmed&&uint32_t(now-lastPhysicalTouch)>=SCREEN_DIM_IDLE_MS)dimScreen();
  return false;
}
uint32_t stateVersion=1,remoteCommand=0,holdRevision=1;WebRemote::NetworkInfo net;
String wifiSSID,wifiPassword,wifiEdit,wifiError;bool wifiPasswordEdited=false;int wifiField=0,keyMode=0,scanPage=0;
uint32_t lastRow=0,lastSeq=0,frames=0,lastStats=0,lastRender=0,gapAt=0;float fps=0;
struct Occupancy{uint16_t active,total;uint32_t us;};
Occupancy occupancy[320]{};int occHead=0,occCount=0;uint32_t occActive=0,occTotal=0;uint64_t occUs=0;
void rect(int x,int y,int w,int h,uint16_t c){int right=std::min(W,x+w),bottom=std::min(H,y+h);x=std::max(0,x);y=std::max(0,y);if(right<=x||bottom<=y)return;for(int row=W-right;row<W-x;++row)std::fill(fb+row*720+y,fb+row*720+bottom,c);}
void text(int x,int y,const String &s,int scale=2,uint16_t color=WHITE){int start=x;for(char ch:s){if(ch=='\n'){y+=9*scale;x=start;continue;}const uint8_t *glyph=font+uint8_t(ch)*5;for(int col=0;col<5;++col)for(int row=0;row<8;++row)if(glyph[col]&(1<<row))rect(x+col*scale,y+row*scale,scale,scale,color);x+=6*scale;}}
void line(int x0,int y0,int x1,int y1,uint16_t c){int dx=abs(x1-x0),sx=x0<x1?1:-1,dy=-abs(y1-y0),sy=y0<y1?1:-1,err=dx+dy;for(;;){rect(x0,y0,1,1,c);if(x0==x1&&y0==y1)break;int e=2*err;if(e>=dy){err+=dy;x0+=sx;}if(e<=dx){err+=dx;y0+=sy;}}}
void frame(int x,int y,int w,int h,uint16_t color=BORDER){rect(x,y,w,1,color);rect(x,y+h-1,w,1,color);rect(x,y,1,h,color);rect(x+w-1,y,1,h,color);}
void corners(int x,int y,int w,int h,uint16_t color=CYAN){for(int a:{0,1})for(int b:{0,1}){int px=x+a*(w-1),py=y+b*(h-1);rect(px-a*8,py,9,2,color);rect(px,py-b*8,2,9,color);}}
void button(int x,int y,int w,int h,const String &label,bool selected=false){rect(x,y,w,h,selected?0x1128:PANEL);frame(x,y,w,h,selected?CYAN:BORDER);if(selected)rect(x+1,y+1,3,h-2,CYAN);text(x+std::max(6,(w-int(label.length())*12)/2),y+(h-16)/2,label,2,selected?CYAN:WHITE);}
void gradient(int x,int y,int w,int h,int id){for(int i=0;i<w;++i)rect(x+i,y,1,h,WaterfallPalette::color(float(i)/(w-1),id));}
void centerText(int x,int y,int w,const String &label,int scale,uint16_t color){text(x+std::max(4,(w-int(label.length())*6*scale)/2),y,label,scale,color);}
uint16_t rfColor(float level){return WaterfallPalette::color(level,paletteId);}
String mhz(int64_t hz,int places=6){return String(hz/1e6,places);}
String bandwidth(){return cfg.span>=1000000?String(cfg.span/1e6,1)+" MHz":String(cfg.span/1000)+" kHz";}
void compactRow(int row){
  if(!compactHistory)return;auto dest=compactHistory+row*COMPACT_PLOT;auto src=rawHistory+row*PLOT;
  for(int x=0;x<COMPACT_PLOT;++x){const auto value=pooledBin(src,x,COMPACT_PLOT);dest[x]=value?palette[value]:rfColor(0);}
  if(historyGap[row])std::fill(dest,dest+5,AMBER);memcpy(dest+RING*COMPACT_PLOT,dest,COMPACT_PLOT*2);
}
void recolor(){
  for(int i=0;i<256;++i)palette[i]=rfColor((Spectrum::decode(i)-floorDb)/rangeDb);
  // Keep recorded intensities, including blanks and gap markers. Changing a
  // palette or contrast never retunes the receiver or discards the history.
  if(rawHistory&&history){for(int row=0;row<RING;++row){auto dest=history+row*PLOT;auto src=rawHistory+row*PLOT;
    for(int x=0;x<PLOT;++x)dest[x]=src[x]?palette[src[x]]:rfColor(0);
    if(historyGap[row])std::fill(dest,dest+6,AMBER);memcpy(dest+RING*PLOT,dest,PLOT*2);compactRow(row);
  }}dirty=true;
}
void clearHistory(){if(compactHistory)std::fill(compactHistory,compactHistory+COMPACT_PLOT*RING*2,rfColor(0));WebRemote::nextEpoch();numericPeak.clear();std::fill(history,history+PLOT*RING*2,rfColor(0));memset(rawHistory,0,PLOT*RING);std::fill(historyGap,historyGap+RING,false);head=filled=0;std::fill(pending,pending+PLOT,0);advance=0;pendingGap=false;dirty=true;}
void clear(){clearHistory();++holdRevision;std::fill(heldPeak,heldPeak+PLOT,0);latest={};lastSeq=lastRow=gapAt=0;occHead=occCount=0;occActive=occTotal=0;occUs=0;}
struct SourceSettings {
  uint64_t center;uint32_t span;int gain,fft,floor,range,step,ifGain,rtlAgc;
  auto values() const {return std::tie(center,span,gain,fft,floor,range,step,ifGain,rtlAgc);}
  bool operator==(const SourceSettings &other) const {return values()==other.values();}
};
struct GlobalSettings {
  int source,threshold,seconds,palette;bool hold;
  auto values() const {return std::tie(source,threshold,seconds,palette,hold);}
  bool operator==(const GlobalSettings &other) const {return values()==other.values();}
};
SourceSettings sourceSettings[5]{};bool sourceCached[5]{};
GlobalSettings globalSettings{};uint8_t dirtySources=0;bool dirtyGlobals=false;
uint32_t saveBatches=0;
SourceSettings sourceSnapshot(){return {cfg.center,cfg.span,cfg.gain,cfg.fftSize,floorDb,rangeDb,stepIndex,cfg.ifGain,cfg.rtlAgc};}
GlobalSettings globalSnapshot(){return {cfg.source,cfg.threshold,historySeconds,paletteId,peakHold};}
void save(){
  ++stateVersion;for(auto &flag:sideDirty)flag=true;
  const auto source=sourceSnapshot();const auto globals=globalSnapshot();bool edited=false;
  if(!sourceCached[cfg.source]||!(sourceSettings[cfg.source]==source)){
    sourceSettings[cfg.source]=source;sourceCached[cfg.source]=true;dirtySources|=1u<<cfg.source;edited=true;
  }
  if(!(globalSettings==globals)){globalSettings=globals;dirtyGlobals=true;edited=true;}
  if(edited)SettingsSave::changed(millis());
}
bool writeSource(int source,const SourceSettings &s){
  bool ok=true;
  if(Sources::rtl(source)){ok&=prefs.putInt(source==4?"hifGain":"ifGain",s.ifGain)>0;ok&=prefs.putInt(source==4?"hrtlAgc":"rtlAgc",s.rtlAgc)>0;}
  if(source==3)ok&=prefs.putULong64("c5center",s.center)>0;
  else ok&=prefs.putUInt(source==4?"hcenter":source==2?"lrcenter":source?"scenter":"center",uint32_t(s.center))>0;
  ok&=prefs.putUInt(source==4?"hspan":source==3?"c5span":source==2?"lrspan":source?"sspan":"span",s.span)>0;
  ok&=prefs.putInt(source==4?"hgain":source==3?"c5gain":source==2?"lrgain":source?"sgain":"gain",s.gain)>0;
  ok&=prefs.putInt(source==4?"hfft":source==3?"c5fft":source==2?"lrfft":source?"sfft":"fft",s.fft)>0;
  ok&=prefs.putInt(source==4?"hfloor":source==3?"c5floor":source==2?"lrfloor":source?"sfloor":"floor2",s.floor)>0;
  ok&=prefs.putInt(source==4?"hrange":source==3?"c5range":source==2?"lrrange":source?"srange":"range2",s.range)>0;
  ok&=prefs.putInt(source==4?"hstep":source==3?"c5step":source==2?"lrstep":source?"sstep":"step",s.step)>0;
  return ok;
}
void saveTick(bool force=false){
  const uint32_t idle=SettingsSave::idle(millis());
  if((!dirtySources&&!dirtyGlobals)||(!force&&idle<SettingsSave::DELAY_MS))return;
  const unsigned sources=dirtySources;const bool globals=dirtyGlobals;
  for(int source=0;source<5;++source)if(dirtySources&(1u<<source))
    if(writeSource(source,sourceSettings[source])&&SettingsVerify::verifySource(prefs,source,sourceSettings[source]))dirtySources&=~(1u<<source);
  if(dirtyGlobals){
    bool ok=prefs.putInt("source",globalSettings.source)>0;
    ok&=prefs.putInt("threshold",globalSettings.threshold)>0;
    ok&=prefs.putInt("seconds",globalSettings.seconds)>0;
    ok&=prefs.putInt("palette",globalSettings.palette)>0;
    ok&=prefs.putBool("hold",globalSettings.hold)>0;
    if(ok&&SettingsVerify::verifyGlobals(prefs,globalSettings))dirtyGlobals=false;
  }
  ++saveBatches;
  Serial.printf("NVS SAVE: batch=%lu idle=%lu sources=%u globals=%d pending=%u/%d\n",
    (unsigned long)saveBatches,(unsigned long)idle,sources,globals,dirtySources,dirtyGlobals);
  if(dirtySources||dirtyGlobals)SettingsSave::changed(millis()); // Retry failed writes after another quiet period.
}
bool saveForUpdate(){
  const int source=cfg.source;const auto wanted=sourceSnapshot();const auto globals=globalSnapshot();
  sourceSettings[source]=wanted;sourceCached[source]=true;dirtySources|=1u<<source;globalSettings=globals;dirtyGlobals=true;
  saveTick(true);
  const bool ok=!dirtySources&&!dirtyGlobals&&cfg.source==source&&sourceSnapshot()==wanted&&globalSnapshot()==globals&&
    SettingsVerify::verifySource(prefs,source,wanted)&&SettingsVerify::verifyGlobals(prefs,globals);
  Serial.printf("OTA SETTINGS verified=%d center=%llu span=%lu history=%d\n",ok,(unsigned long long)wanted.center,(unsigned long)wanted.span,globals.seconds);
  return ok;
}
void storageStatus(){
  Serial.printf("NVS STATUS: batches=%lu pending=%u/%d idle=%lu savedSource=%d\n",
    (unsigned long)saveBatches,dirtySources,dirtyGlobals,(unsigned long)SettingsSave::idle(millis()),prefs.getInt("source",0));
  for(int source=0;source<5;++source){
    uint64_t center=source==3?prefs.getULong64("c5center",5800000000ULL):prefs.getUInt(source==4?"hcenter":source==2?"lrcenter":source?"scenter":"center",source==4?10000000u:source==1?2442000000u:433920000u);
    Serial.printf("NVS SOURCE: source=%d center=%llu cached=%d ram=%llu\n",source,(unsigned long long)center,sourceCached[source],(unsigned long long)sourceSettings[source].center);
  }
  Preferences network;
  if(network.begin("rf-network",true)){
    Serial.printf("NVS NETWORK: enabled=%d hostAP=%d\n",network.getBool("enabled",true),network.getBool("hostAP",false));
    network.end();
  }
}
void changed(){Sources::normalizeBand(cfg);++cfg.revision;clear();Receiver::configure(cfg);save();}
void loadSource(int source){source=std::clamp(source,0,4);cfg.source=source;sourceAutoLevel=!Sources::rtl(source)&&!prefs.isKey(source==4?"hfloor":source==3?"c5floor":source==2?"lrfloor":"sfloor");sourceRows=0;
  if(sourceCached[source]){
    const auto &s=sourceSettings[source];cfg.center=s.center;cfg.span=s.span;cfg.gain=s.gain;cfg.fftSize=s.fft;
    cfg.ifGain=s.ifGain;cfg.rtlAgc=s.rtlAgc;floorDb=s.floor;rangeDb=s.range;stepIndex=s.step;sourceAutoLevel=false;return;
  }
  cfg.center=Sources::tune(source,source==3?prefs.getULong64("c5center",5800000000ULL):prefs.getUInt(source==4?"hcenter":source==2?"lrcenter":source?"scenter":"center",source==4?10000000u:source==1?2442000000u:433920000u));
  cfg.span=prefs.getUInt(source==4?"hspan":source==3?"c5span":source==2?"lrspan":source?"sspan":"span",source==3?40000000:source==2?100000:source==4?100000:source?60000000:500000);if(!Sources::validSpan(source,cfg.span))cfg.span=source==3?40000000:source==2?100000:source==4?100000:source?60000000:500000;
  Sources::normalizeBand(cfg);
  cfg.gain=std::clamp<int>(prefs.getInt(source==4?"hgain":source==3?"c5gain":source==2?"lrgain":source?"sgain":"gain",(source==2||source==3)?-1:!Sources::rtl(source)?41:297),-1,Sources::maxGain(source));
  if(source==2&&cfg.gain==0)cfg.gain=-1;
  if(source==3&&cfg.gain>=0)cfg.gain=((cfg.gain+5)/10)*10;
  cfg.ifGain=prefs.getInt(source==4?"hifGain":"ifGain",163)==265?265:163;cfg.rtlAgc=prefs.getInt(source==4?"hrtlAgc":"rtlAgc",0)==1;
  cfg.fftSize=prefs.getInt(source==4?"hfft":source==3?"c5fft":source==2?"lrfft":source?"sfft":"fft",1024);if(!Spectrum::validSize(cfg.fftSize)||(!Sources::rtl(source)&&cfg.fftSize>2048))cfg.fftSize=1024;
  stepIndex=std::clamp<int>(prefs.getInt(source==4?"hstep":source==3?"c5step":source==2?"lrstep":source?"sstep":"step",prefs.getInt("step",1)),0,!Sources::rtl(source)?4:3);if(source==3&&stepIndex<2)stepIndex=2;
  floorDb=std::clamp<int>(prefs.getInt(source==4?"hfloor":source==3?"c5floor":source==2?"lrfloor":source?"sfloor":"floor2",source?-85:-75),-115,-20);rangeDb=std::clamp<int>(prefs.getInt(source==4?"hrange":source==3?"c5range":source==2?"lrrange":source?"srange":"range2",source?55:45),20,100);
  sourceSettings[source]=sourceSnapshot();sourceCached[source]=true;
}
void selectSource(int source){sourceFallback=false;if(source==cfg.source)return;save();loadSource(source);recolor();changed();}
void sourceTick(uint32_t now){
  if(Receiver::capturePaused()){sourceGuard.update(now,true,true,cfg.revision);return;}
  bool live=Receiver::state==2&&Receiver::configApplied==cfg.revision;
  if(sourceGuard.update(now,!Sources::rtl(cfg.source),live,cfg.revision)){
    Serial.println("SOURCE FALLBACK: optional receiver unavailable; restoring Nooelec settings");
    selectSource(0);sourceFallback=true;if(modal==10)modal=0;dirty=true;
  }
}
void tune(int64_t frequency){cfg.center=Sources::tune(cfg.source,frequency);changed();}
void autoLevel(){
  if(!lastRow)return;sourceAutoLevel=false;WaterfallLevels::Histogram levels;
  // A stable one-shot estimate from recent history. Only the lookup table
  // changes: no samples, pixels, or adjacent rows are averaged.
  for(int age=0;age<std::min(filled,64);++age){int row=(head+age)%RING;if(historyGap[row])continue;
    for(int x=0;x<PLOT;++x)levels.add(rawHistory[row*PLOT+x]);}
  if(!levels.total)for(auto value:latest.bins)levels.add(value);
  if(!levels.total)return;auto scale=WaterfallLevels::fit(levels);floorDb=scale.floor;rangeDb=scale.range;recolor();save();
}
void accept(const SpectrumRow &row){
  if(row.revision!=cfg.revision||paused||CaptureMaintenance::active())return;
  uint32_t elapsed=lastRow?row.at-lastRow:row.intervalUs/1000;
  bool interrupted=(lastSeq&&row.sequence!=lastSeq+1)||elapsed>(Sources::sweeping(cfg)?10000u:200u);
  bool gap=row.gap||interrupted;
  numericPeak.update(row.peak,row.at,row.sequence,gap,Sources::sweeping(cfg)?10000:200);
  latest=row;lastRow=row.at;lastSeq=row.sequence;
  if(peakHold)for(int x=0;x<PLOT;++x)heldPeak[x]=std::max(heldPeak[x],row.bins[x]);
  if(gap){gapAt=millis();occHead=occCount=0;occActive=occTotal=0;occUs=0;}
  if(occCount==320){auto old=occupancy[occHead];occActive-=old.active;occTotal-=old.total;occUs-=old.us;--occCount;}
  occupancy[occHead]={row.active,row.total,row.intervalUs};occHead=(occHead+1)%320;++occCount;occActive+=row.active;occTotal+=row.total;occUs+=row.intervalUs;
  while(occUs>5000000&&occCount>1){int tail=(occHead-occCount+320)%320;auto old=occupancy[tail];occActive-=old.active;occTotal-=old.total;occUs-=old.us;--occCount;}
  for(int x=0;x<PLOT;++x)pending[x]=std::max(pending[x],row.bins[x]);pendingGap|=gap;
  // Wall-clock speed, independent of FFT length and sample rate. Peak-aggregate
  // slower rows so short bursts remain visible instead of being averaged away.
  advance+=elapsed*float(RING)/(historySeconds*1000);
  int count=int(std::min(advance,float(RING)));advance-=floorf(advance);
  for(int n=0;n<count;++n){head=(head+RING-1)%RING;auto dest=history+head*PLOT;
    // Long missing intervals consume real history time. Never stretch the
    // newest RF samples backward across a disconnected or blocked interval.
    bool missing=interrupted&&n<count-1;
    auto raw=rawHistory+head*PLOT;for(int x=0;x<PLOT;++x){raw[x]=missing?0:pending[x];dest[x]=missing?rfColor(0):palette[pending[x]];}
    historyGap[head]=pendingGap;
    // A narrow amber edge indicates missing samples; it never replaces RF color.
    if(pendingGap)std::fill(dest,dest+6,AMBER);memcpy(dest+RING*PLOT,dest,PLOT*2);compactRow(head);filled=std::min(RING,filled+1);
  }
  if(count){std::fill(pending,pending+PLOT,0);pendingGap=false;}if(sourceAutoLevel&&++sourceRows>=30){sourceAutoLevel=false;autoLevel();}dirty=true;
}
void gainStep(int direction){if(cfg.source==3){cfg.gain=cfg.gain<0?0:std::clamp(cfg.gain+10*direction,0,100);changed();return;}if(cfg.source==2){cfg.gain=cfg.gain<0?(direction>0?1:13):std::clamp(cfg.gain+direction,1,13);changed();return;}if(!Sources::rtl(cfg.source)){cfg.gain=std::clamp(cfg.gain+direction,0,Sources::maxGain(cfg.source));changed();return;}int index=0;while(index<28&&gains[index]<cfg.gain)++index;cfg.gain=gains[std::clamp(index+direction,0,28)];changed();}
void historyCopy(int sourceRow,int destinationY,int rows){
  if(!rows)return;
  if(listenPanelOpen&&!compactHistory){
    // Allocation failure falls back to integer peak pooling, never interpolation.
    for(int x=0;x<COMPACT_PLOT;++x)for(int y=0;y<rows;++y){int row=(sourceRow+y)%RING;const auto value=pooledBin(rawHistory+row*PLOT,x,COMPACT_PLOT);fb[(W-1-plotLeft()-x)*H+destinationY+y]=(historyGap[row]&&x<5)?AMBER:value?palette[value]:rfColor(0);}
    return;
  }
  const int width=plotWidth();ppa_srm_oper_config_t op{};
  op.in.buffer=listenPanelOpen?compactHistory:history;op.in.pic_w=width;op.in.pic_h=RING*2;op.in.block_w=width;op.in.block_h=rows;op.in.block_offset_y=sourceRow;op.in.srm_cm=PPA_SRM_COLOR_MODE_RGB565;
  op.out.buffer=fb;op.out.buffer_size=W*H*2;op.out.pic_w=720;op.out.pic_h=1280;op.out.block_offset_x=destinationY;op.out.srm_cm=PPA_SRM_COLOR_MODE_RGB565;
  // Exact 90-degree rotation at 1:1 scale keeps every recorded pixel sharp.
  op.rotation_angle=PPA_SRM_ROTATION_ANGLE_90;op.scale_x=op.scale_y=1;op.mode=PPA_TRANS_MODE_BLOCKING;
  ESP_ERROR_CHECK(ppa_do_scale_rotate_mirror(P4Display::graphicsCopier,&op));
}
String keyboardKeys(){if(keyMode==2){String keys;for(int c=33;c<=126;++c)if(!isalnum(c))keys+=char(c);return keys+"01234567";}return keyMode==1?"1234567890QWERTYUIOPASDFGHJKL-ZXCVBNM._@":"1234567890qwertyuiopasdfghjkl-zxcvbnm._@";}
void openWifi(){modal=7;lastInteraction=millis();wifiSSID=net.ssid;wifiPassword="";wifiPasswordEdited=false;wifiError="";scanPage=0;dirty=true;}
void menuTick(uint32_t now){if(modal&&uint32_t(now-lastInteraction)>=30000){modal=0;input=error=wifiEdit=wifiPassword=wifiError="";wifiPasswordEdited=false;dirty=true;for(auto &flag:sideDirty)flag=true;Serial.println("UI: menu closed after 30 seconds idle");}}
void sendWifi(bool enabled,bool ap=false){WebRemote::WifiConfig config;config.enabled=enabled;config.setupAP=ap;config.replacePassword=wifiPasswordEdited;snprintf(config.ssid,sizeof(config.ssid),"%s",wifiSSID.c_str());snprintf(config.password,sizeof(config.password),"%s",wifiPassword.c_str());
  if(enabled&&!ap&&wifiSSID.length()==0){wifiError="Enter a network name first.";return;}
  if(wifiPasswordEdited&&wifiPassword.length()>0&&wifiPassword.length()<8){wifiError="Password needs at least 8 characters.";return;}
  wifiError=WebRemote::configureWifi(config)?"":"Network is busy. Try again.";
}
void drawModal(){
  constexpr int X=400,Y=62,MW=720;rect(X-6,Y-6,MW+12,612,BG);rect(X,Y,MW,600,BG);frame(X,Y,MW,600,BORDER);corners(X,Y,MW,600);rect(X+16,Y+69,MW-32,1,BORDER);
  button(X+578,Y+14,122,44,"CLOSE");
  if(modal==7){text(X+24,Y+22,"WI-FI MODE",3);
    text(X+24,Y+100,!net.enabled?"CURRENT / WI-FI OFF":net.hostAP?"CURRENT / HOST AP":"CURRENT / WI-FI CLIENT",2,CYAN);
    button(X+24,Y+158,656,76,"HOST AP",net.enabled&&net.hostAP);
    text(X+24,Y+248,"Connect your phone or computer to this device.",2,MUTED);
    button(X+24,Y+296,656,76,"CONNECT TO WI-FI",net.enabled&&!net.hostAP);
    text(X+24,Y+386,"Join your router using its network and password.",2,MUTED);
    button(X+24,Y+464,312,52,"WI-FI OFF");
    text(X+24,Y+550,"One mode at a time. Menus close after 30s idle.",2,MUTED);return;
  }
  if(modal==12){text(X+24,Y+22,"HOST AP",3);
    text(X+24,Y+96,(wifiError.length()?wifiError:String(net.message)).substring(0,54),2,MUTED);
    text(X+24,Y+162,"NETWORK / "+String(net.apSsid),3);
    text(X+24,Y+224,"PASSWORD / "+String(net.apPassword),3);
    text(X+24,Y+294,net.ap?"WEB / http://"+String(net.apIp)+"/":"WEB / AP starting...",2,CYAN);
    text(X+24,Y+356,"Join this network, then open the WEB address.",2,MUTED);
    button(X+24,Y+422,312,52,net.ap?"AP ACTIVE":"START AP",net.ap);
    button(X+360,Y+422,320,52,"CHANGE MODE");
    text(X+24,Y+526,"Home Wi-Fi is disconnected in this mode.",2,MUTED);return;
  }
  if(modal==13){text(X+24,Y+22,"CONNECT TO WI-FI",3);text(X+24,Y+86,(wifiError.length()?wifiError:String(net.message)).substring(0,54),2,wifiError.length()?CYAN:MUTED);
    button(X+24,Y+126,656,48,"NETWORK / "+wifiSSID.substring(0,42));
    button(X+24,Y+184,656,48,wifiPasswordEdited?"PASSWORD / "+String(wifiPassword.length())+" characters":net.hasPassword&&wifiSSID==net.savedSsid?"PASSWORD / saved - tap to replace":"PASSWORD / tap to enter");
    button(X+24,Y+248,208,52,"CONNECT",true);button(X+248,Y+248,208,52,net.scanning?"SCANNING...":"SCAN");button(X+472,Y+248,208,52,"MODE");
    text(X+24,Y+322,net.connected?"WEB / http://"+String(net.ip)+"/":"WEB / waiting for Wi-Fi",2,CYAN);
    for(int i=0;i<3;++i){int index=scanPage*3+i;if(index<net.scanCount)button(X+24,Y+362+i*48,380,42,String(net.networks[index]).substring(0,29));}
    if(net.scanCount>3)button(X+24,Y+514,380,40,scanPage?"PREVIOUS NETWORKS":"MORE NETWORKS");
    text(X+424,Y+382,"HOST AP / OFF",2,MUTED);
    text(X+424,Y+426,"Client mode stays",2,MUTED);text(X+424,Y+458,"selected if offline.",2,MUTED);
    text(X+24,Y+568,"Credentials are saved after a successful connection.",2,MUTED);return;
  }
  if(modal==8){text(X+24,Y+22,wifiField?"WI-FI PASSWORD":"NETWORK NAME",3);String shown=wifiEdit;
    text(X+24,Y+92,shown.substring(shown.length()>34?shown.length()-34:0)+"_",3,WHITE);
    auto keys=keyboardKeys();for(int i=0;i<40;++i)button(X+24+i%10*66,Y+164+i/10*68,58,58,String(keys[i]));
    button(X+24,Y+448,148,52,keyMode==1?"abc":"ABC");button(X+188,Y+448,148,52,"SYMBOLS");button(X+352,Y+448,156,52,"SPACE");button(X+524,Y+448,156,52,"DELETE");
    button(X+24,Y+520,312,52,"CANCEL");button(X+352,Y+520,328,52,"DONE",true);return;
  }
  if(modal==9){text(X+24,Y+22,"RECEIVER SOURCE",3);
    button(X+24,Y+100,656,66,"NOOELEC / 24 - 1765 MHz",cfg.source==0);
    button(X+24,Y+180,656,66,"ESP32-S3 / 1850 - 2750 MHz",cfg.source==1);
    button(X+24,Y+260,656,66,"LR2021 / 100-2700 MHz (experimental)",cfg.source==2);
    button(X+24,Y+340,656,66,"ESP32-C5 / 2130-2730 + 4790-5990 MHz",cfg.source==3);
    button(X+24,Y+420,656,66,"Nooelec + HamItUpV2 / 300 Hz - 65 MHz",cfg.source==4);
    text(X+24,Y+500,"HamItUp: enable UP. RF labels; +125 MHz tuning.",2,CYAN);
    text(X+24,Y+520,"C5 extended ranges are experimental.",2,MUTED);return;
  }
  if(modal==11){text(X+24,Y+22,"RECEIVER GAIN",3);
    text(X+24,Y+98,cfg.source==2?"LR2021 GAIN STEP":"NOOELEC TUNER GAIN",2,MUTED);
    text(X+24,Y+136,cfg.gain<0?"AUTO":cfg.source==2?String(cfg.gain)+" / 13":String(cfg.gain/10.0f,1)+" dB",3,CYAN);
    button(X+24,Y+184,208,52,"-");button(X+248,Y+184,208,52,"AUTO",cfg.gain<0);button(X+472,Y+184,208,52,"+");
    if(cfg.source==2){text(X+24,Y+290,"1 = lowest gain / 13 = highest gain",2);
      text(X+24,Y+346,"RX boost: "+String(cfg.center>=1500000000u?4:0)+" / band recommended",2);
      text(X+24,Y+394,"Antenna path + external LNA: automatic",2);
      text(X+24,Y+466,"Gain is checked on every spectrum frame.",2,CYAN);return;}
    text(X+24,Y+286,"IF GAIN",2,MUTED);
    button(X+24,Y+320,312,52,"16.3 dB",cfg.gain>=0&&cfg.ifGain==163);button(X+352,Y+320,328,52,"26.5 dB",cfg.gain<0||cfg.ifGain==265);
    button(X+24,Y+408,656,52,(cfg.gain<0||cfg.rtlAgc)?"RTL AGC: ON":"RTL AGC: OFF",cfg.gain<0||cfg.rtlAgc);
    text(X+24,Y+494,cfg.gain<0?"AUTO uses 26.5 dB IF + RTL AGC ON.":"Manual tuner gain, independent IF + RTL AGC.",2,MUTED);
    text(X+24,Y+538,cfg.gain<0?"Select a tuner gain to edit those stages.":"More gain can raise noise or cause clipping.",2,MUTED);return;
  }
  if(modal==10){text(X+24,Y+22,"SAMPLING COVERAGE",3);
    text(X+24,Y+90,Receiver::coverage>=0?String(Receiver::coverage.load()/10.0f,1)+"% analyzed":"Measuring...",3,CYAN);
    text(X+24,Y+136,String(Sources::rate(cfg)/1000000)+" MS/s FFT input  /  "+String(cfg.fftSize)+" FFT",2,MUTED);
    text(X+24,Y+180,"1 MHz: filtered capture for finer detail.",2,MUTED);
    const uint32_t widths[]={1000000,10000000,20000000,60000000};
    const char *labels[]={"1 MHz / FILTERED CAPTURE","10 MHz / HIGHER COVERAGE","20 MHz / CHANNEL VIEW","60 MHz / WIDE OVERVIEW"};
    for(int i=0;i<4;++i)button(X+24,Y+216+i*72,656,60,labels[i],cfg.span==widths[i]);
    text(X+24,Y+520,"Center, gain and FFT size stay selected.",2,CYAN);
    text(X+24,Y+560,"Unanalyzed intervals can hide short bursts.",2,MUTED);return;
  }
  if(modal==1){
    text(X+24,Y+22,"CENTER / MHz",3);text(X+24,Y+76,input.length()?input:"0",4,YELLOW);text(X+24,Y+121,error.length()?error:(cfg.source==4?"0.000300 - 65 MHz | UP mode required":cfg.source==3?"2130-2730 / 4790-5990 MHz | 100 kHz steps":cfg.source==2?"100-2700 MHz | 1 kHz steps":!Sources::rtl(cfg.source)?"1850 - 2750 MHz | 1 kHz steps":"24 - 1765 MHz | up to 6 decimals"),2,error.length()?AMBER:MUTED);
    const char *keys[]={"1","2","3","4","5","6","7","8","9",".","0","DEL"};
    for(int i=0;i<12;++i)button(X+24+(i%3)*224,Y+160+(i/3)*80,208,68,keys[i]);
    button(X+24,Y+500,208,68,"CLEAR");button(X+248,Y+500,432,68,"TUNE",true);return;
  }
  if(modal==14&&Sources::rtl(cfg.source)){
    text(X+24,Y+22,"NOOELEC WIDE SWEEP",3);
    text(X+24,Y+90,"Sequential captures / FFT up to 4096",2,MUTED);
    const uint32_t widths[]={5000000,10000000,30000000};
    for(int i=0;i<3;++i)button(X+24+(i%2)*336,Y+160+(i/2)*90,320,66,String(widths[i]/1000000)+" MHz SWEEP",cfg.span==widths[i]);
    button(X+24,Y+340,656,66,"1.6 MHz / CONTINUOUS CAPTURE",cfg.span==1600000);
    text(X+24,Y+445,"Tap a signal to focus. Wider sweeps take longer.",2,MUTED);
    text(X+24,Y+485,"Manual gain keeps hops more comparable.",2,MUTED);
    text(X+24,Y+525,"Short bursts may occur between visits.",2,MUTED);return;
  }
  if(modal==14){
    text(X+24,Y+22,"C5 WIDE SWEEP",3);text(X+24,Y+90,"Sequential captures / not continuous coverage",2,MUTED);
    for(int i=0;i<5;++i)button(X+24+(i%2)*336,Y+145+(i/2)*75,320,60,String(c5sweeps[i]/1000000)+" MHz SWEEP",cfg.span==c5sweeps[i]);
    button(X+360,Y+295,320,60,"40 MHz / FOCUSED");
    button(X+24,Y+385,320,60,"2130-2730 MHz");button(X+360,Y+385,320,60,"4790-5990 MHz");
    text(X+24,Y+475,"Tap a spectrum signal to focus at 40 MHz.",2,MUTED);
    text(X+24,Y+515,"Manual gain keeps hops more comparable.",2,MUTED);return;
  }
  if(modal==2){text(X+24,Y+22,"BANDWIDTH",3);text(X+24,Y+90,Sources::sweeping(cfg)?"SEQUENTIAL SWEEP / gaps between visits":!Sources::rtl(cfg.source)?"SNAPSHOT CAPTURE / one tuned window":"CONTINUOUS CAPTURE / one tuned window",2,MUTED);
    for(int i=0;i<(cfg.source==3?5:cfg.source==2?3:Sources::rtl(cfg.source)?9:7);++i)button(X+24+(i%2)*336,Y+145+(i/2)*(Sources::rtl(cfg.source)?75:85),320,66,cfg.source==3?String(c5spans[i]/1000000)+" MHz":cfg.source==1?String(s3spans[i]/1000000)+" MHz":spans[i]>=1000000?String(spans[i]/1000000.0,spans[i]%1000000?1:0)+" MHz":String(spans[i]/1000)+" kHz",cfg.span==(cfg.source==3?c5spans[i]:cfg.source==1?s3spans[i]:spans[i]));
    if(Sources::rtl(cfg.source))button(X+360,Y+445,320,60,"WIDE SWEEP >",Sources::sweeping(cfg));
    if(cfg.source==3){button(X+360,Y+315,320,66,"WIDE SWEEP >",Sources::sweeping(cfg));button(X+24,Y+425,312,66,"2.4 GHz / 2442 MHz");button(X+352,Y+425,328,66,"5.8 GHz / 5800 MHz");}
    text(X+24,Y+515,cfg.source==3?"1 MHz: 2 MS/s; 977 Hz/bin with 2048 FFT.":cfg.source==2?"125 kS/s I/Q. Spans zoom into the captured band.":!Sources::rtl(cfg.source)?"1 MHz: filtered 2 MS/s. 2-10 MHz: 16 MS/s.":"3.2 MHz: full span; DC notch at center.",2,MUTED);return;}
  if(modal==3){text(X+24,Y+22,"FFT RESOLUTION",3);
    const int sizes[]={256,512,1024,2048,4096};const char *labels[]={"256   / FASTEST","512   / FAST","1024  / BALANCED","2048  / DETAILED","4096  / FINE"};
    for(int i=0;i<(!Sources::rtl(cfg.source)?4:5);++i){button(X+24,Y+90+i*78,656,62,labels[i],cfg.fftSize==sizes[i]);}
    text(X+24,Y+504,"Larger FFT: finer frequency detail.",2,MUTED);text(X+24,Y+536,"Smaller FFT: finer timing of short bursts.",2,MUTED);return;}
  if(modal==4){text(X+24,Y+22,"WATERFALL SPEED",3);text(X+24,Y+91,"Seconds from the newest row to the bottom",2,MUTED);
    const int seconds[]={5,10,20,40};const char *labels[]={"5 s   / FAST","10 s  / NORMAL","20 s  / SLOW","40 s  / LONG HISTORY"};
    for(int i=0;i<4;++i)button(X+24,Y+140+i*85,656,66,labels[i],historySeconds==seconds[i]);
    text(X+24,Y+520,"Peak aggregation preserves brief signals.",2,CYAN);return;}
  if(modal==6){text(X+24,Y+22,"WATERFALL PALETTE",3);
    for(int i=0;i<4;++i){int y=Y+88+i*112;rect(X+24,y,656,98,paletteId==i?0x1128:PANEL);frame(X+24,y,656,98,paletteId==i?CYAN:BORDER);
      text(X+42,y+13,WaterfallPalette::name(i),3,paletteId==i?CYAN:WHITE);text(X+194,y+17,WaterfallPalette::description(i),2,MUTED);
      gradient(X+42,y+49,620,30,i);if(paletteId==i)rect(X+25,y+1,3,96,CYAN);
    }
    text(X+24,Y+557,"BLACK: quiet   BLUE: weak   BRIGHT: strong",2,MUTED);return;
  }
  text(X+24,Y+22,(!Sources::rtl(cfg.source)||Sources::sweeping(cfg))?"COLOR LEVELS":"LEVELS + DUTY",3);
  text(X+24,Y+96,"BLACK BELOW  "+String(floorDb)+" dBFS",2);button(X+24,Y+130,148,58,"-5");button(X+188,Y+130,148,58,"+5");button(X+380,Y+130,300,58,"AUTO LEVEL");
  text(X+24,Y+220,"BRIGHT AT "+String(floorDb+rangeDb)+" dBFS / "+String(rangeDb)+" dB RANGE",2);button(X+24,Y+254,148,58,"-5");button(X+188,Y+254,148,58,"+5");button(X+380,Y+254,300,58,"RESET LEVELS");
  if(Sources::sweeping(cfg)){text(X+24,Y+350,"Sequential sweep / not continuous coverage",2,MUTED);text(X+24,Y+398,"Short bursts may fall between visits.",2,CYAN);text(X+24,Y+446,"Duty cycle is not available while sweeping.",2,MUTED);text(X+24,Y+520,"AUTO LEVEL fits colors once. No smoothing.",2,MUTED);return;}
  if(!Sources::rtl(cfg.source)){text(X+24,Y+350,"COVERAGE counts analyzed I/Q samples.",2,MUTED);text(X+24,Y+398,"COVERAGE shows how much is analyzed.",2,CYAN);text(X+24,Y+446,"Continuous duty cycle is not available.",2,MUTED);text(X+24,Y+520,"AUTO LEVEL fits colors once. No smoothing.",2,MUTED);return;}
  text(X+24,Y+344,"DUTY THRESHOLD  "+String(cfg.threshold)+" dBFS",2);button(X+24,Y+378,148,58,"-5");button(X+188,Y+378,148,58,"+5");
  text(X+24,Y+474,"Duty: FFT windows above threshold in",2,MUTED);text(X+24,Y+506,"center +/-5 kHz, over up to 5 seconds.",2,MUTED);text(X+24,Y+546,"AUTO LEVEL fits colors once. No smoothing.",2,MUTED);
}
void drawSidebar(const String &status,bool live,bool gaps){
  int back=P4Display::back;if(!sideDirty[back]&&sideStatus[back]==status)return;
  listenPanelState[back]="";rect(0,0,SIDE,H,BG);rect(254,0,2,H,BORDER);
  // Pixel masthead and a real receiver-state indicator.
  for(int i=0;i<5;++i)rect(15+i*5,20-abs(2-i)*3,3,9+abs(2-i)*6,CYAN);
  frame(8,6,240,70,BORDER);text(48,16,"RF SCOPE",3,WHITE);
  centerText(8,50,240,!net.enabled?"WI-FI OFF":net.hostAP?(net.ap?"AP "+String(net.apIp):"AP STARTING..."):net.connected?String(net.ip):"WI-FI CONNECTING",2,net.connected||net.ap?CYAN:MUTED);
  rect(12,82,232,136,PANEL);frame(12,82,232,136,BORDER);corners(12,82,232,136,CYAN);
  text(24,93,"CENTER",2,MUTED);text(190,93,"MHz",2,MUTED);
  text(22,123,mhz(cfg.center),3,WHITE);
  button(20,166,44,40,"-");button(70,166,116,40,steps[stepIndex]<1000000?String(steps[stepIndex]/1000)+" kHz":String(steps[stepIndex]/1000000)+" MHz");button(192,166,44,40,"+");
  text(16,232,"BANDWIDTH",2,MUTED);
  button(12,250,232,48,bandwidth()+(Sources::sweeping(cfg)?" SWEEP":"  >"));
  text(16,320,"RF GAIN",2,MUTED);text(124,320,cfg.gain<0?"AUTO":(!Sources::rtl(cfg.source)?String(cfg.gain)+(cfg.source==3?" %":" IDX"):String(cfg.gain/10.0f,1)+" dB"),2,WHITE);
  button(12,348,76,44,"-");button(96,348,64,44,"AUTO",cfg.gain<0);button(168,348,76,44,"+");
  if(cfg.source!=1&&cfg.source!=3){frame(12,314,232,24);text(230,320,">",2,CYAN);}
  text(16,412,"FFT POINTS",2,MUTED);button(12,430,232,48,String(cfg.fftSize)+"  >");
  text(16,500,"HISTORY / SPEED",2,MUTED);button(12,518,232,48,String(historySeconds)+" seconds  >");
  button(12,582,232,52,"LISTEN",listenPanelOpen);
  button(12,650,112,50,"LEVELS");button(132,650,112,50,paused?"RESUME":"PAUSE",paused);
  sideDirty[back]=false;sideStatus[back]=status;
}
const char *listenModeName(LocalListen::Mode mode){switch(mode){case LocalListen::AM:return "AM";case LocalListen::FM:return "FM";case LocalListen::WFM:return "WFM";case LocalListen::LSB:return "LSB";case LocalListen::USB:return "USB";}return "AM";}
void showListenPanel(bool open){
  // Stop and mute before expanding the plots; reopening never resumes audio.
  if(!open){auto audio=LocalListen::settings();if(!audio.browser){audio.enabled=false;LocalListen::configure(audio);}}
  listenPanelOpen=open;dirty=true;for(auto &cached:listenPanelState)cached="";for(auto &flag:sideDirty)flag=true;
}
void setLocalListen(LocalListen::Settings settings){
  settings.browser=false;
  if(!listenPanelOpen)settings.enabled=false;
  if(!settings.frequencyHz)settings.frequencyHz=cfg.center;
  settings.volume=std::clamp(settings.volume,0,100);settings.squelch=std::clamp(settings.squelch,-100,0);
  const auto previous=LocalListen::settings();
  const bool startWfm=Sources::rtl(cfg.source)&&settings.mode==LocalListen::WFM&&(previous.mode!=LocalListen::WFM||(settings.enabled&&!previous.enabled));
  if(startWfm){settings.frequencyHz=cfg.center;if(cfg.span!=200000){cfg.span=200000;changed();LocalListen::sync(cfg,paused,VideoRemote::displayRemote());}}
  else if(settings.enabled&&Sources::rtl(cfg.source)&&Sources::rate(cfg)>256000){
    cfg.center=Sources::tune(cfg.source,settings.frequencyHz);cfg.span=200000;changed();
    LocalListen::sync(cfg,paused,VideoRemote::displayRemote());
  }
  LocalListen::configure(settings);dirty=true;
}
void drawListenPanel(){
  if(!listenPanelOpen)return;const auto audio=LocalListen::settings();const auto status=LocalListen::status();
  String signature=String(audio.enabled)+":"+int(audio.mode)+":"+audio.volume+":"+audio.squelch+":"+mhz(audio.frequencyHz?audio.frequencyHz:cfg.center)+":"+status.ready+":"+modal;
  // Rejected starts retain concise feedback. Inactive-only reason tracking
  // refreshes all buffers on failure without repainting for live squelch flips.
  if(!audio.enabled)signature+=":"+String(cfg.source)+":"+status.available+":"+String(status.reason);
  const int X=SIDE+12,back=P4Display::back;auto &cached=listenPanelState[back];
  if(cached!=signature){cached=signature;
  rect(SIDE,0,LISTEN_WIDTH,H,PANEL);rect(SIDE,0,2,H,BORDER);rect(SIDE+LISTEN_WIDTH-2,0,2,H,BORDER);
  text(X,14,"LISTEN",2,CYAN);rect(X,41,200,1,BORDER);button(SIDE+170,52,42,32,"X");
  rect(X,66,7,7,status.ready?CYAN:audio.enabled?AMBER:MUTED);
  text(X+16,61,!audio.enabled?"OFF":status.ready?"LIVE":"WAIT",2,status.ready?CYAN:MUTED);
  constexpr uint16_t offBg=0x2082,offBorder=0xa9e8,offText=0xfe18,onBg=0x2901;
  rect(X,121,200,46,audio.enabled?onBg:offBg);frame(X,121,200,46,audio.enabled?AMBER:offBorder);
  if(audio.enabled)rect(X+1,122,3,44,AMBER);
  centerText(X,136,200,audio.enabled?"ENABLED":"ENABLE",2,audio.enabled?AMBER:offText);
  text(X,187,"CARRIER / MHz",2,MUTED);button(X,209,200,44,mhz(audio.frequencyHz?audio.frequencyHz:cfg.center),false);
  text(X,279,"MODE",2,MUTED);
  button(X,299,96,42,"AM",audio.mode==LocalListen::AM);button(X+104,299,96,42,"FM",audio.mode==LocalListen::FM);
  button(X,349,200,42,"WFM",audio.mode==LocalListen::WFM);
  button(X,399,96,42,"LSB",audio.mode==LocalListen::LSB);button(X+104,399,96,42,"USB",audio.mode==LocalListen::USB);
  text(X,467,"VOLUME",2,MUTED);button(X,489,48,44,"-");button(X+56,489,88,44,String(audio.volume)+"%");button(X+152,489,48,44,"+");
  text(X,561,"SQUELCH / dBFS",2,MUTED);button(X,583,48,44,"-");button(X+56,583,88,44,audio.squelch<=-100?"OFF":String(audio.squelch));button(X+152,583,48,44,"+");
  listenAudioMeter.invalidate(back);
  }
  // The changing PCM region is independent of the static rail signature.
  // Every rotated framebuffer receives the sampled value once; audio changes
  // never require repainting the full panel or adding work to the DSP path.
  LocalLcdAudioMeter::Input meter;
  meter.enabled=audio.enabled;meter.available=status.available;meter.ready=status.ready;
  meter.paused=paused||status.maintenancePaused;meter.valid=status.audioLevelValid;
  meter.muted=audio.volume==0;meter.squelched=!strcmp(status.reason,"Squelched");
  meter.rmsDb=status.audioRmsDb;meter.peakDb=status.audioPeakDb;
  meter.ageMs=status.audioLevelAgeMs;meter.generation=status.generation;
  const auto &level=listenAudioMeter.update(millis(),meter);
  if(!listenAudioMeter.needsDraw(back))return;
  rect(X,638,200,77,PANEL);rect(X,639,200,1,BORDER);text(X,650,"AUDIO",2,MUTED);
  const String value=level.valid?String(level.rmsDb)+" dBFS":String("-- dBFS");
  text(X+200-int(value.length())*12,650,value,2,level.valid?CYAN:MUTED);
  rect(X,674,200,14,BG);frame(X,674,200,14,BORDER);
  for(unsigned i=0;i<LocalLcdAudioMeter::Segments;++i)rect(X+4+i*8,677,6,8,i<level.segments?SPECTRUM_BLUE:GRID);
  if(level.showPeak)rect(X+3+level.peak*8,675,2,12,AMBER);
  const char *hint=LocalLcdAudioMeter::label(level.state);bool failure=false;
  if(level.state==LocalLcdAudioMeter::State::Off){
    if(!Sources::rtl(cfg.source))hint="RTL ONLY";
    else if(!status.available||strstr(status.reason,"unavailable")||strstr(status.reason,"interrupted"))hint="NO AUDIO";
    else if(strstr(status.reason,"outside")||strstr(status.reason,"Widen capture"))hint="OUTSIDE";
    else if(strstr(status.reason,"busy"))hint="BUSY";
    else if(strstr(status.reason,"200 kHz"))hint="NARROW";
    else if(strstr(status.reason,"continuous view"))hint="NO SWEEP";
    else if(!strcmp(status.reason,"Paused"))hint="PAUSED";
    else if(strstr(status.reason,"receiver")||strstr(status.reason,"Receiver disconnected"))hint="WAIT SDR";
    failure=strcmp(hint,"OFF")!=0;
  }
  const uint16_t stateColor=level.state==LocalLcdAudioMeter::State::Off?(failure?AMBER:0xfe18):
    level.state==LocalLcdAudioMeter::State::Live?CYAN:
    level.state==LocalLcdAudioMeter::State::Wait||level.state==LocalLcdAudioMeter::State::Squelched?AMBER:MUTED;
  text(X,698,hint,2,stateColor);text(X+116,698,"PRE VOL",2,MUTED);
  listenAudioMeter.didDraw(back);
}
void drawSpectrum(bool live,bool gaps){
  const int left=plotLeft(),width=plotWidth();rect(left,0,width,TOP,BG);
  text(left+12,14,"SPECTRUM",2,WHITE);
  text(left+140,14,String(cfg.fftSize)+" / "+String(Sources::rate(cfg)/float(cfg.fftSize),0)+"Hz",2,MUTED);
  if(!listenPanelOpen){text(W-620,14,Sources::sweeping(cfg)?String(Receiver::sweepUs.load()/1000)+"ms SWP":!Sources::rtl(cfg.source)?"COV "+(live&&Receiver::coverage>=0?String(Receiver::coverage.load()/10.0f,1)+"%":"--"):"DUTY "+(live&&occTotal&&!gaps?String(100.0f*occActive/occTotal,1)+"%":"--"),2,CYAN);
    if(cfg.source==1){frame(W-628,5,176,34,BORDER);text(W-472,14,">",2,CYAN);}}
  const auto audio=LocalListen::settings();
  button(W-304,5,140,34,peakHold?"HOLD ON":"PEAK HOLD",peakHold);button(W-152,5,140,34,cfg.source==4?"RTL + HIU V2":Sources::name(cfg.source),true);
  rect(left+12,41,width-24,1,BORDER);
  constexpr int base=178,amplitude=124;
  auto plotY=[&](uint8_t value){return std::clamp(base-int((Spectrum::decode(value)-floorDb)*amplitude/rangeDb),52,base);};
  for(int k=0;k<=4;++k){int y=54+k*31;rect(left,y,width,1,GRID);}
  for(int k=1;k<8;++k)for(int y=54;y<base;y+=5)rect(left+k*width/8,y,1,2,GRID);
  for(int x=0;x<width;x+=4){int y=plotY(pooledBin(latest.bins,x,width));rect(left+x,y,1,base-y,0x08c7);}
  if(peakHold){int previous=plotY(pooledBin(heldPeak,0,width));for(int x=1;x<width;++x){int y=plotY(pooledBin(heldPeak,x,width));if(x%4<2)line(left+x-1,previous,left+x,y,0x6454);previous=y;}}
  int py=plotY(pooledBin(latest.bins,0,width));
  for(int x=1;x<width;++x){int y=plotY(pooledBin(latest.bins,x,width));line(left+x-1,py,left+x,y,SPECTRUM_BLUE);py=y;}
  if(Sources::rtl(cfg.source)&&!Sources::sweeping(cfg)){int threshold=std::clamp(base-int((cfg.threshold-floorDb)*amplitude/rangeDb),52,base);
    for(int x=left;x<W;x+=12)rect(x,threshold,4,1,MUTED);
    int center=left+width/2,halfWindow=std::max(2,int(5000.0f*width/cfg.span));
    for(int edge:{center-halfWindow,center+halfWindow})if(edge>=left&&edge<W)for(int y=56;y<base;y+=12)rect(edge,y,1,3,0x2350);
  }
  int center=left+width/2;for(int i=0;i<5;++i)rect(center-i,46+i,2*i+1,1,CYAN);
  for(int k=0;k<=4;++k){int y=std::clamp(54+k*31-7,54,base-14);String label=String(floorDb+rangeDb-k*rangeDb/4);
    rect(left+6,y-1,label.length()*12+4,16,BG);text(left+8,y,label,2,MUTED);}
  for(int k=0;k<=32;++k){int x=std::min(W-1,left+k*width/32);rect(x,183,1,k%8==0?8:k%4==0?6:3,k==16?CYAN:MUTED);}
  for(int k=0;k<=4;++k){int64_t frequency=int64_t(cfg.center)-cfg.span/2+int64_t(cfg.span)*k/4;String label=mhz(frequency,cfg.span<=100000?4:3);
    int x=std::clamp(left+k*width/4-int(label.length())*6,left+8,W-int(label.length())*12-8);text(x,196,label,2,k==2?WHITE:MUTED);}
  if(audio.enabled||listenPanelOpen){const int channelX=left+int((double(audio.frequencyHz?audio.frequencyHz:cfg.center)-double(cfg.center)+cfg.span/2)*width/cfg.span);
    if(channelX>=left&&channelX<W)for(int y=58;y<base;y+=8)rect(channelX,y,1,4,AMBER);}
  text(left+12,222,"WATERFALL",2,WHITE);text(left+148,222,String(historySeconds)+"s",2,MUTED);
  text(left+220,222,"PEAK "+(numericPeak.valid?String(numericPeak.value,1):String("--"))+" dBFS",2,MUTED);
  const String measurement=Sources::sweeping(cfg)?"SWEEP / NO DUTY":!Sources::rtl(cfg.source)?"SAMPLED / NO DUTY":listenPanelOpen?"DUTY "+(live&&occTotal&&!gaps?String(100.0f*occActive/occTotal,1)+"%":"--"):sourceFallback?"USB OFF / NOOELEC":"CENTER +/-5kHz DUTY";
  text(W-int(measurement.length())*12-12,222,measurement,2,sourceFallback?AMBER:CYAN);
}
int listenCarrierColumn(){const auto audio=LocalListen::settings();if(!audio.enabled&&!listenPanelOpen)return -1;
  const double delta=double(audio.frequencyHz?audio.frequencyHz:cfg.center)-double(cfg.center);
  const int x=int((delta+cfg.span/2)*plotWidth()/cfg.span);return x>=0&&x<plotWidth()?x:-1;
}
void drawListenMarker(){const int column=listenCarrierColumn();if(column<0)return;const int x=plotLeft()+column;
  // Edge ticks mark the selected channel without drawing over RF history.
  for(int i=0;i<5;++i){int a=std::max(plotLeft(),x-i),b=std::min(W-1,x+i);rect(a,TOP+1+i,b-a+1,1,AMBER);rect(a,TOP+RING-2-i,b-a+1,1,AMBER);}
}
void drawFooter(bool live,bool gaps){
  const int left=plotLeft(),width=plotWidth();rect(left,TOP+RING,width,H-TOP-RING,BG);rect(left,TOP+RING,width,1,BORDER);
  rect(left+12,701,7,7,paused?MUTED:gaps?AMBER:live?CYAN:MUTED);
  text(left+28,697,paused?"PAUSED":gaps?"GAPS":live?(Sources::sweeping(cfg)?"SWEEP":"LIVE"):"WAIT",2,gaps?AMBER:WHITE);
  text(left+104,697,String(fps,0)+" FPS",2,MUTED);text(left+206,697,String(Sources::rate(cfg)/1e6,3)+" MS/s",2,MUTED);
  const int legendWidth=colorScaleWidth(),legendX=colorScaleLeft();
  frame(legendX-6,692,legendWidth+12,27,BORDER);
  text(legendX-58,697,String(floorDb),2,MUTED);gradient(legendX,698,legendWidth,8,paletteId);
  text(legendX,709,"WEAK",1,MUTED);text(W-150,709,"STRONG",1,MUTED);
  text(W-102,697,String(floorDb+rangeDb),2,WHITE);text(W-56,704,"dBFS",1,MUTED);
}
void render(){
  P4Display::acquireBackBuffer();fb=P4Display::buffers[P4Display::back];
  if(CaptureMaintenance::uploading()){
    rect(0,0,W,H,BG);for(auto &flag:sideDirty)flag=true;drawSidebar("UPDATE",false,false);
    frame(SIDE+96,210,PLOT-192,258,BORDER);corners(SIDE+96,210,PLOT-192,258,CYAN);
    centerText(SIDE,250,PLOT,"FIRMWARE UPDATE",3,CYAN);centerText(SIDE,320,PLOT,"WEB TRANSFER IN PROGRESS",2,WHITE);
    centerText(SIDE,370,PLOT,"Keep power connected",2,MUTED);centerText(SIDE,416,PLOT,"Cancel / retry in browser",2,MUTED);
    P4Display::present(P4Display::buffers[P4Display::back]);P4Display::advanceBack();++frames;dirty=false;uploadNoticeRendered=true;return;
  }
  historyCopy(head,TOP,RING);const int left=plotLeft(),width=plotWidth();
  bool live=Receiver::state==2&&lastRow&&millis()-lastRow<(Sources::sweeping(cfg)?10000u:600u);
  bool gaps=gapAt&&millis()-gapAt<5000;
  String status=CaptureMaintenance::active()?"SETTINGS":paused?"PAUSED":Receiver::state==1?"TUNING":live?(gaps?"GAPS":"LIVE"):Receiver::state<0?"ERROR":"WAIT";
  drawSidebar(status,live,gaps);drawSpectrum(live,gaps);drawFooter(live,gaps);drawListenPanel();
  for(int k=1;k<=3;++k){int y=TOP+k*RING/4;rect(left+8,y-2,66,21,BG);text(left+12,y,String(historySeconds*k/4.0f,1)+"s",2,MUTED);rect(left,y,5,1,CYAN);rect(W-5,y,5,1,CYAN);}
  corners(left,TOP,width,RING,0x2350);drawListenMarker();
  if(!live&&!paused&&!CaptureMaintenance::active()){const int boxWidth=std::min(488,width-32),x=left+(width-boxWidth)/2;rect(x,TOP+125,boxWidth,84,BG);frame(x,TOP+125,boxWidth,84,BORDER);int rx=Receiver::state.load();text(x+24,TOP+145,rx==1?"TUNING RECEIVER":rx<0?"RECOVERING SDR":"WAITING FOR USB SAMPLES",2);text(x+24,TOP+177,rx==1?"Applying receiver settings":rx<0?"Retrying acquisition automatically":"Check SDR power and data connection",2,MUTED);}
  if(modal)drawModal();
  P4Display::present(P4Display::buffers[P4Display::back]);VideoRemote::capture(fb);P4Display::advanceBack();++frames;dirty=false;
}
void remoteNotice(uint16_t *pixels){
  auto *previous=fb;fb=pixels;rect(0,0,W,H,BG);
  frame(96,178,1088,350,BORDER);corners(96,178,1088,350,CYAN);
  auto centered=[](int y,const String &message,int scale,uint16_t color){text((W-int(message.length())*6*scale)/2,y,message,scale,color);};
  centered(222,"RF SCOPE / REMOTE SESSION",2,CYAN);
  centered(286,"IN USE BY REMOTE VIEWER",4,WHITE);
  centered(366,"TAP ANYWHERE TO DISCONNECT",3,CYAN);
  centered(440,"Local controls return after you tap",2,MUTED);
  centered(480,(WebRemote::hasViewer()||VideoRemote::lcdMode()==VideoRemote::LcdMode::Standby)?"Display will sleep; touch still works":"Radio sampling continues in the remote viewer",2,MUTED);
  fb=previous;
}
void updateNotice(uint16_t *pixels){
  auto *previous=fb;fb=pixels;rect(0,0,W,H,BG);
  frame(96,178,1088,350,BORDER);corners(96,178,1088,350,CYAN);
  centerText(0,236,W,"FIRMWARE UPDATE",4,CYAN);centerText(0,330,W,"Keep power connected",3,WHITE);
  centerText(0,414,W,"Display entering standby",2,MUTED);centerText(0,466,W,"Cancel / retry in browser",2,MUTED);
  fb=previous;
}
bool exclusiveDisplayTick(uint32_t now){
  if(CaptureMaintenance::uploading())return true;
  static uint32_t enteredAt=0,retryAt=0;static bool failed=false,blankFailed=false,pendingCaptureHold=false,previousViewer=false;
  if(pendingCaptureHold){if(!VideoRemote::beginDisplayChange())return true;VideoRemote::finishDisplayChange();pendingCaptureHold=false;}
  static auto previousMode=VideoRemote::LcdMode::Mirror;
  const bool videoViewer=VideoRemote::hasViewer(),rawViewer=WebRemote::hasViewer();
  const auto mode=rawViewer?VideoRemote::LcdMode::Standby:VideoRemote::lcdMode();
  const bool viewer=videoViewer||rawViewer;
  const bool wanted=viewer&&mode!=VideoRemote::LcdMode::Mirror;
  if(!wanted&&!P4Display::remoteActive()&&(failed||blankFailed)){
    VideoRemote::reportDisplayState(false,false,false);failed=false;blankFailed=false;
  }
  if(!viewer&&previousViewer){failed=false;blankFailed=false;}previousViewer=viewer;
  if(mode!=previousMode){failed=false;blankFailed=false;enteredAt=now;previousMode=mode;}
  const bool change=wanted!=P4Display::remoteActive()||
    (wanted&&mode==VideoRemote::LcdMode::Notice&&P4Display::remoteBlank())||
    (wanted&&P4Display::remoteActive()&&P4Display::remoteForVideo()!=videoViewer);
  if(change){
    if(failed&&uint32_t(now-retryAt)<1000)return false;
    if(!VideoRemote::beginDisplayChange()){pendingCaptureHold=true;return true;}
    bool ok=true;
    if(wanted&&P4Display::remoteActive()&&!(mode==VideoRemote::LcdMode::Notice&&P4Display::remoteBlank())){
      ok=P4Display::setRemoteRendering(videoViewer);
    }else{
      if(P4Display::remoteActive())ok=P4Display::exitRemote();
      if(ok&&wanted){P4Display::setBrightness(100);ok=P4Display::enterRemote(remoteNotice,videoViewer);enteredAt=millis();}
    }
    failed=!ok;retryAt=millis();
    for(auto &flag:sideDirty)flag=true;dirty=true;lastRender=0;
    if(!P4Display::remoteActive()){screenDimmed=false;lastPhysicalTouch=millis();P4Display::setBrightness(100);}
    // A raw session keeps one snapshot while physical buffers are retired.
    // Debug screenshots and future transitions must never retain a freed FB.
    fb=P4Display::buffers[P4Display::back];
    VideoRemote::reportDisplayState(P4Display::remoteActive(),P4Display::remoteBlank(),failed);
    VideoRemote::finishDisplayChange();
    Serial.printf("REMOTE LCD: mode=%d active=%d blank=%d result=%d\n",int(mode),P4Display::remoteActive(),P4Display::remoteBlank(),ok);
  }
  if(wanted&&mode==VideoRemote::LcdMode::Standby&&P4Display::remoteActive()&&
     (!P4Display::updateStandbyReady()||(videoViewer&&!P4Display::remoteOffscreen()))&&uint32_t(millis()-enteredAt)>=3000&&
     (!blankFailed||uint32_t(millis()-retryAt)>=1000)){
    if(!VideoRemote::beginDisplayChange()){pendingCaptureHold=true;return true;}
    blankFailed=!P4Display::blankRemote();retryAt=millis();
    fb=P4Display::buffers[P4Display::back];for(auto &flag:sideDirty)flag=true;
    VideoRemote::reportDisplayState(P4Display::remoteActive(),P4Display::remoteBlank(),blankFailed);
    VideoRemote::finishDisplayChange();dirty=true;
    Serial.printf("REMOTE LCD: standby=%d result=%d\n",P4Display::remoteBlank(),!blankFailed);
  }
  return false;
}
bool inside(int x,int y,int bx,int by,int w,int h){return x>=bx&&x<bx+w&&y>=by&&y<by+h;}
void tap(int x,int y){dirty=true;lastInteraction=millis();
  if(CaptureMaintenance::uploading())return;
  if(modal){int a=x-400,b=y-62;
    if(inside(a,b,578,14,122,44)){modal=modal==8?13:0;return;}
    if(modal==7){
      if(inside(a,b,24,158,656,76)){wifiPasswordEdited=false;sendWifi(true,true);modal=12;}
      else if(inside(a,b,24,296,656,76)){
        wifiSSID=net.savedSsid;wifiPassword="";wifiPasswordEdited=false;wifiError="";scanPage=0;
        WebRemote::WifiConfig c;c.enabled=true;snprintf(c.ssid,sizeof(c.ssid),"%s",wifiSSID.c_str());
        if(!WebRemote::configureWifi(c))wifiError="Network is busy. Try again.";modal=13;
      }else if(inside(a,b,24,464,312,52)){sendWifi(false);}
      return;
    }
    if(modal==12){if(inside(a,b,24,422,312,52))sendWifi(true,true);else if(inside(a,b,360,422,320,52))modal=7;return;}
    if(modal==13){
      if(inside(a,b,24,126,656,48)){wifiField=0;wifiEdit=wifiSSID;keyMode=0;modal=8;}
      else if(inside(a,b,24,184,656,48)){wifiField=1;wifiEdit="";keyMode=0;modal=8;}
      else if(inside(a,b,24,248,208,52))sendWifi(true);
      else if(inside(a,b,248,248,208,52)){WebRemote::requestScan();wifiError="";}
      else if(inside(a,b,472,248,208,52))modal=7;
      else if(inside(a,b,24,514,380,40))scanPage=1-scanPage;
      else for(int i=0;i<3;++i)if(inside(a,b,24,362+i*48,380,42)&&scanPage*3+i<net.scanCount){
        wifiSSID=net.networks[scanPage*3+i];wifiPassword="";
        // Reselecting the saved network must not replace its password with an
        // empty string. The network task retains it unless explicitly edited.
        wifiPasswordEdited=wifiSSID!=net.savedSsid;
        wifiError=wifiPasswordEdited?"Enter the network password, then connect.":"";
      }
      return;
    }
    if(modal==8){auto keys=keyboardKeys();for(int i=0;i<40;++i)if(inside(a,b,24+i%10*66,164+i/10*68,58,58)&&wifiEdit.length()<unsigned(wifiField?63:32)){wifiEdit+=keys[i];return;}
      if(inside(a,b,24,448,148,52))keyMode=keyMode==1?0:1;
      if(inside(a,b,188,448,148,52))keyMode=keyMode==2?0:2;
      if(inside(a,b,352,448,156,52)&&wifiEdit.length()<unsigned(wifiField?63:32))wifiEdit+=' ';
      if(inside(a,b,524,448,156,52)&&wifiEdit.length())wifiEdit.remove(wifiEdit.length()-1);
      if(inside(a,b,24,520,312,52))modal=13;
      if(inside(a,b,352,520,328,52)){if(wifiField){wifiPassword=wifiEdit;wifiPasswordEdited=true;}else wifiSSID=wifiEdit;wifiEdit="";wifiError="";modal=13;}return;
    }
    if(modal==9){for(int i=0;i<5;++i)if(inside(a,b,24,100+i*80,656,66)){selectSource(i);modal=0;}return;}
    if(modal==11){
      if(inside(a,b,24,184,208,52))gainStep(-1);
      else if(inside(a,b,248,184,208,52)){cfg.gain=-1;changed();}
      else if(inside(a,b,472,184,208,52))gainStep(1);
      else if(Sources::rtl(cfg.source)&&cfg.gain>=0){if(inside(a,b,24,320,312,52)){cfg.ifGain=163;changed();}else if(inside(a,b,352,320,328,52)){cfg.ifGain=265;changed();}else if(inside(a,b,24,408,656,52)){cfg.rtlAgc=!cfg.rtlAgc;changed();}}return;
    }
    if(modal==10){const uint32_t widths[]={1000000,10000000,20000000,60000000};for(int i=0;i<4;++i)if(inside(a,b,24,216+i*72,656,60)){cfg.span=widths[i];changed();modal=0;}return;}
    if(modal==1){
      for(int i=0;i<12;++i)if(inside(a,b,24+(i%3)*224,160+(i/3)*80,208,68)){const char *keys[]={"1","2","3","4","5","6","7","8","9",".","0","DEL"};if(i==11){if(input.length())input.remove(input.length()-1);}else if(input.length()<11&&(i!=9||input.indexOf('.')<0))input+=keys[i];error="";return;}
      if(inside(a,b,24,500,208,68)){input="";error="";}
      if(inside(a,b,248,500,432,68)){double value=input.toDouble();if(Sources::validCenter(cfg.source,uint64_t(llround(value*1e6)))){tune(llround(value*1e6));modal=0;}else error=cfg.source==4?"Enter 0.000300 to 65 MHz":cfg.source==3?"Enter 2130-2730 or 4790-5990 MHz":cfg.source==2?"Enter 100-2700 MHz":!Sources::rtl(cfg.source)?"Enter 1850 to 2750 MHz":"Enter 24 to 1765 MHz";}return;
    }
    if(modal==14&&Sources::rtl(cfg.source)){
      const uint32_t widths[]={5000000,10000000,30000000};
      for(int i=0;i<3;++i)if(inside(a,b,24+(i%2)*336,160+(i/2)*90,320,66)){cfg.span=widths[i];changed();modal=0;return;}
      if(inside(a,b,24,340,656,66)){cfg.span=1600000;changed();modal=0;}return;
    }
    if(modal==14){
      for(int i=0;i<5;i++)if(inside(a,b,24+(i%2)*336,145+(i/2)*75,320,60)){cfg.span=c5sweeps[i];if(i==4)cfg.center=5390000000ULL;changed();modal=0;return;}
      if(inside(a,b,360,295,320,60)){cfg.span=40000000;changed();modal=0;}
      else if(inside(a,b,24,385,320,60)){cfg.center=2430000000ULL;cfg.span=600000000;changed();modal=0;}
      else if(inside(a,b,360,385,320,60)){cfg.center=5390000000ULL;cfg.span=1200000000;changed();modal=0;}return;
    }
    if(modal==2){if(Sources::rtl(cfg.source)&&inside(a,b,360,445,320,60)){modal=14;return;}if(cfg.source==3&&inside(a,b,360,315,320,66)){modal=14;return;}if(cfg.source==3&&inside(a,b,24,425,312,66)){tune(2442000000LL);modal=0;return;}if(cfg.source==3&&inside(a,b,352,425,328,66)){tune(5800000000LL);modal=0;return;}for(int i=0;i<(cfg.source==3?5:cfg.source==2?3:Sources::rtl(cfg.source)?9:7);++i)if(inside(a,b,24+(i%2)*336,145+(i/2)*(Sources::rtl(cfg.source)?75:85),320,66)){cfg.span=cfg.source==3?c5spans[i]:cfg.source==1?s3spans[i]:spans[i];changed();modal=0;}return;}
    if(modal==3){const int sizes[]={256,512,1024,2048,4096};for(int i=0;i<(!Sources::rtl(cfg.source)?4:5);++i)if(inside(a,b,24,90+i*78,656,62)){cfg.fftSize=sizes[i];changed();modal=0;}return;}
    if(modal==6){for(int i=0;i<4;++i)if(inside(a,b,24,88+i*112,656,98)){paletteId=i;recolor();save();}return;}
    if(modal==4){const int seconds[]={5,10,20,40};for(int i=0;i<4;++i)if(inside(a,b,24,140+i*85,656,66)){historySeconds=seconds[i];clearHistory();save();modal=0;}return;}
    bool colors=false;
    if(inside(a,b,24,130,148,58)){floorDb=std::max(-115,floorDb-5);colors=true;}if(inside(a,b,188,130,148,58)){floorDb=std::min(-20,floorDb+5);colors=true;}
    if(inside(a,b,380,130,300,58))autoLevel();
    if(inside(a,b,24,254,148,58)){rangeDb=std::max(20,rangeDb-5);colors=true;}if(inside(a,b,188,254,148,58)){rangeDb=std::min(100,rangeDb+5);colors=true;}
    if(inside(a,b,380,254,300,58)){floorDb=-75;rangeDb=45;colors=true;}
    if(colors){recolor();save();}
    if(!Sources::rtl(cfg.source)||Sources::sweeping(cfg))return;
    if(inside(a,b,24,378,148,58)){cfg.threshold=std::max(-110,cfg.threshold-5);changed();}if(inside(a,b,188,378,148,58)){cfg.threshold=std::min(-5,cfg.threshold+5);changed();}return;
  }
  if(inside(x,y,colorScaleLeft()-6,TOP+RING,colorScaleWidth()+12,H-TOP-RING)){modal=6;return;}
  if(listenPanelOpen&&x>=SIDE&&x<plotLeft()&&y>=44){
    auto audio=LocalListen::settings();const int a=x-SIDE-12;
    if(inside(x,y,SIDE+170,52,42,32)){showListenPanel(false);return;}
    if(inside(a,y,0,121,200,46))audio.enabled=!audio.enabled;
    else if(inside(a,y,0,209,200,44))audio.frequencyHz=cfg.center;
    else if(inside(a,y,0,299,96,42))audio.mode=LocalListen::AM;
    else if(inside(a,y,104,299,96,42))audio.mode=LocalListen::FM;
    else if(inside(a,y,0,349,200,42))audio.mode=LocalListen::WFM;
    else if(inside(a,y,0,399,96,42))audio.mode=LocalListen::LSB;
    else if(inside(a,y,104,399,96,42))audio.mode=LocalListen::USB;
    else if(inside(a,y,0,489,48,44))audio.volume=std::max(0,audio.volume-(audio.volume<=10?1:5));
    else if(inside(a,y,152,489,48,44))audio.volume=std::min(100,audio.volume+(audio.volume<10?1:5));
    else if(inside(a,y,56,489,88,44))audio.volume=0;
    else if(inside(a,y,0,583,48,44))audio.squelch=std::max(-100,audio.squelch-5);
    else if(inside(a,y,152,583,48,44))audio.squelch=std::min(0,audio.squelch+5);
    else if(inside(a,y,56,583,88,44))audio.squelch=-100;
    else return;
    setLocalListen(audio);return;
  }
  if(x<SIDE){
    if(inside(x,y,8,6,240,70))openWifi();
    else if(inside(x,y,12,108,232,48)){modal=1;input="";error="";}
    else if(inside(x,y,12,166,52,44))tune(int64_t(cfg.center)-steps[stepIndex]);
    else if(inside(x,y,70,166,116,44)){stepIndex=cfg.source==3?(stepIndex>=4?2:stepIndex+1):(stepIndex+1)%(!Sources::rtl(cfg.source)?5:4);save();}
    else if(inside(x,y,192,166,52,44))tune(int64_t(cfg.center)+steps[stepIndex]);
    else if(inside(x,y,12,250,232,48))modal=2;
    else if(cfg.source!=1&&cfg.source!=3&&inside(x,y,12,310,232,34))modal=11;
    else if(inside(x,y,12,348,76,44))gainStep(-1);
    else if(inside(x,y,96,348,64,44)){cfg.gain=-1;changed();}
    else if(inside(x,y,168,348,76,44))gainStep(1);
    else if(inside(x,y,12,430,232,48))modal=3;
    else if(inside(x,y,12,518,232,48))modal=4;
    else if(inside(x,y,12,582,232,52)){showListenPanel(!listenPanelOpen);return;}
    else if(inside(x,y,12,650,112,50))modal=5;
    else if(inside(x,y,132,650,112,50)){paused=!paused;++stateVersion;if(!paused)clear();}
  }else if(inside(x,y,W-152,0,152,44)){modal=9;}else if(inside(x,y,W-304,0,140,44)){peakHold=!peakHold;++holdRevision;memcpy(heldPeak,latest.bins,PLOT);save();}
  else if(!listenPanelOpen&&cfg.source==1&&inside(x,y,W-628,0,176,44))modal=10;
  else if(x>=plotLeft()&&((y>=48&&y<=210)||(listenPanelOpen&&y>=TOP&&y<TOP+RING))){auto hz=int64_t(cfg.center)+llround((double(x-plotLeft())/plotWidth()-0.5)*cfg.span);
    if(listenPanelOpen){auto audio=LocalListen::settings();
      if(audio.mode==LocalListen::WFM&&Sources::rtl(cfg.source)){
        // WFM fills its 200 kHz capture. Move the capture to the selected RF
        // rather than clamping every touch back to the existing center.
        tune(hz);audio.frequencyHz=cfg.center;
        LocalListen::sync(cfg,paused,VideoRemote::displayRemote());
      }else{
        const int64_t half=LocalDemod::rfHalfWidth(audio.mode);
        const int64_t low=std::max<int64_t>(Sources::low(cfg.source),int64_t(cfg.center)-cfg.span/2+half);
        const int64_t high=std::min<int64_t>(Sources::high(cfg.source),int64_t(cfg.center)+cfg.span/2-half);
        audio.frequencyHz=Sources::tune(cfg.source,low<=high?std::clamp<int64_t>(hz,low,high):int64_t(cfg.center));
      }
      setLocalListen(audio);}
    else{if(Sources::sweeping(cfg))cfg.span=!Sources::rtl(cfg.source)?40000000:1600000;tune(hz);}}

}
void diagnostics(){LocalListen::diagnostics();VideoRemote::diagnostics();Serial.printf("SOURCE %s coverage=%d/1000 sweepUs=%lu\n",Sources::name(cfg.source),Receiver::coverage.load(),(unsigned long)Receiver::sweepUs.load());Serial.printf("RX state=%d center=%llu span=%lu gain=%d rate=%lu FFTsize=%d history=%ds palette=%d hold=%d historyRows=%d applied=%lu rev=%lu FPS=%.1f FFT=%lu bytes=%lu dropped=%llu queueDrops=%lu rowAge=%lu heap=%u psram=%u floor=%d range=%d threshold=%d paused=%d modal=%d\n",Receiver::state.load(),(unsigned long long)cfg.center,(unsigned long)cfg.span,Receiver::actualGain.load(),(unsigned long)Receiver::actualRate.load(),cfg.fftSize,historySeconds,paletteId,int(peakHold),filled,(unsigned long)Receiver::configApplied.load(),(unsigned long)cfg.revision,fps,(unsigned long)Receiver::ffts.load(),(unsigned long)Receiver::bytes.load(),latest.dropped,(unsigned long)Receiver::queueDrops.load(),lastRow?(unsigned long)(millis()-lastRow):0,ESP.getFreeHeap(),ESP.getFreePsram(),floorDb,rangeDb,cfg.threshold,int(paused),modal);}
void probe(){
  char bins[PLOT*2+1];const char hex[]="0123456789abcdef";WaterfallLevels::Histogram levels;
  for(int i=0;i<PLOT;++i){auto value=latest.bins[i];levels.add(value);bins[i*2]=hex[value>>4];bins[i*2+1]=hex[value&15];}bins[PLOT*2]=0;
  Serial.printf("BINS center=%llu span=%lu fft=%d floor=%d range=%d noise=%.1f high=%.1f peak=%.1f data=%s\n",(unsigned long long)cfg.center,(unsigned long)cfg.span,cfg.fftSize,floorDb,rangeDb,levels.percentile(200),levels.percentile(995),latest.peak,bins);
}
void checkPixels(){
  if(P4Display::remoteActive()&&!P4Display::remoteOffscreen()){Serial.println("PIXELS: reclaim local control before checking LCD pixels");return;}
  if(modal){Serial.println("PIXELS: close settings first");return;}render();uint32_t checked=0,mismatch=0;
  // Compare the actual rotated framebuffer with the intensity lookup, excluding
  // only rulers, borders, and gap markers. Any blended edge fails this check.
  for(int y=2;y<RING-2;++y){int row=(head+y)%RING;for(int x=80;x<plotWidth()-2;++x){
    if(y%(RING/4)==0&&x>=plotWidth()-5)continue; // right-edge time ruler ticks
    const int marker=listenCarrierColumn();if(marker>=0&&((y<=6||y>=RING-7)&&abs(x-marker)<=5))continue;
    uint16_t expected=palette[pooledBin(rawHistory+row*PLOT,x,plotWidth())];
    uint16_t actual=fb[(W-1-plotLeft()-x)*720+TOP+y];++checked;if(actual!=expected)++mismatch;
  }}
  Serial.printf("PIXELS checked=%lu mismatch=%lu scale=1 smoothing=0\n",(unsigned long)checked,(unsigned long)mismatch);
}
void sendFrame(bool fast,int step){
  if(!fb){Serial.println("SNAPSHOT: no framebuffer retained in standby");return;}
  if(fast){Serial.println("SNAPSHOT BAUD 921600");Serial.flush();delay(150);Serial.updateBaudRate(921600);delay(20);}
  Serial.printf("FRAME RGB565 %d %d %d\n",W/step,H/step,W*H*2/(step*step));Serial.flush();
  uint16_t row[W];uint32_t hash=2166136261u;
  for(int y=0;y<H;y+=step){for(int x=0;x<W;x+=step)row[x/step]=fb[(W-1-x)*720+y];
    auto bytes=reinterpret_cast<uint8_t*>(row);for(int i=0;i<W*2/step;++i)hash=(hash^bytes[i])*16777619u;
    Serial.write(bytes,W*2/step);
  }
  Serial.printf("\nEND FRAME %08lx\n",(unsigned long)hash);Serial.flush();
  if(fast){delay(100);Serial.updateBaudRate(115200);}
}
void command(String s){int x,y;unsigned long value;unsigned long long frequency;
  if(s=="v"){diagnostics();P4Display::timingDiagnostics();}
  else if(s=="timing reset"){P4Display::resetTiming();Serial.println("TIMING RESET");}
  else if(s=="timing"){P4Display::timingDiagnostics();Serial.printf("CAPTURE MAINTENANCE selftest=%d gate=%d requested=%d applied=%d\n",CaptureMaintenance::selfTest(),Receiver::capturePauseSelfTest(),Receiver::capturePaused(),Receiver::capturePauseApplied());}
  else if(s=="storage")storageStatus();
  else if(s=="listen panel"){showListenPanel(!listenPanelOpen);}
  else if(s=="listen open"){showListenPanel(true);}
  else if(s=="listen close"){showListenPanel(false);}
  else if(s=="listen on"||s=="listen off"){auto a=LocalListen::settings();a.enabled=s=="listen on";setLocalListen(a);}
  else if(s.startsWith("listen mode ")){auto a=LocalListen::settings();String mode=s.substring(12);if(mode=="am")a.mode=LocalListen::AM;else if(mode=="fm")a.mode=LocalListen::FM;else if(mode=="wfm")a.mode=LocalListen::WFM;else if(mode=="lsb")a.mode=LocalListen::LSB;else if(mode=="usb")a.mode=LocalListen::USB;else return;setLocalListen(a);}
  else if(sscanf(s.c_str(),"listen volume %d",&x)==1){auto a=LocalListen::settings();a.volume=std::clamp(x,0,100);setLocalListen(a);}
  else if(sscanf(s.c_str(),"listen squelch %d",&x)==1){auto a=LocalListen::settings();a.squelch=std::clamp(x,-100,0);setLocalListen(a);}
  else if(sscanf(s.c_str(),"listen freq %llu",&frequency)==1&&Sources::validCenter(cfg.source,frequency)){auto a=LocalListen::settings();a.frequencyHz=frequency;setLocalListen(a);}
  else if(s=="listen status"){LocalListen::diagnostics();}
  else if(s=="audio bench"){if(LocalListen::active()||!Receiver::capturePauseApplied())Serial.println("AUDIO BENCH: stop audio and open network settings first");else LocalListen::benchmark();}
  else if(s=="dim")dimScreen(); // Preview the same 10% state as the idle timer.
  else if(sscanf(s.c_str(),"dim %d",&x)==1&&x>=1&&x<=100)dimScreen(unsigned(x));
  else if(s=="backlight"){P4Display::logBrightness();Serial.printf("BACKLIGHT IDLE: %lu ms / %lu ms dimmed=%d\n",(unsigned long)(millis()-lastPhysicalTouch),(unsigned long)SCREEN_DIM_IDLE_MS,int(screenDimmed));}
  else if(sscanf(s.c_str(),"source %d",&x)==1&&(x>=0&&x<=4))selectSource(x);
  else if(s=="tasks")Receiver::profile();
  else if(s=="decode test")DecodeService::requestSelfTest();
  else if(s=="decode status")DecodeService::diagnostics();
  else if(s=="decode capture clear"){Serial.printf("DECODE IQ clear=%d\n",DecodeCapture::clear());}
  else if(sscanf(s.c_str(),"decode capture %d",&x)==1){
    DecodeService::InputGuard guard;const auto d=DecodeService::snapshot();
    if(!d.enabled||!d.ready||d.settings.mode==DecodeService::Mode::Adsb){Serial.println("DECODE IQ: start a narrowband decoder first");return;}
    const char *error=DecodeCapture::arm(unsigned(x),d.generation,d.settings.frequencyHz);
    const auto after=DecodeService::snapshot();if(!after.enabled||after.generation!=d.generation){DecodeCapture::finish(true,d.generation);error="Decoder changed while arming";}
    Serial.printf("DECODE IQ: %s\n",error?error:"armed; download /api/decode/iq after completion");
  }
  else if(s=="iqshot")Receiver::capture();
  else if(sscanf(s.c_str(),"rxcheck %d",&x)==1)Receiver::recoveryCheck(x);
  else if(s=="probe")probe();
  else if(s=="pixels")checkPixels();
  else if(s=="s"||s=="preview"||s=="shot"||s=="shotfull")sendFrame(s=="shot"||s=="shotfull",s=="s"||s=="shotfull"?1:2);
  else if(sscanf(s.c_str(),"tap %d %d",&x,&y)==2)tap(x,y);
  else if(sscanf(s.c_str(),"freq %llu",&frequency)==1&&Sources::validCenter(cfg.source,frequency))tune(frequency);
  else if(sscanf(s.c_str(),"span %lu",&value)==1&&Sources::validSpan(cfg.source,value)){cfg.span=value;changed();}
  else if(sscanf(s.c_str(),"fft %d",&x)==1&&Spectrum::validSize(x)&&(Sources::rtl(cfg.source)||x<=2048)){cfg.fftSize=x;changed();}
  else if(sscanf(s.c_str(),"speed %d",&x)==1&&(x==5||x==10||x==20||x==40)){historySeconds=x;clearHistory();save();}
  else if(sscanf(s.c_str(),"gain %d",&x)==1){if(x==-1)cfg.gain=-1;else if(cfg.source==2){if(x<1||x>13)return;cfg.gain=x;}else if(cfg.source==3)cfg.gain=((std::clamp(x,0,100)+5)/10)*10;else if(!Sources::rtl(cfg.source))cfg.gain=std::clamp(x,0,Sources::maxGain(cfg.source));else{int best=0;for(int g:gains)if(abs(g-x)<abs(best-x))best=g;cfg.gain=best;}changed();}
  else if(sscanf(s.c_str(),"palette %d",&x)==1&&x>=0&&x<WaterfallPalette::COUNT){paletteId=x;recolor();save();}
  else if(sscanf(s.c_str(),"levels %d %d",&x,&y)==2&&x>=-115&&x<=-20&&y>=20&&y<=100){floorDb=x;rangeDb=y;recolor();save();}
  else if(s=="hold"){peakHold=!peakHold;++holdRevision;memcpy(heldPeak,latest.bins,PLOT);save();dirty=true;}
  else if(s=="auto")autoLevel();
  else if(s=="restart")ESP.restart();
  else if(s=="local")WebRemote::takeLocalControl();
  else if(s.startsWith("wifi "))WebRemote::serialWifi(s.c_str()+5);
  else if(s=="network")WebRemote::networkDiagnostics();
}
void applyRemote(const WebRemote::Control &c){
  using namespace WebRemote;bool rf=false,color=false;
  if(!(c.mask&SOURCE)&&c.source!=cfg.source){remoteCommand=c.id;++stateVersion;return;}
  if(c.mask&SOURCE)selectSource(c.source);
  if(c.mask&CENTER&&cfg.center!=c.center){cfg.center=Sources::tune(cfg.source,c.center);rf=true;}if(c.mask&SPAN&&Sources::validSpan(cfg.source,c.span)&&cfg.span!=c.span){cfg.span=c.span;rf=true;}
  if(c.mask&GAIN&&cfg.gain!=c.gain){cfg.gain=std::clamp(c.gain,-1,Sources::maxGain(cfg.source));rf=true;}if(c.mask&FFT&&cfg.fftSize!=c.fft){cfg.fftSize=std::min(c.fft,!Sources::rtl(cfg.source)?2048:4096);rf=true;}
  if(c.mask&IF_GAIN&&cfg.ifGain!=c.ifGain){cfg.ifGain=c.ifGain;rf=true;}if(c.mask&RTL_AGC&&cfg.rtlAgc!=c.rtlAgc){cfg.rtlAgc=c.rtlAgc;rf=true;}
  if(c.mask&THRESHOLD&&cfg.threshold!=c.threshold){cfg.threshold=c.threshold;rf=true;}
  if(c.mask&SPEED&&historySeconds!=c.speed){historySeconds=c.speed;if(!rf)clearHistory();}
  if(c.mask&PALETTE){paletteId=c.palette;color=true;}if(c.mask&FLOOR){floorDb=c.floor;color=true;}if(c.mask&RANGE){rangeDb=c.range;color=true;}
  if(c.mask&RESET_LEVELS){floorDb=-75;rangeDb=45;color=true;}if(c.mask&STEP)stepIndex=c.step;
  if(c.mask&PAUSED&&paused!=c.paused){paused=c.paused;if(!paused)clear();}
  if(c.mask&HOLD&&peakHold!=c.hold){peakHold=c.hold;++holdRevision;memcpy(heldPeak,latest.bins,PLOT);}
  if(c.mask&CLEAR_HOLD){++holdRevision;memcpy(heldPeak,latest.bins,PLOT);}
  if(color)recolor();if(rf)changed();else save();if(c.mask&AUTO_LEVEL)autoLevel();remoteCommand=c.id;dirty=true;
}
void remoteTick(uint32_t now){
  WebRemote::Control command;for(int i=0;i<4&&WebRemote::nextControl(command);++i)applyRemote(command);
  // Rows and controls may have newer timestamps than the loop's entry time.
  now=millis();
  static uint32_t published=0,networkAt=0;if(now-networkAt>=500){auto next=WebRemote::network();if(strcmp(next.ip,net.ip)||strcmp(next.apIp,net.apIp)||next.ap!=net.ap||next.hostAP!=net.hostAP||next.enabled!=net.enabled||next.connected!=net.connected)for(auto &flag:sideDirty)flag=true;net=next;if(modal==7||modal==12||modal==13)dirty=true;networkAt=now;}
  if(now-published<100)return;WebRemote::State s;s.version=stateVersion;s.command=remoteCommand;s.receiverRevision=cfg.revision;s.holdRevision=holdRevision;s.source=cfg.source;s.sourceFallback=sourceFallback;s.coverage=Receiver::coverage;s.center=cfg.center;s.span=cfg.span;s.gain=cfg.gain;s.ifGain=cfg.ifGain;s.rtlAgc=cfg.rtlAgc;s.rate=Receiver::actualRate;s.fft=cfg.fftSize;s.speed=historySeconds;s.palette=paletteId;s.floor=floorDb;s.range=rangeDb;s.threshold=cfg.threshold;s.step=stepIndex;s.receiver=Receiver::state;s.fps=fps;s.peak=latest.peak;s.paused=paused;s.hold=peakHold;s.at=now;s.rowAge=lastRow?now-lastRow:0;s.dropped=latest.dropped;s.queueDrops=Receiver::queueDrops;s.gaps=gapAt&&now-gapAt<5000;s.duty=lastRow&&occTotal&&!s.gaps?100.0f*occActive/occTotal:-1;s.capturePaused=Receiver::capturePaused();s.settingsMenuOpen=CaptureMaintenance::settingsOpen();
  const auto timing=P4Display::timingSnapshot();s.lcdFrames=timing.frames;s.lcdIntervalP95Us=timing.intervalP95Us;s.lcdIntervalP99Us=timing.intervalP99Us;s.lcdIntervalMaxUs=timing.intervalMaxUs;s.lcdRenderP99Us=timing.renderP99Us;s.lcdLateFrames=timing.lateFrames;s.lcdMissedSlots=timing.missedSlots;
  WebRemote::publishState(s);published=now;
}
}
void setup(){
  OtaUpdate::earlyBoot();
  Serial.begin(115200);delay(500);Serial.println("BOOT: Waterfall SDR / landscape 1280x720");
  UI::prefs.begin("waterfall",false);UI::cfg.center=std::clamp<uint32_t>(UI::prefs.getUInt("center",433920000),24000000u,1765000000u);UI::cfg.span=std::clamp<uint32_t>(UI::prefs.getUInt("span",500000),25000u,1600000u);UI::cfg.gain=std::clamp<int>(UI::prefs.getInt("gain",297),-1,496);UI::cfg.threshold=std::clamp<int>(UI::prefs.getInt("threshold",-55),-110,-5);
  UI::paletteId=std::clamp<int>(UI::prefs.getInt("palette",1),0,WaterfallPalette::COUNT-1);UI::peakHold=UI::prefs.getBool("hold",false);
  int n=UI::prefs.getInt("fft",1024);UI::cfg.fftSize=Spectrum::validSize(n)?n:1024;
  UI::floorDb=std::clamp<int>(UI::prefs.getInt("floor2",-75),-115,-20);UI::rangeDb=std::clamp<int>(UI::prefs.getInt("range2",45),20,100);UI::stepIndex=std::clamp<int>(UI::prefs.getInt("step",1),0,3);
  int seconds=UI::prefs.getInt("seconds",10);UI::historySeconds=(seconds==5||seconds==10||seconds==20||seconds==40)?seconds:10;
  UI::loadSource(UI::prefs.getInt("source",0));
  Serial.printf("BOOT SETTINGS center=%llu span=%lu history=%d source=%d\n",(unsigned long long)UI::cfg.center,(unsigned long)UI::cfg.span,UI::historySeconds,UI::cfg.source);
  UI::globalSettings=UI::globalSnapshot();
  P4Display::begin();P4Display::initializeCopier();
  UI::history=(uint16_t*)heap_caps_aligned_alloc(64,UI::PLOT*UI::RING*4,MALLOC_CAP_SPIRAM);
  UI::rawHistory=(uint8_t*)heap_caps_malloc(UI::PLOT*UI::RING,MALLOC_CAP_SPIRAM);
  UI::compactHistory=(uint16_t*)heap_caps_aligned_alloc(64,UI::COMPACT_PLOT*UI::RING*4,MALLOC_CAP_SPIRAM);
  ESP_ERROR_CHECK(UI::history&&UI::rawHistory?ESP_OK:ESP_ERR_NO_MEM);memset(UI::rawHistory,0,UI::PLOT*UI::RING);UI::recolor();UI::clear();
  Wire.begin(7,8,100000);Wire.setTimeOut(20);TouchGT911::begin();UI::render();WebRemote::begin();LocalListen::begin();Receiver::start(UI::cfg);Receiver::configure(UI::cfg);
  UI::lastPhysicalTouch=millis();
  Serial.println("READY: landscape; serial v, preview, freq Hz, span Hz, gain tenths-dB, fft 256/512/1024/2048/4096, speed 5/10/20/40");
}
void loop(){
  static String command;static bool held=false,wakeOnly=false;static int tx=0,ty=0;static uint32_t contactAt=0,lastRemoteAt=0;
  static bool updateMode=false,noticeReady=false,settingsAttempted=false,settingsSaved=false;static uint32_t updateNoticeAt=0,restoreAt=0,restoreTriedAt=0;
  if(CaptureMaintenance::uploading()){
    // Exclusive maintenance: no touch polling, controls, RF/history, DSP sync,
    // regular rendering or autosaves. Only preparation and OTA/Wi-Fi liveness.
    while(Serial.available())Serial.read();command="";held=false;wakeOnly=true;
    if(!updateMode){updateMode=true;restoreAt=restoreTriedAt=0;noticeReady=settingsAttempted=settingsSaved=false;DecodeService::stop("Firmware update");LocalListen::setMaintenancePaused(true);}
    CaptureMaintenance::tick(millis());CaptureMaintenance::syncCapturePaused(UI::paused);
    const bool drained=Receiver::capturePauseApplied()&&RawRtc::quiescent()&&VideoRemote::quiescent()&&LocalListen::quiescent()&&DecodeService::quiescent();
    if(drained){
      if(!noticeReady&&VideoRemote::beginDisplayChange()){
        noticeReady=P4Display::showUpdateNotice(UI::updateNotice);updateNoticeAt=millis();VideoRemote::finishDisplayChange();
      }
      if(noticeReady&&!P4Display::updateStandbyReady()&&(P4Display::remoteBlank()||uint32_t(millis()-updateNoticeAt)>=1000)&&VideoRemote::beginDisplayChange()){
        P4Display::blankRemote();VideoRemote::finishDisplayChange();
      }
      if(P4Display::updateStandbyReady()&&!settingsAttempted){settingsAttempted=true;settingsSaved=UI::saveForUpdate();}
    }
    VideoRemote::reportDisplayState(P4Display::remoteActive(),P4Display::remoteBlank(),false);
    WebRemote::maintenanceDisplayReady(drained&&P4Display::updateStandbyReady()&&settingsSaved);
    OtaUpdate::tick({true,true,Receiver::serviceHealthy(),WebRemote::healthy(),WebRemote::networkReady()});
    delay(1);return;
  }
  if(updateMode){
    if(!restoreAt)restoreAt=millis();bool restored=false;
    if(!restoreTriedAt||uint32_t(millis()-restoreTriedAt)>=500){restoreTriedAt=millis();
      if(VideoRemote::beginDisplayChange()){restored=P4Display::exitRemote();VideoRemote::finishDisplayChange();}}
    if(!restored){
      if(uint32_t(millis()-restoreAt)>=5000){Serial.println("OTA: display restore failed; restarting current firmware safely");ESP.restart();}
      OtaUpdate::tick({false,true,Receiver::serviceHealthy(),WebRemote::healthy(),WebRemote::networkReady()});delay(1);return;
    }
    updateMode=false;restoreAt=restoreTriedAt=0;
    UI::fb=P4Display::buffers[P4Display::back];UI::dirty=true;UI::lastRender=0;
    for(auto &flag:UI::sideDirty)flag=true;for(auto &cached:UI::listenPanelState)cached="";
    UI::sourceGuard.update(millis(),true,true,UI::cfg.revision);UI::lastStats=millis();UI::frames=0;lastRemoteAt=0;
    UI::lastPhysicalTouch=millis();UI::screenDimmed=false;
    VideoRemote::reportDisplayState(P4Display::remoteActive(),P4Display::remoteBlank(),false);
  }
  while(Serial.available()){char ch=Serial.read();if(ch=='\n'||ch=='\r'){if(command.length())UI::command(command);command="";}else if(command.length()<100)command+=ch;}
  uint32_t now=millis();TouchGT911::poll(now);
  const bool touching=TouchGT911::down||TouchGT911::multiContact;
  const bool rawViewer=WebRemote::hasViewer();
  const bool exclusiveMode=rawViewer||VideoRemote::lcdMode()!=VideoRemote::LcdMode::Mirror;
  if(exclusiveMode&&(rawViewer||VideoRemote::active())&&!VideoRemote::localControl())lastRemoteAt=now;
  const bool exclusive=rawViewer||P4Display::remoteActive()||(exclusiveMode&&VideoRemote::active())||
    (lastRemoteAt&&uint32_t(now-lastRemoteAt)<2500);
  if(touching&&exclusive&&!VideoRemote::localControl()){WebRemote::takeLocalControl();wakeOnly=true;held=false;}
  if(!P4Display::remoteActive()&&!exclusive&&UI::backlightTick(now,touching))wakeOnly=true;
  if(TouchGT911::down)UI::lastInteraction=now;
  if(TouchGT911::cancelled)held=false;
  else if(TouchGT911::down&&!held){held=true;tx=1279-TouchGT911::y*720/412;ty=TouchGT911::x*720/412;contactAt=now;}
  else if(!TouchGT911::down&&held){held=false;if(!wakeOnly&&now-contactAt<1500)UI::tap(tx,ty);}
  if(!touching)wakeOnly=false; // The first gesture after dimming only wakes the LCD.
  SpectrumRow row;const unsigned queued=uxQueueMessagesWaiting(Receiver::rows);
  for(unsigned i=0;i<queued&&xQueueReceive(Receiver::rows,&row,0)==pdTRUE;++i)UI::accept(row);
  VideoRemote::Tap remoteTap;while(VideoRemote::nextTap(remoteTap))if(uint32_t(millis()-remoteTap.at)<2000)UI::tap(remoteTap.x,remoteTap.y);
  UI::remoteTick(millis());
  UI::sourceTick(millis());
  LocalListen::sync(UI::cfg,UI::paused,VideoRemote::displayRemote());
  DecodeService::sync(UI::cfg,UI::paused);
  UI::menuTick(millis());
  CaptureMaintenance::localMenu(UI::modal==7||UI::modal==8||UI::modal==12||UI::modal==13);
  CaptureMaintenance::tick(millis());
  CaptureMaintenance::syncCapturePaused(UI::paused);
  LocalListen::setMaintenancePaused(CaptureMaintenance::active());
  if(CaptureMaintenance::uploading()){delay(1);return;}
  OtaUpdate::tick({P4Display::remoteActive()||CaptureMaintenance::uploading()||uint32_t(millis()-UI::lastRender)<1500,true,Receiver::serviceHealthy(),WebRemote::healthy(),WebRemote::networkReady()});
  if(!CaptureMaintenance::uploading())UI::saveTick();
  const bool displayChanging=UI::exclusiveDisplayTick(millis());
  // Receiver and history keep running at full rate. Large settings overlays
  // redraw at 10 Hz to reserve memory bandwidth for uninterrupted IQ capture.
  // The raw viewer draws its own pixels in the browser. Continue draining RF
  // rows/history and servicing controls above, without rasterizing a hidden LCD.
  const bool rawDisplaySleeping=P4Display::remoteActive()&&!P4Display::remoteOffscreen();
  static bool previousUpload=false;const bool uploading=CaptureMaintenance::uploading();
  if(uploading!=previousUpload){previousUpload=uploading;UI::uploadNoticeRendered=false;UI::dirty=true;}
  if(!displayChanging&&!rawDisplaySleeping&&(!uploading||!UI::uploadNoticeRendered)&&(UI::dirty||VideoRemote::active()||uint32_t(millis()-UI::lastRender)>=250)&&P4Display::frameDue(UI::modal&&!CaptureMaintenance::settingsOpen()?100:0)){UI::render();UI::lastRender=millis();}
  if(now-UI::lastStats>=5000){UI::fps=UI::frames*1000.0f/(now-UI::lastStats);UI::frames=0;UI::lastStats=now;}
  delay(1);
}
