#pragma once
#include "p4_display.h"
#include "video_remote.h"
#include "board_geometry.h"
#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_io.h>
#include <esp_ldo_regulator.h>
#include <freertos/semphr.h>
#include <esp_async_memcpy.h>
#include <driver/ppa.h>
#include <esp_cache.h>
#include <esp_heap_caps.h>
#include <esp_private/esp_cache_private.h>
#include <soc/gpio_struct.h>
#include <atomic>
#include "scanout_retirement.h"
#include "lcd_bus_guard.h"
#include "lcd_cadence.h"
#include <esp_timer.h>

// Three scanout buffers: scanout, queued, and rendering. Never modify scanout.
// IDF switches the queued framebuffer at a whole-frame DMA boundary.
namespace P4Display {
constexpr uint8_t BACKLIGHT_PIN=26;
int brightnessPercent=-1;
static std::atomic<bool> remote{false},blanked{false},offscreenRendering{false};
static int physicalBack=1,savedBrightness=100;
static uint16_t *remoteBuffers[2]{};
// UI-task state. A driver-owned scene can stand in while the notice scans
// from another physical buffer. The borrowed scene expires with the panel.
static int borrowedPhysical=-1,renderBufferCount=3;
static bool videoOwner=false;
static const uint16_t *lastPresented=nullptr;
bool enterRemote(void (*drawNotice)(uint16_t *),bool renderOffscreen=true);
bool blankRemote();
bool exitRemote();
bool remoteActive();
bool remoteBlank();
bool remoteOffscreen();
// Main-loop only, after media quiescence and beginDisplayChange() succeeds.
// An already sleeping LCD stays asleep; otherwise show a single update notice
// using a retained snapshot (no offscreen renderer). Caller owns the 1s timer.
bool showUpdateNotice(void (*drawNotice)(uint16_t *));
bool updateStandbyReady();
void logBrightness(){
  Serial.printf("BACKLIGHT: requested=%d%% duty=%u/1023 frequency=%u Hz inverted=%u (GPIO26 PWM)\n",
    brightnessPercent,unsigned(ledcRead(BACKLIGHT_PIN)),unsigned(ledcReadFreq(BACKLIGHT_PIN)),
    unsigned(GPIO.func_out_sel_cfg[BACKLIGHT_PIN].out_inv_sel));
}
bool tryBrightness(unsigned percent){
  if(percent>100)percent=100;
  const uint32_t duty=(percent*1023+50)/100;
  // Arduino maps the all-ones 10-bit value to the hardware's full-on 1024.
  const uint32_t applied=duty==1023?1024:duty;
  auto healthy=[&](){
    // ledcReadFreq intentionally returns zero at duty zero, even when attached.
    return ledcRead(BACKLIGHT_PIN)==applied&&(!percent||ledcReadFreq(BACKLIGHT_PIN)!=0)&&
           !GPIO.func_out_sel_cfg[BACKLIGHT_PIN].out_inv_sel;
  };
  // At zero duty the public read APIs cannot distinguish detached from off;
  // perform the write so its return value verifies peripheral ownership.
  if(percent&&int(percent)==brightnessPercent&&healthy())return true;
  bool written=ledcWrite(BACKLIGHT_PIN,duty);
  if(written){
    // Readback before the next PWM period reports the previous duty. Two RTOS
    // ticks guarantee more than one 5 kHz period, including a tick boundary.
    delay(2);
    written=healthy();
  }
  if(!written){
    Serial.println("BACKLIGHT: restoring 5 kHz PWM attachment");
    // Recover using the Arduino peripheral owner, without editing LEDC/HAL
    // registers or assuming that a remembered brightness means PWM is alive.
    ledcDetach(BACKLIGHT_PIN);
    if(!ledcAttach(BACKLIGHT_PIN,5000,10)||!ledcOutputInvert(BACKLIGHT_PIN,false)||
       !ledcWrite(BACKLIGHT_PIN,duty))return false;
    delay(2);
    if(!healthy())return false;
  }
  brightnessPercent=int(percent);
  logBrightness();
  return true;
}
void setBrightness(unsigned percent){
  ESP_ERROR_CHECK(tryBrightness(percent)?ESP_OK:ESP_FAIL);
}
esp_lcd_panel_handle_t panel=nullptr;
esp_ldo_channel_handle_t phyPower=nullptr;
esp_lcd_dsi_bus_handle_t dsiBus=nullptr;
esp_lcd_panel_io_handle_t dbiIo=nullptr;
// buffers point to the full panel; scanoutBuffers retain driver-owned bases.
uint16_t *buffers[3]{},*scanoutBuffers[3]{};
SemaphoreHandle_t frameComplete=nullptr;
std::atomic<uint32_t> completedFrames{0};
static_assert(std::atomic<uint32_t>::is_always_lock_free,"DMA callback counter must be ISR safe");
ScanoutRetirement retirement;
uint64_t reuseWaitUs=0;
uint64_t copyUs=0,copyPixelsCount=0;uint32_t copyCalls=0;
int back=1;
void advanceBack(){back=(back+1)%renderBufferCount;}
LcdCadence::Pacer framePacer;
LcdCadence::Histogram frameIntervals,renderTimes,reuseTimes,submitTimes,phaseWaitTimes;
static uint32_t renderStartedUs=0,renderStartedFrame=0,lastPresentUs=0,lastPresentFrame=0;
static uint32_t phaseLate=0,phaseTimeouts=0;
bool phaseStablePresent=true;
static uint32_t holdFrames[8]{},latePresents=0;
// ISR measurements use lock-free 32-bit counters in internal RAM. No logging,
// allocation, cache synchronization or task-owned histogram work in the ISR.
DRAM_ATTR static std::atomic<uint32_t> scanoutLastUs{0},scanoutPeriodUs{0},scanoutMaxUs{0};
DRAM_ATTR static std::atomic<uint32_t> scanoutIntervals[128]{};
// Main-loop render gate. Call after dirty/modal/remote decisions, just before
// render(). It leaves touch, command and audio service free while scanout waits.
bool frameDue(uint32_t minimumMs=0){
  const bool physical=!remoteActive();
  const int scanoutIndex=physical?back:borrowedPhysical;
  if(scanoutIndex>=0&&!retirement.writable(scanoutIndex,completedFrames.load(std::memory_order_acquire)))return false;
  return framePacer.due(physical,completedFrames.load(std::memory_order_acquire),micros(),minimumMs*1000);
}
void resetCadence(){
  framePacer.reset();lastPresentUs=0;renderStartedUs=0;lastPresentFrame=0;
}
void resetTiming(){
  frameIntervals={};renderTimes={};reuseTimes={};submitTimes={};phaseWaitTimes={};phaseLate=phaseTimeouts=0;
  for(auto &n:holdFrames)n=0;latePresents=0;framePacer.missedSlots=0;
  for(auto &n:scanoutIntervals)n.store(0,std::memory_order_relaxed);
  scanoutMaxUs=0;resetCadence();
}
struct TimingSnapshot {
  uint32_t frames,intervalP95Us,intervalP99Us,intervalMaxUs;
  uint32_t renderP99Us,reuseMaxUs,lateFrames,missedSlots,scanoutUs;
  uint32_t phaseWaitP99Us,phaseLateFrames;
};
// UI-task snapshot: publish the small result with the rest of web state rather
// than reading renderer-owned histogram storage directly from the HTTP task.
TimingSnapshot timingSnapshot(){
  return {frameIntervals.count,frameIntervals.percentile(95),frameIntervals.percentile(99),frameIntervals.maximum,
    renderTimes.percentile(99),reuseTimes.maximum,latePresents,framePacer.missedSlots,scanoutPeriodUs.load(std::memory_order_relaxed),phaseWaitTimes.percentile(99),phaseLate};
}
// Explicit diagnostic only: synchronous serial printing must not run on the
// periodic UI render path. Snapshot/reset from that same UI task.
void timingDiagnostics(){
  uint32_t count=0,p95=0,p99=0;
  for(auto &n:scanoutIntervals)count+=n.load(std::memory_order_relaxed);
  uint32_t seen=0;
  for(unsigned i=0;i<128;++i){seen+=scanoutIntervals[i].load(std::memory_order_relaxed);
    if(!p95&&uint64_t(seen)*100>=uint64_t(count)*95)p95=i==127?scanoutMaxUs.load():(i+1)*250;
    if(!p99&&uint64_t(seen)*100>=uint64_t(count)*99)p99=i==127?scanoutMaxUs.load():(i+1)*250;}
  Serial.printf("LCD PACER selftest=%d (phase, stalls, wrap, standby)\n",int(LcdCadence::selfTest()));
  Serial.printf("LCD SUBMIT PHASE enabled=%d waitUs p95=%lu p99=%lu max=%lu late=%lu timeout=%lu (renderUs excludes phase wait)\n",phaseStablePresent,
    (unsigned long)phaseWaitTimes.percentile(95),(unsigned long)phaseWaitTimes.percentile(99),(unsigned long)phaseWaitTimes.maximum,(unsigned long)phaseLate,(unsigned long)phaseTimeouts);
  Serial.printf("LCD TIMING physical=%d frames=%lu intervalUs avg=%lu p95=%lu p99=%lu max=%lu renderUs p95=%lu p99=%lu max=%lu reuseUs p99=%lu max=%lu submitUs p99=%lu max=%lu late=%lu skipped=%lu holds1..7=%lu,%lu,%lu,%lu,%lu,%lu,%lu scanoutUs current=%lu p95=%lu p99=%lu max=%lu\n",
    !remoteActive(),(unsigned long)frameIntervals.count,(unsigned long)(frameIntervals.count?frameIntervals.total/frameIntervals.count:0),
    (unsigned long)frameIntervals.percentile(95),(unsigned long)frameIntervals.percentile(99),(unsigned long)frameIntervals.maximum,
    (unsigned long)renderTimes.percentile(95),(unsigned long)renderTimes.percentile(99),(unsigned long)renderTimes.maximum,
    (unsigned long)reuseTimes.percentile(99),(unsigned long)reuseTimes.maximum,(unsigned long)submitTimes.percentile(99),(unsigned long)submitTimes.maximum,
    (unsigned long)latePresents,(unsigned long)framePacer.missedSlots,
    (unsigned long)holdFrames[1],(unsigned long)holdFrames[2],(unsigned long)holdFrames[3],(unsigned long)holdFrames[4],(unsigned long)holdFrames[5],(unsigned long)holdFrames[6],(unsigned long)holdFrames[7],
    (unsigned long)scanoutPeriodUs.load(),(unsigned long)(count?p95:0),(unsigned long)(count?p99:0),(unsigned long)scanoutMaxUs.load());
}
async_memcpy_handle_t copier=nullptr;
ppa_client_handle_t graphicsCopier=nullptr;bool ppaEnabled=true;
size_t graphicsAlignment=64;
uint16_t *extraCopyTarget=nullptr;
SemaphoreHandle_t copyComplete=nullptr;
bool IRAM_ATTR copied(async_memcpy_handle_t,async_memcpy_event_t *,void *) {
  BaseType_t wake=pdFALSE;
  xSemaphoreGiveFromISR(copyComplete,&wake);
  return wake==pdTRUE;
}
void initializeCopier() {
  copyComplete=xSemaphoreCreateBinary();
  ESP_ERROR_CHECK(copyComplete?ESP_OK:ESP_ERR_NO_MEM);
  async_memcpy_config_t config{};
  config.backlog=1;config.dma_burst_size=128;
  ESP_ERROR_CHECK(esp_async_memcpy_install_gdma_axi(&config,&copier));
  ppa_client_config_t graphics{};graphics.oper_type=PPA_OPERATION_SRM;graphics.max_pending_trans_num=1;graphics.data_burst_length=PPA_DATA_BURST_LENGTH_128;
  ESP_ERROR_CHECK(ppa_register_client(&graphics,&graphicsCopier));
  ESP_ERROR_CHECK(esp_cache_get_alignment(MALLOC_CAP_SPIRAM|MALLOC_CAP_DMA,&graphicsAlignment));
}
bool graphicsCopy(uint16_t *destination,const uint16_t *source,size_t count){
  if(!graphicsCopier||!ppaEnabled||count%720||count<720)return false;
  uint16_t *base=nullptr;
  uintptr_t address=reinterpret_cast<uintptr_t>(destination),bytes=count*2;
  for(auto candidate:{buffers[0],buffers[1],buffers[2],extraCopyTarget}){uintptr_t begin=reinterpret_cast<uintptr_t>(candidate);if(candidate&&address>=begin&&address+bytes<=begin+720*1280*2&&(address-begin)%(720*2)==0){base=candidate;break;}}
  if(!base||reinterpret_cast<uintptr_t>(base)%graphicsAlignment)return false;
  unsigned rows=count/720;
  ppa_srm_oper_config_t operation{};
  operation.in.buffer=source;operation.in.pic_w=operation.in.block_w=720;operation.in.pic_h=operation.in.block_h=rows;operation.in.srm_cm=PPA_SRM_COLOR_MODE_RGB565;
  operation.out.buffer=base;operation.out.buffer_size=720*1280*2;operation.out.pic_w=720;operation.out.pic_h=1280;operation.out.block_offset_y=(destination-base)/720;operation.out.srm_cm=PPA_SRM_COLOR_MODE_RGB565;
  operation.rotation_angle=PPA_SRM_ROTATION_ANGLE_0;operation.scale_x=operation.scale_y=1.0f;operation.mode=PPA_TRANS_MODE_BLOCKING;
  // PPA invalidates complete destination cache lines. Preserve any neighboring
  // CPU-painted pixels sharing the first or last partial cache line.
  // Whole rows inside the block will be overwritten. Only the two boundary
  // cache lines can contain neighboring pixels that must survive invalidation.
  uintptr_t firstLine=address&~(graphicsAlignment-1),end=address+bytes,lastLine=end&~(graphicsAlignment-1);
  if(address!=firstLine)ESP_ERROR_CHECK(esp_cache_msync(reinterpret_cast<void *>(firstLine),graphicsAlignment,ESP_CACHE_MSYNC_FLAG_DIR_C2M));
  if(end!=lastLine&&lastLine!=firstLine)ESP_ERROR_CHECK(esp_cache_msync(reinterpret_cast<void *>(lastLine),graphicsAlignment,ESP_CACHE_MSYNC_FLAG_DIR_C2M));
  ESP_ERROR_CHECK(ppa_do_scale_rotate_mirror(graphicsCopier,&operation));return true;
}
bool IRAM_ATTR completed(esp_lcd_panel_handle_t,esp_lcd_dpi_panel_event_data_t *,void *) {
  BaseType_t wake=pdFALSE;
  const uint32_t now=uint32_t(esp_timer_get_time());
  const uint32_t previous=scanoutLastUs.exchange(now,std::memory_order_relaxed);
  if(previous){const uint32_t elapsed=now-previous;scanoutPeriodUs.store(elapsed,std::memory_order_relaxed);
    unsigned bucket=elapsed/250;if(bucket>127)bucket=127;
    scanoutIntervals[bucket].fetch_add(1,std::memory_order_relaxed);
    const uint32_t maximum=scanoutMaxUs.load(std::memory_order_relaxed);if(elapsed>maximum)scanoutMaxUs.store(elapsed,std::memory_order_relaxed);}
  completedFrames.fetch_add(1,std::memory_order_release);
  xSemaphoreGiveFromISR(frameComplete,&wake);
  return wake==pdTRUE;
}
bool IRAM_ATTR vsync(esp_lcd_panel_handle_t,esp_lcd_dpi_panel_event_data_t *,void *) { return false; }
static esp_lcd_dpi_panel_config_t physicalConfig(){
  esp_lcd_dpi_panel_config_t config{};
  config.dpi_clk_src=MIPI_DSI_DPI_CLK_SRC_DEFAULT;
  // Preserve the working Waveshare HX8394 timing profile. The hardware clock
  // divider rounds the requested 58 MHz to 60 MHz on this board.
  config.dpi_clock_freq_mhz=58;
  config.pixel_format=LCD_COLOR_PIXEL_FORMAT_RGB565;
  config.num_fbs=3;
  config.video_timing={720,1280,20,20,40,4,10,24};
  return config;
}
static void resetPhysicalLcd(){
  // HX8394 reset is active HIGH: release, assert, release and settle.
  // GPIO27 is configured once in begin(), before the USB host starts. The P4
  // SDK hal/esp32p4/include/hal/gpio_ll.h gpio_ll_func_sel() assumes default
  // PHY routing and disables USB_WRAP pads when GPIO26/27 are reconfigured,
  // including our active FS host remapped to GPIO24/25. Wake only toggles it.
  digitalWrite(27,LOW);delay(10);
  digitalWrite(27,HIGH);delay(10);digitalWrite(27,LOW);delay(120);
}
static esp_err_t destroyLink(){
  // DPI owns DMA and references this link. Its destructor must finish first.
  if(panel)return ESP_ERR_INVALID_STATE;
  if(dbiIo){
    const auto result=esp_lcd_panel_io_del(dbiIo);
    if(result!=ESP_OK)return result;
    dbiIo=nullptr;
  }
  if(dsiBus){
    const auto result=esp_lcd_del_dsi_bus(dsiBus);
    if(result!=ESP_OK)return result;
    dsiBus=nullptr;
  }
  return ESP_OK;
}
static esp_err_t createLink(){
  // Also clean a partially created/deleted link from a failed restore. A fresh
  // public bus constructor resets the host/bridge and selects command mode.
  auto result=destroyLink();
  if(result!=ESP_OK)return result;
  esp_lcd_dsi_bus_config_t busConfig{};
  busConfig.bus_id=0;busConfig.num_data_lanes=2;
  // The legacy PHY alias aborts on rev3; preserve the working XTAL reference.
  busConfig.phy_clk_src=MIPI_DSI_PHY_PLLREF_CLK_SRC_DEFAULT;
  busConfig.lane_bit_rate_mbps=700;
  result=esp_lcd_new_dsi_bus(&busConfig,&dsiBus);
  if(result!=ESP_OK)return result;
  esp_lcd_dbi_io_config_t ioConfig{};
  ioConfig.lcd_cmd_bits=8;ioConfig.lcd_param_bits=8;
  result=esp_lcd_new_panel_io_dbi(dsiBus,&ioConfig,&dbiIo);
  if(result!=ESP_OK)destroyLink();
  return result;
}
static esp_err_t createPhysicalPanel(const uint16_t *seed,bool initializeLcd,
                                     esp_lcd_panel_handle_t &created,uint16_t *createdBuffers[3]){
  esp_lcd_panel_handle_t candidate=nullptr;
  auto config=physicalConfig();
  auto result=esp_lcd_new_panel_dpi(dsiBus,&config,&candidate);
  if(result!=ESP_OK)return result;
  if(initializeLcd)for(const auto &command:vendor_specific_init_default){
    result=esp_lcd_panel_io_tx_param(dbiIo,command.cmd,command.data,command.data_bytes);
    if(result!=ESP_OK)break;
    if(command.delay_ms)delay(command.delay_ms);
  }
  if(result==ESP_OK)result=esp_lcd_dpi_panel_get_frame_buffer(candidate,3,
      reinterpret_cast<void **>(&createdBuffers[0]),reinterpret_cast<void **>(&createdBuffers[1]),reinterpret_cast<void **>(&createdBuffers[2]));
  if(result==ESP_OK)for(int i=0;i<3;++i){
    if(seed)memcpy(createdBuffers[i],seed,BoardGeometry::PANEL_PIXELS*2);
    else memset(createdBuffers[i],0,BoardGeometry::PANEL_PIXELS*2);
    result=esp_cache_msync(createdBuffers[i],BoardGeometry::PANEL_PIXELS*2,ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    if(result!=ESP_OK)break;
  }
  esp_lcd_dpi_panel_event_callbacks_t callbacks{};
  callbacks.on_frame_buf_complete=completed;
  callbacks.on_vsync=vsync;
  if(result==ESP_OK)result=esp_lcd_dpi_panel_register_event_callbacks(candidate,&callbacks,nullptr);
  if(result==ESP_OK)result=esp_lcd_panel_init(candidate);
  if(result!=ESP_OK){
    esp_lcd_panel_del(candidate);
    for(int i=0;i<3;++i)createdBuffers[i]=nullptr;
    return result;
  }
  created=candidate;
  LcdBusGuard::protectScanout();
  return ESP_OK;
}
void begin() {
  LcdBusGuard::begin();
  // LCD-5 uses non-inverted 5 kHz / 10-bit backlight PWM (vendor profile).
  ESP_ERROR_CHECK(ledcAttach(BACKLIGHT_PIN,5000,10)?ESP_OK:ESP_FAIL);
  ESP_ERROR_CHECK(ledcOutputInvert(BACKLIGHT_PIN,false)?ESP_OK:ESP_FAIL);
  setBrightness(100);
  pinMode(27,OUTPUT);
  resetPhysicalLcd();
  esp_ldo_channel_config_t power{};power.chan_id=3;power.voltage_mv=2500;
  ESP_ERROR_CHECK(esp_ldo_acquire_channel(&power,&phyPower));
  ESP_ERROR_CHECK(createLink());
  frameComplete=xSemaphoreCreateBinary();
  ESP_ERROR_CHECK(frameComplete?ESP_OK:ESP_ERR_NO_MEM);
  ESP_ERROR_CHECK(createPhysicalPanel(nullptr,true,panel,scanoutBuffers));
  for(int i=0;i<3;++i)buffers[i]=scanoutBuffers[i]+BoardGeometry::SCENE_OFFSET;
  lastPresented=buffers[0];
  Serial.println("DISPLAY: HX8394 720x1280 / full rectangular scene / triple buffered");
}
__attribute__((optimize("O3,no-tree-loop-distribute-patterns")))
void copyPixels(uint16_t *destination,const uint16_t *source,size_t count) {
  uint32_t copyAt=micros();++copyCalls;copyPixelsCount+=count;
  if(graphicsCopy(destination,source,count)){copyUs+=uint32_t(micros()-copyAt);return;}
  if(copier&&count>=2048&&!(reinterpret_cast<uintptr_t>(destination)&15)&&
      !(reinterpret_cast<uintptr_t>(source)&15)&&!((count*2)&15)) {
    // IDF flushes source cache and invalidates/merges destination cache lines.
    // Wait for completion before either buffer is accessed by the renderer.
    esp_err_t result=esp_async_memcpy(copier,destination,const_cast<uint16_t *>(source),count*2,copied,nullptr);
    if(result==ESP_ERR_NO_MEM){memcpy(destination,source,count*2);copyUs+=uint32_t(micros()-copyAt);return;}
    ESP_ERROR_CHECK(result);
    if(xSemaphoreTake(copyComplete,pdMS_TO_TICKS(200))!=pdTRUE)ESP_ERROR_CHECK(ESP_ERR_TIMEOUT);
    copyUs+=uint32_t(micros()-copyAt);return;
  }
  // All frame/scene buffers and row strides are 32-bit aligned.
  auto *out=reinterpret_cast<uint32_t *>(destination);
  const auto *in=reinterpret_cast<const uint32_t *>(source);
  for(size_t i=0;i<count/2;++i)out[i]=in[i];
  if(count&1)destination[count-1]=source[count-1];
  copyUs+=uint32_t(micros()-copyAt);
}
static esp_err_t submitPhysical(const uint16_t *pixels,int index){
  if(!panel||index<0||index>=3||index==retirement.requested)return ESP_ERR_INVALID_STATE;
  const auto result=esp_lcd_panel_draw_bitmap(panel,0,0,BoardGeometry::PANEL_WIDTH,BoardGeometry::PANEL_HEIGHT,
      pixels-BoardGeometry::SCENE_OFFSET);
  if(result!=ESP_OK)return result;
  retirement.submitted(index,completedFrames.load(std::memory_order_acquire));
  return ESP_OK;
}
void present(const uint16_t *pixels) {
  int index=-1;for(int i=0;i<3;++i)if(pixels==buffers[i])index=i;
  ESP_ERROR_CHECK(index>=0?ESP_OK:ESP_ERR_INVALID_ARG);
  if(remote.load()){
    // Same native image/capture contract, with no LCD queue or scanout DMA.
    ESP_ERROR_CHECK(esp_cache_msync(const_cast<uint16_t *>(pixels)-BoardGeometry::SCENE_OFFSET,
        BoardGeometry::PANEL_PIXELS*2,ESP_CACHE_MSYNC_FLAG_DIR_C2M));
    lastPresented=pixels;
    renderStartedUs=0;
    return;
  }
  uint32_t phaseWait=0;
  if(phaseStablePresent&&renderStartedUs&&panel){
    const uint32_t phaseStart=micros(),target=renderStartedFrame+2;
    const auto expectedPanel=panel;
    // Raster cost lies near the second refresh boundary. Publishing whenever
    // it finishes alternates N+1/N+2 latch phases and produces visible 3/1 hold
    // pairs. Yield until N+2, then queue early in that same phase; the driver's
    // next DMA boundary latches it at N+3. The following render can start right
    // away because frameDue's existing N+2 deadline has also arrived.
    while(int32_t(completedFrames.load(std::memory_order_acquire)-target)<0){
      if(remoteActive()||panel!=expectedPanel)break;
      // Bound total render+phase time rather than adding a 50 ms wait after an
      // expensive raster. No spin-wait; speaker and USB tasks can run freely.
      if(uint32_t(micros()-renderStartedUs)>=50000){++phaseTimeouts;break;}
      xSemaphoreTake(frameComplete,std::max<TickType_t>(1,pdMS_TO_TICKS(2)));
    }
    phaseWait=micros()-phaseStart;phaseWaitTimes.add(phaseWait);
    if(int32_t(completedFrames.load(std::memory_order_acquire)-target)>0)++phaseLate;
  }
  const uint32_t submitAt=micros();
  // pixels is a driver-owned framebuffer, kept immutable until latched.
  // draw_bitmap recognizes the driver-owned buffer, flushes its cache, and
  // queues it directly (no copy into the live scanout buffer).
  ESP_ERROR_CHECK(submitPhysical(pixels,index));
  const uint32_t now=micros(),frame=completedFrames.load(std::memory_order_acquire);
  submitTimes.add(now-submitAt);
  if(renderStartedUs)renderTimes.add(uint32_t(now-renderStartedUs)-phaseWait);
  if(lastPresentUs){
    const uint32_t interval=now-lastPresentUs,held=frame-lastPresentFrame;
    frameIntervals.add(interval);++holdFrames[held<8?held:7];
    if(held>2)++latePresents;
  }
  lastPresentUs=now;lastPresentFrame=frame;renderStartedUs=0;
  // Snapshot AFTER draw_bitmap publishes its request. Even an ISR which
  // sampled the old request just before submission is covered by this horizon.
  lastPresented=pixels;
}
void acquireBackBuffer(){
  uint32_t start=micros();
  for(;;){
    const int scanoutIndex=remote.load()?borrowedPhysical:back;
    if(scanoutIndex>=0&&!retirement.writable(scanoutIndex,completedFrames.load(std::memory_order_acquire))){
      if(xSemaphoreTake(frameComplete,pdMS_TO_TICKS(200))!=pdTRUE)ESP_ERROR_CHECK(ESP_ERR_TIMEOUT);
      continue;
    }
    if(VideoRemote::claimRender(buffers[back]))break;
    vTaskDelay(1);
  }
  reuseWaitUs+=uint32_t(micros()-start);
  if(!remoteActive())reuseTimes.add(uint32_t(micros()-start));
  renderStartedUs=micros();
  renderStartedFrame=completedFrames.load(std::memory_order_acquire);
}
static void freeRemoteBuffers(){
  for(auto &buffer:remoteBuffers){if(buffer)heap_caps_free(buffer);buffer=nullptr;}
}
static bool waitPhysicalBack(int index){
  const uint32_t began=millis();
  while(uint32_t(millis()-began)<250){
    if(retirement.writable(index,completedFrames.load(std::memory_order_acquire))&&
       VideoRemote::claimRender(buffers[index]))return true;
    xSemaphoreTake(frameComplete,pdMS_TO_TICKS(10));
  }
  return false;
}
bool remoteActive(){return remote.load(std::memory_order_acquire);}
bool remoteBlank(){return blanked.load(std::memory_order_acquire);}
bool remoteOffscreen(){return remoteActive()&&offscreenRendering.load(std::memory_order_acquire);}
bool remoteForVideo(){return remoteActive()&&videoOwner;}
static uint16_t *newRemoteBuffer(const uint16_t *scene){
  constexpr size_t bytes=BoardGeometry::PANEL_PIXELS*2;
  auto *buffer=static_cast<uint16_t *>(heap_caps_aligned_alloc(graphicsAlignment,bytes,
      MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT|MALLOC_CAP_DMA));
  if(!buffer)return nullptr;
  if(scene)memcpy(buffer,scene-BoardGeometry::SCENE_OFFSET,bytes);
  else memset(buffer,0,bytes);
  if(esp_cache_msync(buffer,bytes,ESP_CACHE_MSYNC_FLAG_DIR_C2M)!=ESP_OK){
    heap_caps_free(buffer);return nullptr;
  }
  return buffer;
}
static void mapSingleScene(const uint16_t *scene){
  for(auto &buffer:buffers)buffer=const_cast<uint16_t *>(scene);
  lastPresented=scene;renderBufferCount=1;back=0;
}
static void retainLastScene(){
  uint16_t *keep=nullptr;
  for(auto &buffer:remoteBuffers){
    if(buffer&&buffer+BoardGeometry::SCENE_OFFSET==lastPresented)keep=buffer;
    else if(buffer)heap_caps_free(buffer);
    buffer=nullptr;
  }
  remoteBuffers[0]=keep;
  mapSingleScene(lastPresented);
}
// Main task, capture held. Changing viewers while the panel sleeps must not
// wake the panel or allocate its three scanout buffers merely to retire them.
bool setRemoteRendering(bool renderOffscreen){
  videoOwner=renderOffscreen;
  if(!renderOffscreen){
    retainLastScene();offscreenRendering.store(false,std::memory_order_release);return true;
  }
  if(remoteBlank()&&!lastPresented){
    remoteBuffers[0]=newRemoteBuffer(nullptr);
    if(!remoteBuffers[0]){offscreenRendering.store(false,std::memory_order_release);return false;}
    mapSingleScene(remoteBuffers[0]+BoardGeometry::SCENE_OFFSET);
  }
  // A second surface lets rendering overlap the encoder's pinned input.
  // It is optional, and allocated only after the driver releases its ring.
  if(remoteBlank()&&renderBufferCount==1){
    remoteBuffers[1]=newRemoteBuffer(lastPresented);
    if(remoteBuffers[1]){buffers[1]=remoteBuffers[1]+BoardGeometry::SCENE_OFFSET;renderBufferCount=2;back=1;}
  }
  offscreenRendering.store(lastPresented!=nullptr,std::memory_order_release);
  return lastPresented!=nullptr;
}
bool enterRemote(void (*drawNotice)(uint16_t *),bool renderOffscreen){
  // Main-loop only, with video capture held and no pinned/rendering input.
  if(remoteActive())return setRemoteRendering(renderOffscreen);
  if(!panel||!lastPresented||!drawNotice||!frameComplete)return false;
  const int notice=back;
  if(!waitPhysicalBack(notice))return false;
  const int previous=retirement.requested;
  remoteBuffers[0]=newRemoteBuffer(lastPresented);
  drawNotice(buffers[notice]);
  if(submitPhysical(buffers[notice],notice)!=ESP_OK){freeRemoteBuffers();return false;}
  physicalBack=(notice+1)%3;
  savedBrightness=brightnessPercent>=0?brightnessPercent:100;
  borrowedPhysical=remoteBuffers[0]?-1:previous;
  mapSingleScene(remoteBuffers[0]?remoteBuffers[0]+BoardGeometry::SCENE_OFFSET:lastPresented);
  blanked=false;
  videoOwner=renderOffscreen;
  offscreenRendering.store(renderOffscreen,std::memory_order_release);
  remote.store(true,std::memory_order_release);
  resetCadence();
  Serial.printf("DISPLAY: remote %s; notice with %s scene\n",renderOffscreen?"H.264":"raw",borrowedPhysical<0?"owned":"retiring physical");
  return true;
}
bool blankRemote(){
  if(!remoteActive())return false;
  // A previous DBI/DSI deletion may have failed after DPI was stopped. Retry
  // that public cleanup instead of acknowledging a partially deleted link.
  if(remoteBlank()){
    if(destroyLink()!=ESP_OK)return false;
    return !videoOwner||remoteOffscreen()||setRemoteRendering(true);
  }
  if(!panel||!tryBrightness(0))return false;
  // Stop DMA/IRQs and free the physical ring before deleting DBI and the bus.
  // Keeping only the DPI object stopped leaves host/bridge phase state alive.
  // The PHY supply LDO and the independent touch interface stay available.
  LcdBusGuard::setScanoutExpected(false);
  const auto result=esp_lcd_panel_del(panel);
  if(result!=ESP_OK){
    LcdBusGuard::setScanoutExpected(true);
    tryBrightness(savedBrightness);
    Serial.printf("DISPLAY: standby failed %d\n",int(result));
    return false;
  }
  panel=nullptr;
  for(auto &buffer:scanoutBuffers)buffer=nullptr;
  if(borrowedPhysical>=0){
    borrowedPhysical=-1;mapSingleScene(nullptr);
    offscreenRendering.store(false,std::memory_order_release);
  }
  blanked.store(true,std::memory_order_release);
  const auto linkResult=destroyLink();
  if(linkResult!=ESP_OK){
    Serial.printf("DISPLAY: standby link cleanup failed %d; offscreen view retained\n",int(linkResult));
    return false;
  }
  const bool ready=!videoOwner||setRemoteRendering(true);
  Serial.printf("DISPLAY: remote standby; physical link deleted, render surfaces=%d\n",remoteOffscreen()?renderBufferCount:0);
  return ready;
}
bool updateStandbyReady(){return remoteActive()&&remoteBlank()&&!panel&&!dbiIo&&!dsiBus;}
bool showUpdateNotice(void (*drawNotice)(uint16_t *)){
  if(remoteActive()&&remoteBlank()){setRemoteRendering(false);return blankRemote()&&updateStandbyReady();}
  // Notice mode may own the previous H.264 offscreen ring. Restore physical
  // ownership before changing it to the one-snapshot maintenance contract.
  // This branch never runs when the LCD was already asleep.
  if(remoteActive()&&!exitRemote())return false;
  return enterRemote(drawNotice,false);
}
bool exitRemote(){
  // The caller must clear the encoder's old pointers before resuming capture.
  if(!remoteActive())return true;
  if(remoteBlank()){
    // Capture is held and no DMA references the offscreen ring. Only the last
    // complete picture is needed to seed the new scanout ring. Release the
    // two scratch frames before the DPI driver asks for three large blocks.
    // Keep a valid read-only snapshot even if panel construction needs a retry.
    retainLastScene();
    offscreenRendering.store(false,std::memory_order_release);
    esp_lcd_panel_handle_t restored=nullptr;
    uint16_t *restoredBuffers[3]{};
    completedFrames.store(0,std::memory_order_release);
    scanoutLastUs=0;
    while(xSemaphoreTake(frameComplete,0)==pdTRUE){}
    const auto linkResult=createLink();
    if(linkResult!=ESP_OK){
      Serial.printf("DISPLAY: resume link failed %d; offscreen view retained\n",int(linkResult));
      return false;
    }
    // Recreate both ends of the stopped stream: the public bus constructor
    // resets the host/bridge, then reset HX8394 and replay its full vendor
    // setup. Resetting only the panel can retain a wrapped host scan phase.
    // Notice mode keeps its stream alive and skips all link/reset work.
    resetPhysicalLcd();
    const auto result=createPhysicalPanel(lastPresented?lastPresented-BoardGeometry::SCENE_OFFSET:nullptr,
                                          true,restored,restoredBuffers);
    if(result!=ESP_OK){
      destroyLink();
      // In a fragmented heap the last snapshot can occupy the only block
      // large enough for the third driver buffer. Render a fresh local scene
      // on the next attempt; never keep local control dependent on this copy.
      if(result==ESP_ERR_NO_MEM&&lastPresented){freeRemoteBuffers();mapSingleScene(nullptr);}
      Serial.printf("DISPLAY: resume failed %d; offscreen view retained\n",int(result));
      return false;
    }
    if(!tryBrightness(savedBrightness)){
      esp_lcd_panel_del(restored);
      destroyLink();
      Serial.println("DISPLAY: resume backlight failed; offscreen view retained");
      return false;
    }
    panel=restored;
    for(int i=0;i<3;++i)scanoutBuffers[i]=restoredBuffers[i];
    retirement=ScanoutRetirement{};
    back=physicalBack=1;
    LcdBusGuard::setScanoutExpected(true);
  }else{
    if(!panel)return false;
    // Notice mode kept the DMA ring and its retirement horizons intact.
    back=physicalBack;
  }
  borrowedPhysical=-1;renderBufferCount=3;videoOwner=false;
  for(int i=0;i<3;++i)buffers[i]=scanoutBuffers[i]+BoardGeometry::SCENE_OFFSET;
  lastPresented=buffers[retirement.requested];
  blanked=false;
  remote.store(false,std::memory_order_release);
  resetCadence();
  offscreenRendering.store(false,std::memory_order_release);
  freeRemoteBuffers();
  Serial.println("DISPLAY: local scanout restored");
  return true;
}
}
