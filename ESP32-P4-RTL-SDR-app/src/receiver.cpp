// SPDX-License-Identifier: GPL-3.0-or-later
#include "receiver.h"
#include "capture_pause_policy.h"
#include "spectrum.h"
#include "rtl_sweep.h"
#include "web_remote.h"
#include "listen_dsp.h"
#include "decode_adsb.h"
#include "local_listen.h"
#include "raw_iq_capture.h"
#include "s3_receiver.h"
#include <hal/usb_wrap_ll.h>
#include <hal/usb_serial_jtag_ll.h>
#include <driver/gpio.h>
#include <esp_intr_alloc.h>
#include <hal/usb_dwc_ll.h>
#include <soc/lp_system_struct.h>
#include <esp_log.h>
#include <freertos/idf_additions.h>
extern "C" {

#include "rtl_sdr_private.h"
#include "esp_libusb_private.h"
// Stock IDF does not export LakeShark's optional patched HCD diagnostic.
volatile uint32_t hcd_dwc_desc_errors=0;
void rtl_adapter_note_transport_fault(){Receiver::state=-1;}
}
namespace Receiver {
QueueHandle_t rows=nullptr;
std::atomic<int> state{0},actualGain{0};
std::atomic<int> coverage{-1};
static std::atomic<usb_device_handle_t> rtlHandle{nullptr};
std::atomic<uint32_t> bytes{0},ffts{0},queueDrops{0},configApplied{0},actualRate{0};
std::atomic<uint32_t> recoveries{0};
static std::atomic<int> recoveryTest{0};
void recoveryCheck(int mode){if(mode>=1&&mode<=4)recoveryTest=mode;}
static QueueHandle_t settings,events;
static usb_host_client_handle_t client;
static std::atomic<bool> hostStopping{false},hostReady{false};
static std::atomic<int> eventTasks{0};
static int hostSource=1;static SemaphoreHandle_t hostMutex;
static void installHost(int source);
static std::atomic<bool> removed{false};
static CapturePausePolicy::Gate captureGate;
static std::atomic<bool> serviceStarted{false};
static std::atomic<uint32_t> serviceAtMs{0};
void noteService(){serviceAtMs.store(millis(),std::memory_order_relaxed);serviceStarted.store(true,std::memory_order_release);}
uint32_t serviceAgeMs(){
  // Read the worker timestamp before sampling the clock. Sampling now first
  // can race a newer cross-core heartbeat and unsigned-underflow its age.
  if(!serviceStarted.load(std::memory_order_acquire))return UINT32_MAX;
  const uint32_t at=serviceAtMs.load(std::memory_order_acquire);
  return uint32_t(millis()-at);
}
bool serviceHealthy(){return serviceAgeMs()<2000;}
void setCapturePaused(bool paused){if(paused)RawIqCapture::abort("Capture paused");captureGate.set(paused);}
bool capturePaused(){return captureGate.paused();}
bool capturePauseApplied(){return captureGate.applied();}
bool capturePauseSelfTest(){return CapturePausePolicy::selfTest();}
static std::atomic<unsigned> enumerated{0};
static Spectrum::FFT fft;
alignas(16) static int16_t twiddles[Spectrum::MAX_N];
static uint16_t columnStart[Spectrum::WIDTH],columnEnd[Spectrum::WIDTH];
static uint8_t iq[Spectrum::MAX_N*2];
static Spectrum::Power peaks[Spectrum::MAX_N];
static uint8_t intensities[Spectrum::MAX_N];
static Spectrum::PowerQuantizer powerScale;
static RtlSweep::Cell *sweepMap=nullptr;
struct Capture {RxConfig cfg;uint8_t iq[Spectrum::MAX_N*2];Spectrum::Power power[Spectrum::MAX_N];};
static Capture *snapshot=nullptr;
static std::atomic<int> snapshotState{0};
void capture(){
  if(!snapshot)snapshot=(Capture*)heap_caps_malloc(sizeof(Capture),MALLOC_CAP_SPIRAM);
  if(!snapshot){Serial.println("IQ ERROR no memory");return;}
  snapshotState=1;uint32_t start=millis();while(snapshotState!=2&&millis()-start<1000)delay(1);
  if(snapshotState!=2){snapshotState=0;Serial.println("IQ ERROR no samples");return;}
  Serial.println("SNAPSHOT BAUD 921600");Serial.flush();delay(150);Serial.updateBaudRate(921600);delay(20);
  auto &c=*snapshot;Serial.printf("IQ FRAME %d %lu %lu %d %u\n",c.cfg.fftSize,(unsigned long)c.cfg.center,(unsigned long)Spectrum::rateFor(c.cfg.span),c.cfg.gain,unsigned(sizeof(Spectrum::Power)));
  Serial.write(c.iq,c.cfg.fftSize*2);Serial.write((uint8_t*)c.power,c.cfg.fftSize*sizeof(Spectrum::Power));
  Serial.println("\nEND IQ");Serial.flush();delay(100);Serial.updateBaudRate(115200);snapshotState=0;
}
static std::atomic<uint32_t> profRead{0},profFFT{0},profPeak{0},profRow{0},profWeb{0},profRows{0};
void profile(){
  Serial.printf("DSP PROFILE read=%lu fft=%lu peaks=%lu row=%lu web=%lu rows=%lu\n",(unsigned long)profRead.load(),(unsigned long)profFFT.load(),(unsigned long)profPeak.load(),(unsigned long)profRow.load(),(unsigned long)profWeb.load(),(unsigned long)profRows.load());
  TaskStatus_t tasks[48];uint32_t total=0;
  auto count=uxTaskGetSystemState(tasks,48,&total);
  Serial.printf("TASKS total=%lu count=%u\n",(unsigned long)total,unsigned(count));
  for(unsigned i=0;i<count;++i)Serial.printf("TASK %s priority=%u core=%d runtime=%lu stack=%u stackBase=%p\n",tasks[i].pcTaskName,unsigned(tasks[i].uxCurrentPriority),int(tasks[i].xCoreID),(unsigned long)tasks[i].ulRunTimeCounter,unsigned(tasks[i].usStackHighWaterMark),static_cast<void *>(tasks[i].pxStackBase));
  const uint32_t dmaCaps=MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA|MALLOC_CAP_8BIT;
  Serial.printf("DMA HEAP free=%u largest=%u minimum=%u\n",
    unsigned(heap_caps_get_free_size(dmaCaps)),unsigned(heap_caps_get_largest_free_block(dmaCaps)),
    unsigned(heap_caps_get_minimum_free_size(dmaCaps)));
}
static bool acceptUsb(const usb_device_desc_t *descriptor,uint8_t *configuration){
  *configuration=1;
  Serial.printf("USB: accepting VID=%04x PID=%04x configurations=%u\n",descriptor->idVendor,descriptor->idProduct,descriptor->bNumConfigurations);
  // Let the RTL driver validate supported VID/PID. The SDK otherwise rejects
  // every device when CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK is enabled.
  return descriptor->bNumConfigurations>0;
}
void diagnostics(){
  xSemaphoreTake(hostMutex,portMAX_DELAY);if(!hostReady){xSemaphoreGive(hostMutex);return;}
  usb_host_lib_info_t info{};auto result=usb_host_lib_info(&info);
  uint32_t port=hostSource?USB_DWC_FS.hprt_reg.val:USB_DWC_HS.hprt_reg.val;
  uint8_t addresses[8]{};int count=0;usb_host_device_addr_list_fill(8,addresses,&count);
  
  Serial.printf("USB STATUS: info=%s devices=%u clients=%u enumerations=%u HPRT=%08lx connected=%u enabled=%u line=%u power=%u speed=%u PHY=%08lx\n",esp_err_to_name(result),unsigned(info.num_devices),unsigned(info.num_clients),enumerated.load(),(unsigned long)port,unsigned(port&1),unsigned((port>>2)&1),unsigned((port>>10)&3),unsigned((port>>12)&1),unsigned((port>>17)&3),(unsigned long)LP_SYS.hp_usb_otghs_phy_ctrl.val);
  Serial.printf("USB ACTIVE: %s PHYselect=%08lx\n",hostSource?"FS GPIO24=D- GPIO25=D+":"HS dedicated OTG",(unsigned long)LP_SYS.usb_ctrl.val);S3Receiver::diagnostics();xSemaphoreGive(hostMutex);
}
static void usbEvent(const usb_host_client_event_msg_t *event,void*){
  if(event->event==USB_HOST_CLIENT_EVENT_NEW_DEV){uint8_t address=event->new_dev.address;++enumerated;Serial.printf("USB: enumerated address=%u\n",address);xQueueSend(events,&address,0);}
  else if(event->event==USB_HOST_CLIENT_EVENT_DEV_GONE){S3Receiver::gone(event->dev_gone.dev_hdl);if(event->dev_gone.dev_hdl==rtlHandle.load()){removed=true;state=0;}Serial.println("USB: device removed");}
}
static void hostTask(void*){while(!hostStopping){uint32_t flags=0;usb_host_lib_handle_events(pdMS_TO_TICKS(100),&flags);}--eventTasks;vTaskDelete(nullptr);}
static void clientTask(void*){
  uint32_t retryAt=millis()+5000;unsigned retries=0;bool portOff=false;
  while(!hostStopping){usb_host_client_handle_events(client,pdMS_TO_TICKS(100));
    if(!enumerated&&retries<3&&int32_t(millis()-retryAt)>=0){
      auto err=usb_host_lib_set_root_port_power(portOff);
      Serial.printf("USB: startup retry %u port=%s result=%s\n",retries+1,portOff?"on":"off",esp_err_to_name(err));
      if(portOff){++retries;retryAt=millis()+5000;}else retryAt=millis()+300;
      portOff=!portOff;
    }
  }--eventTasks;vTaskDelete(nullptr);
}
static void switchHost(int source){
  xSemaphoreTake(hostMutex,portMAX_DELAY);hostReady=false;
  Serial.printf("USB handover: %s -> %s\n",Sources::name(hostSource),Sources::name(source));
  ESP_ERROR_CHECK(usb_host_lib_set_root_port_power(false));delay(50);
  hostStopping=true;usb_host_client_unblock(client);usb_host_lib_unblock();
  while(eventTasks)delay(1);
  ESP_ERROR_CHECK(usb_host_client_deregister(client));
  if(usb_host_device_free_all()!=ESP_OK){uint32_t flags=0;do{usb_host_lib_handle_events(pdMS_TO_TICKS(100),&flags);}while(!(flags&USB_HOST_LIB_EVENT_FLAGS_ALL_FREE));}
  // IDF 5.5 clears the root-hub object before disabling its interrupt. With a
  // powered receiver attached, the disconnect IRQ can race that teardown.
  // Quiesce the stopped controller while the hub is still valid, then drain.
  usb_dwc_ll_gahbcfg_dis_global_intr(hostSource?&USB_DWC_FS:&USB_DWC_HS);delay(1);
  uint32_t flags=0;usb_host_lib_handle_events(0,&flags);
  ESP_ERROR_CHECK(usb_host_uninstall());client=nullptr;xQueueReset(events);enumerated=0;removed=false;
  installHost(source);xSemaphoreGive(hostMutex);
}
void configure(const RxConfig &config){RawIqCapture::abort("Receiver settings changed");xQueueOverwrite(settings,&config);}
static bool apply(rtlsdr_dev_t *dev,const RxConfig &cfg,const RxConfig *previous){
  RawIqCapture::abort("Receiver reconfigured");
  ListenDsp::invalidate("Receiver configuration changed");DecodeAdsb::invalidate("Receiver configuration changed");LocalListen::invalidate("Tuning");
  state=1;
  uint32_t rate=Spectrum::rateFor(cfg.span);
  const bool restart=!previous||rate!=Spectrum::rateFor(previous->span)||Sources::rtlSweep(cfg)!=Sources::rtlSweep(*previous);
  const bool tune=restart||Sources::hardwareCenter(cfg)!=Sources::hardwareCenter(*previous);
  const bool gain=restart||cfg.gain!=previous->gain;
  const bool mode=restart||((cfg.gain<0)!=(previous->gain<0));
  const bool extra=restart||cfg.ifGain!=previous->ifGain||cfg.rtlAgc!=previous->rtlAgc;
  if(!previous||cfg.fftSize!=previous->fftSize)fft.setSize(cfg.fftSize);
  if(!previous||cfg.fftSize!=previous->fftSize||cfg.span!=previous->span)
    for(int x=0;x<Spectrum::WIDTH;++x){columnStart[x]=Spectrum::binFor(x,cfg.span,rate,cfg.fftSize);columnEnd[x]=Spectrum::binEndFor(x,cfg.span,rate,cfg.fftSize);}
  auto check=[](const char *stage,int result){if(result)Serial.printf("RTL CONFIG FAILED: %s result=%d\n",stage,result);return result==0;};
  // Keep transfers allocated for ordinary tuning/gain changes. Intentional
  // settling samples are discarded by the producer, not counted as USB loss.
  const bool settling=restart||tune||gain||extra;
  if(settling)esp_libusb_stream_discard(true);
  if(restart){rtlsdr_stream_stop_for(dev);
    if(!esp_libusb_stream_low_latency(Sources::rtlSweep(cfg)))return false;
    if(!check("sample rate",rtlsdr_set_sample_rate(dev,rate))||!check("bandwidth",rtlsdr_set_tuner_bandwidth(dev,rate)))return false;}
  if(tune&&!check("frequency",rtlsdr_set_center_freq(dev,Sources::hardwareCenter(cfg)+RtlCapture::loOffset(cfg.span,rate))))return false;
  if(mode&&!check("gain mode",rtlsdr_set_tuner_gain_mode(dev,cfg.gain>=0)))return false;
  if(gain&&cfg.gain>=0&&!check("gain",rtlsdr_set_tuner_gain(dev,cfg.gain)))return false;
  // Tuner gain writes reset VGA. Reapply IF after them, including restarts.
  if((gain||mode||extra)&&!check("IF gain",rtlsdr_set_tuner_if_gain(dev,0,cfg.gain<0?265:cfg.ifGain)))return false;
  if((mode||extra)&&!check("RTL AGC",rtlsdr_set_agc_mode(dev,cfg.gain<0||cfg.rtlAgc)))return false;
  actualGain=cfg.gain<0?-1:rtlsdr_get_tuner_gain(dev);actualRate=rtlsdr_get_sample_rate(dev);
  if(restart&&(!check("FIFO reset",rtlsdr_reset_buffer(dev))||!check("stream start",rtlsdr_stream_start(dev))))return false;
  // Cover tuner settling and the entire in-flight USB window (128 KiB).
  if(settling){vTaskDelay(pdMS_TO_TICKS(15+uint64_t(esp_libusb_stream_window_bytes())*1000/(rate*2)));esp_libusb_stream_discard(false);}
  sweepUs=0;
  if(Sources::rtlSweep(cfg))for(unsigned x=0;x<RtlSweep::BINS;++x)sweepMap[x]=RtlSweep::map(cfg.span,cfg.fftSize,x);
  xQueueReset(rows);
  configApplied=cfg.revision;state=2;return true;
}
static bool release(rtlsdr_dev_t *&dev){
  RawIqCapture::abort("Receiver disconnected or restarted");
  ListenDsp::invalidate("Receiver disconnected");DecodeAdsb::invalidate("Receiver disconnected");LocalListen::invalidate("Receiver disconnected");
  if(!dev)return true;
  if(removed)esp_libusb_note_device_gone(rtlsdr_usb_device_handle(dev));
  if(rtlsdr_close(dev)==0){dev=nullptr;rtlHandle=nullptr;return true;}
  // Retain ownership until callbacks finish. A controller port reset retires
  // stuck transfers even on boards whose OTG 5 V is supplied continuously.
  Serial.println("RTL RECOVERY: resetting USB host port");
  usb_host_lib_set_root_port_power(false);vTaskDelay(pdMS_TO_TICKS(300));
  esp_libusb_note_device_gone(rtlsdr_usb_device_handle(dev));
  if(rtlsdr_close(dev)==0){dev=nullptr;rtlHandle=nullptr;}
  usb_host_lib_set_root_port_power(true);return !dev;
}
// One hop per receiver-task iteration keeps source/tuning commands responsive.
// Returns 1 for a measured hop, 0 for a superseded command, -1 for a real fault.
static int sweepHop(rtlsdr_dev_t *dev,const RxConfig &cfg,unsigned hop){
  esp_libusb_stream_discard(true);
  const uint32_t lo=Sources::hardwareCenter(cfg)-cfg.span/2+RtlSweep::offset(cfg.span,hop);
  uint32_t profAt=micros();
  if(rtlsdr_set_center_freq(dev,lo)!=0)return -1;
  profPeak+=micros()-profAt;profAt=micros();
  // PLL lock is checked by the tuner. Let analog filters settle, then observe
  // enough USB completions to flush both queued transfers and the device FIFO.
  vTaskDelay(pdMS_TO_TICKS(5));
  const uint32_t start=millis(),received=esp_libusb_total_bytes();
  while(uint32_t(esp_libusb_total_bytes()-received)<esp_libusb_stream_window_bytes()+8192){
    if(removed||capturePaused()||uxQueueMessagesWaiting(settings))return 0;
    if(millis()-start>150)return -1;
    vTaskDelay(1);
  }
  esp_libusb_stream_discard(false);
  size_t have=0;const uint32_t readStart=millis();
  while(have<size_t(cfg.fftSize*2)){
    if(removed||capturePaused()||uxQueueMessagesWaiting(settings)){esp_libusb_stream_discard(true);return 0;}
    int got=rtlsdr_stream_read_timeout(iq+have,cfg.fftSize*2-have,10);
    if(got>0){have+=got;bytes+=got;}
    else if(millis()-readStart>150){esp_libusb_stream_discard(true);return -1;}
  }
  esp_libusb_stream_discard(true);
  profRead+=micros()-profAt;profAt=micros();
  fft.run(iq);++ffts;
  profFFT+=micros()-profAt;profAt=micros();
  for(unsigned x=0;x<RtlSweep::BINS;++x){const auto &m=sweepMap[x];if(m.hop!=hop)continue;
    Spectrum::Power peak=0;for(unsigned k=m.first;k<m.end;++k)peak=std::max(peak,fft.power[k]);
    intensities[x]=powerScale.encode(Spectrum::normalizedPower(peak));
  }
  profRow+=micros()-profAt;
  noteService(); // A measured sweep hop completed, independently of RF power.
  return 1;
}
static void IRAM_ATTR receiveTask(void*){
  RxConfig cfg,applied;rtlsdr_dev_t *dev=nullptr;uint8_t address=0;
  uint32_t seq=0,retryAt=0,lastSamples=millis();uint64_t lastDropped=0,listenDropped=0,adsbDropped=0,localDropped=0;
  bool configured=false,needsApply=true,recovering=false,forceGap=false;unsigned failures=0,stallRestarts=0;
  unsigned hop=0;uint32_t sweepStart=0;
  uint64_t rawSamplePosition=0;

  for(;;){
    noteService();
    RawIqCapture::tick(millis());
    RxConfig next;if(xQueueReceive(settings,&next,0)==pdTRUE){cfg=next;needsApply=true;retryAt=0;}
    const uint32_t pauseRequest=captureGate.request();
    if(pauseRequest&1){
      RawIqCapture::abort("Capture paused");
      if(!captureGate.applied()){
        ListenDsp::invalidate("Capture paused");DecodeAdsb::invalidate("Capture paused");LocalListen::invalidate("Capture paused");
        // Keep the device open and its USB address/interface intact. Stop and
        // drain the transfer owner before acknowledging maintenance readiness.
        if(dev){rtlsdr_stream_stop_for(dev);if(esp_libusb_stream_slots()){vTaskDelay(pdMS_TO_TICKS(10));continue;}}
        if(!S3Receiver::pauseCapture()){vTaskDelay(pdMS_TO_TICKS(10));continue;}
        xQueueReset(rows);hop=0;forceGap=true;captureGate.acknowledge(pauseRequest);
      }
      vTaskDelay(pdMS_TO_TICKS(10));continue;
    }
    // Withdraw the old epoch's acknowledgment before any resume/configuration
    // action. A fresh pause racing this transition must be stopped and ACKed
    // again; OTA cannot consume the stale boolean from a preceding menu hold.
    if(captureGate.clearAcknowledgment()){
      // A fresh acquisition discards stale device FIFO/ring contents. Preserve
      // the requested settings, including any edits received during the hold.
      configured=false;needsApply=true;forceGap=true;lastSamples=millis();retryAt=0;
    }
    if(capturePaused())continue;
    if(hostSource!=Sources::host(cfg.source)){state=1;if(dev&&!release(dev)){delay(20);continue;}if(!S3Receiver::suspend()){delay(20);continue;}switchHost(Sources::host(cfg.source));configured=false;needsApply=true;recovering=false;retryAt=0;}
    if(!Sources::rtl(cfg.source)){RawIqCapture::abort("Continuous Nooelec required");if(dev&&!release(dev)){vTaskDelay(20);continue;}configured=false;needsApply=true;
      if(recoveryTest.exchange(0)==4){
        // Exercise real USB disconnect callbacks and fallback without requiring
        // a physical unplug. Re-selecting S3 installs/enables its host afresh.
        Serial.println("S3 CHECK: disabling FS root port to exercise optional-source fallback");
        usb_host_lib_set_root_port_power(false);
      }
      S3Receiver::tick(cfg);continue;}
    coverage=-1;
    if(dev&&removed){state=0;if(!release(dev)){vTaskDelay(pdMS_TO_TICKS(250));continue;}configured=false;needsApply=true;}
    if(!dev){
      state=recovering?-1:0;if(int32_t(millis()-retryAt)<0){vTaskDelay(pdMS_TO_TICKS(20));continue;}
      if(xQueueReceive(events,&address,pdMS_TO_TICKS(100))!=pdTRUE){
        // A configure failure does not produce another NEW_DEV event. Rediscover
        // devices already enumerated, so recovery never depends on replugging.
        uint8_t addresses[8];int count=0;usb_host_device_addr_list_fill(8,addresses,&count);
        address=0;for(int i=0;i<count;++i){usb_device_handle_t candidate=nullptr;if(usb_host_device_open(client,addresses[i],&candidate)!=ESP_OK)continue;const usb_device_desc_t *dd=nullptr;usb_host_get_device_descriptor(candidate,&dd);bool rtl=dd&&dd->idVendor==0x0bda;usb_host_device_close(client,candidate);if(rtl){address=addresses[i];break;}}if(!address)continue;}
      // The second host also enumerates CDC devices. Never pass those through
      // RTL initialization or treat their removal as a Nooelec disconnect.
      usb_device_handle_t candidate=nullptr;if(usb_host_device_open(client,address,&candidate)!=ESP_OK)continue;const usb_device_desc_t *dd=nullptr;usb_host_get_device_descriptor(candidate,&dd);bool rtl=dd&&dd->idVendor==0x0bda;usb_host_device_close(client,candidate);if(!rtl)continue;
      removed=false;state=1;
      int opened=rtlsdr_open(&dev,address,client);
      Serial.printf("RTL: open address=%u result=%d\n",address,opened);
      retryAt=millis()+1000;
      if(opened||!dev){dev=nullptr;state=-1;recovering=true;continue;}
      rtlHandle=rtlsdr_usb_device_handle(dev);
      if(rtlsdr_get_tuner_type(dev)!=RTLSDR_TUNER_R820T&&rtlsdr_get_tuner_type(dev)!=RTLSDR_TUNER_R828D){release(dev);state=-1;recovering=true;continue;}
      configured=false;needsApply=true;retryAt=0;
    }
    const int test=recoveryTest.exchange(0);
    if(test==2){Serial.println("RTL CHECK: stopping stream to exercise sample watchdog");rtlsdr_stream_stop_for(dev);}
    if(test==3){Serial.println("RTL CHECK: closing attached device to exercise rediscovery");release(dev);configured=false;needsApply=true;recovering=true;++recoveries;continue;}
    if(test==1){Serial.println("RTL CHECK: one transient configure failure");needsApply=true;}
    if(needsApply){
      if(int32_t(millis()-retryAt)<0){vTaskDelay(pdMS_TO_TICKS(20));continue;}
      if(test==1||!apply(dev,cfg,configured?&applied:nullptr)){
        state=-1;configured=false;recovering=true;forceGap=true;++recoveries;++failures;
        esp_libusb_stream_discard(false);retryAt=millis()+std::min(2000u,failures*250u);
        if(failures>=3){release(dev);failures=0;}continue;
      }
      applied=cfg;configured=true;needsApply=false;recovering=false;failures=0;lastSamples=millis();
      hop=0;
      lastDropped=rtlsdr_stream_dropped();
      rawSamplePosition=0;
    }
    if(Sources::rtlSweep(cfg)){
      if(hop==0){sweepStart=micros();std::fill(intensities,intensities+RtlSweep::BINS,0);}
      int result=sweepHop(dev,cfg,hop);
      if(result<0){state=removed?0:-1;configured=false;needsApply=true;recovering=true;forceGap=true;++recoveries;
        esp_libusb_stream_discard(false);if(++stallRestarts>=2){release(dev);stallRestarts=0;}vTaskDelay(1);continue;}
      if(result==0){hop=0;vTaskDelay(1);continue;}
      lastSamples=millis();stallRestarts=0;
      if(++hop<RtlSweep::hops(cfg.span)){vTaskDelay(1);continue;}
      hop=0;sweepUs=micros()-sweepStart;
      SpectrumRow row{};row.revision=cfg.revision;row.sequence=++seq;row.at=millis();row.intervalUs=sweepUs;
      uint8_t peak=0;for(unsigned x=0;x<Spectrum::WIDTH;++x){row.bins[x]=std::max(intensities[x*2],intensities[x*2+1]);peak=std::max(peak,row.bins[x]);}
      row.peak=Spectrum::decode(peak);row.dropped=rtlsdr_stream_dropped();row.gap=forceGap||row.dropped!=lastDropped;
      forceGap=false;lastDropped=row.dropped;state=2;
      WebRemote::publishSpectrum(intensities,RtlSweep::BINS,cfg,row);++profRows;
      if(xQueueSend(rows,&row,0)!=pdTRUE){SpectrumRow old;xQueueReceive(rows,&old,0);row.gap=true;++queueDrops;xQueueSend(rows,&row,0);}
      vTaskDelay(1);continue;
    }
    SpectrumRow row{};row.revision=cfg.revision;row.sequence=++seq;
    uint32_t rate=actualRate.load();int blocks=std::max(1,int(rate/(60*cfg.fftSize)));
    row.intervalUs=uint64_t(blocks)*cfg.fftSize*1000000/rate;
    std::fill(peaks,peaks+cfg.fftSize,0);
    size_t have=0;bool incomplete=false;
    for(int n=0;n<blocks;++n){
      uint32_t profAt=micros();
      const uint32_t rawWanted=RawIqCapture::token();
      const uint64_t rawBefore=rawWanted?rtlsdr_stream_dropped():0;
      int tries=0;
      while(have<size_t(cfg.fftSize*2)&&!removed&&!capturePaused()){int got=rtlsdr_stream_read_timeout(iq+have,size_t(cfg.fftSize*2)-have,20);if(got>0){have+=got;bytes+=got;}else if(++tries>=10){incomplete=true;break;}}
      if(incomplete||removed||capturePaused()){incomplete=true;break;}
      noteService(); // A complete actual I/Q block reached the receiver worker.
      const uint64_t rawFirst=rawSamplePosition;rawSamplePosition+=cfg.fftSize;
      const uint64_t rawAfter=rawWanted?rtlsdr_stream_dropped():0;
      const uint32_t rawAt=rawWanted?millis():0;
      profRead+=micros()-profAt;profAt=micros();
      if(ListenDsp::active()){
        const uint64_t dropped=rtlsdr_stream_dropped();
        ListenDsp::ingest(iq,cfg.fftSize,cfg,rate,dropped!=listenDropped);listenDropped=dropped;
      }
      if(DecodeAdsb::active()){
        const uint64_t dropped=rtlsdr_stream_dropped();
        DecodeAdsb::ingest(iq,cfg.fftSize,cfg,rate,dropped!=adsbDropped);adsbDropped=dropped;
      }
      if(LocalListen::active()){const uint64_t dropped=rtlsdr_stream_dropped();LocalListen::ingest(iq,cfg.fftSize,cfg,rate,dropped!=localDropped);localDropped=dropped;}
      profAt=micros(); // Keep the optional tap outside the FFT timing bucket.
      fft.run(iq);profFFT+=micros()-profAt;profAt=micros();have=0;++ffts;
      if(snapshotState==1){snapshot->cfg=cfg;memcpy(snapshot->iq,iq,cfg.fftSize*2);memcpy(snapshot->power,fft.power,cfg.fftSize*sizeof(Spectrum::Power));snapshotState=2;}
      if(rawWanted){
        Spectrum::Power triggerPeak=0;const int first=columnStart[0],last=columnEnd[Spectrum::WIDTH-1],dc=cfg.fftSize/2;
        for(int i=0;i<cfg.fftSize;++i){peaks[i]=std::max(peaks[i],fft.power[i]);if(i>=first&&i<last&&abs(i-dc)>2)triggerPeak=std::max(triggerPeak,fft.power[i]);}
        RawIqCapture::ingest(iq,cfg.fftSize,cfg,rate,rawFirst,rawAfter,rawBefore!=rawAfter,Spectrum::db(Spectrum::normalizedPower(triggerPeak)),rawAt,rawWanted);
      }else for(int i=0;i<cfg.fftSize;++i)peaks[i]=std::max(peaks[i],fft.power[i]);
      // Occupancy is measured in a 10 kHz window centered on the requested RF.
      const int centerBin=int(cfg.fftSize*RtlCapture::centerBin(cfg.span));
      int a=centerBin-int(5000.0f*cfg.fftSize/rate),b=centerBin+int(5000.0f*cfg.fftSize/rate);
      Spectrum::Power p=0;for(int i=a;i<=b;++i)p=std::max(p,fft.power[i]);
      row.active+=Spectrum::db(Spectrum::normalizedPower(p))>=cfg.threshold;++row.total;
      profPeak+=micros()-profAt;
    }
    if(capturePaused())continue;
    if(incomplete){RawIqCapture::abort("Receiver samples interrupted");ListenDsp::invalidate("Receiver samples interrupted");DecodeAdsb::invalidate("Receiver samples interrupted");LocalListen::invalidate("Waiting for samples");state=removed?0:-1;forceGap=true;
      if(!removed&&millis()-lastSamples>=750){Serial.println("RTL RECOVERY: sample deadline exceeded; restarting acquisition");configured=false;needsApply=true;recovering=true;retryAt=0;++recoveries;if(++stallRestarts>=2){release(dev);stallRestarts=0;}}
      vTaskDelay(1);continue;}
    lastSamples=millis();stallRestarts=0;
    uint32_t profAt=micros();state=2;Spectrum::Power strongest=0;
    int first=columnStart[0],last=columnEnd[Spectrum::WIDTH-1];
    for(int i=first;i<last;++i){intensities[i]=powerScale.encode(Spectrum::normalizedPower(peaks[i]));strongest=std::max(strongest,peaks[i]);}
    row.peak=Spectrum::db(Spectrum::normalizedPower(strongest));
    for(int x=0;x<Spectrum::WIDTH;++x){int a=columnStart[x],b=columnEnd[x];
      uint8_t intensity=0;for(int j=a;j<b;++j)intensity=std::max(intensity,intensities[j]);row.bins[x]=intensity;}
    row.dropped=rtlsdr_stream_dropped();row.gap=forceGap||row.dropped!=lastDropped;forceGap=false;lastDropped=row.dropped;row.at=millis();
    profRow+=micros()-profAt;profAt=micros();
    WebRemote::publishSpectrum(intensities,cfg.fftSize,cfg,row);profWeb+=micros()-profAt;++profRows;
    if(xQueueSend(rows,&row,0)!=pdTRUE){SpectrumRow old;xQueueReceive(rows,&old,0);row.gap=true;++queueDrops;xQueueSend(rows,&row,0);}
    noteService();
    // Bound scheduling latency and let the idle watchdog run under heavy RF.
    vTaskDelay(1);
  }
}
void start(const RxConfig &initial){
  // The default allocator places this 8 KiB table in PSRAM. SIMD reads it on
  // every butterfly pass: keep it internal while LCD and Wi-Fi use PSRAM.
  ESP_ERROR_CHECK(dsps_fft2r_init_sc16(twiddles,Spectrum::MAX_N));
  for(int size:{256,512,1024,2048,4096}){fft.setSize(size);
  for(int tone:{-32,32}){
    for(int i=0;i<size;++i){float angle=2*Spectrum::kPi*tone*i/size;iq[2*i]=uint8_t(lroundf(127.5f+64*cosf(angle)));iq[2*i+1]=uint8_t(lroundf(127.5f+64*sinf(angle)));}
    uint32_t at=micros();fft.run(iq);uint32_t cost=micros()-at;
    int peak=std::max_element(fft.power,fft.power+size)-fft.power;float level=Spectrum::db(Spectrum::normalizedPower(fft.power[peak]));
    Serial.printf("DSP SELFTEST: N=%d tone=%d peak=%d level=%.2f dBFS time=%lu us\n",size,tone,peak,level,(unsigned long)cost);
    ESP_ERROR_CHECK(peak==tone+size/2&&fabsf(level+6.0206f)<0.15f?ESP_OK:ESP_FAIL);
  }
  // Exercise the weak-signal regime that a full-scale tone cannot cover.
  // The former truncating SIMD kernel raised bins only on one side of DC.
  float left=0,right=0;uint32_t random=0x98b125a3;
  for(int sample=0;sample<24;++sample){for(int i=0;i<size*2;++i){random^=random<<13;random^=random>>17;random^=random<<5;iq[i]=124+(random&7);}
    fft.run(iq);for(int k=3;k<size/8;++k){left+=Spectrum::normalizedPower(fft.power[size/2-k]);right+=Spectrum::normalizedPower(fft.power[size/2+k]);}}
  float asymmetry=10*log10f(right/left);Serial.printf("DSP NOISE SELFTEST: N=%d asymmetry=%.3f dB\n",size,asymmetry);
  ESP_ERROR_CHECK(fabsf(asymmetry)<1.0f?ESP_OK:ESP_FAIL);
  std::fill(iq,iq+size*2,127);fft.run(iq);for(int i=0;i<size;++i)ESP_ERROR_CHECK(fft.power[i]==0?ESP_OK:ESP_FAIL);
  }

  // The lookup map and completed LCD rows are read by tasks, never by USB DMA.
  // Keep the working FFT, twiddles, and USB transfer buffers in internal RAM.
  sweepMap=static_cast<RtlSweep::Cell*>(heap_caps_malloc(RtlSweep::BINS*sizeof(*sweepMap),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  ESP_ERROR_CHECK(sweepMap?ESP_OK:ESP_ERR_NO_MEM);
  rows=xQueueCreateWithCaps(16,sizeof(SpectrumRow),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);settings=xQueueCreate(1,sizeof(RxConfig));events=xQueueCreate(8,sizeof(uint8_t));
  ESP_ERROR_CHECK(rows&&settings&&events?ESP_OK:ESP_ERR_NO_MEM);
  hostMutex=xSemaphoreCreateMutex();ESP_ERROR_CHECK(hostMutex?ESP_OK:ESP_ERR_NO_MEM);
  installHost(Sources::host(initial.source));xQueueOverwrite(settings,&initial);
  // Drain IQ ahead of TCP/IP (priority 18). A browser must never starve the
  // capture ring; the blocking sample reads and per-row yield leave network
  // traffic time to run, below the short Wi-Fi transport tasks (priority 23).
  ESP_ERROR_CHECK(xTaskCreatePinnedToCore(receiveTask,"spectrum",8192,nullptr,20,nullptr,0)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
}
static void installHost(int source){
  // Select FSLS PHY0 (J3 21/23), leaving GPIO26/27 for LCD backlight/reset.
  // Software routing only: no eFuses or permanent chip configuration changes.
  usb_wrap_ll_phy_select(&USB_WRAP,0);usb_serial_jtag_ll_phy_enable_pad(false);
  gpio_set_drive_capability(GPIO_NUM_24,GPIO_DRIVE_CAP_3);gpio_set_drive_capability(GPIO_NUM_25,GPIO_DRIVE_CAP_3);
  usb_host_config_t host{};host.intr_flags=ESP_INTR_FLAG_LEVEL1;host.peripheral_map=source?2:1;host.enum_filter_cb=acceptUsb;ESP_ERROR_CHECK(usb_host_install(&host));
  Serial.printf("USB: active %s host installed\n",source?"FS ESP-SDR GPIO24/25":"HS Nooelec dedicated OTG");
  usb_host_client_config_t cfg{};cfg.max_num_event_msg=16;cfg.async.client_event_callback=usbEvent;
  ESP_ERROR_CHECK(usb_host_client_register(&cfg,&client));
  S3Receiver::begin(client);
  hostStopping=false;eventTasks=2;hostSource=source;hostReady=true;
  ESP_ERROR_CHECK(xTaskCreatePinnedToCore(hostTask,"usb-host",4096,nullptr,13,nullptr,1)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
  ESP_ERROR_CHECK(xTaskCreatePinnedToCore(clientTask,"usb-client",6144,nullptr,14,nullptr,1)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
}
}
