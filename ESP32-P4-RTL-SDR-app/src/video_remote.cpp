// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_remote.h"
#include "capture_maintenance.h"
#include "media_quiesce_policy.h"
#include "web_remote.h"
#include "video_rtc.h"
#include "receiver.h"
#include "lcd_bus_guard.h"
#include "h264_rc_fix.h"
#include "video_quality.h"
#include <Arduino.h>
#include <atomic>
#include <cJSON.h>
#include <soc/hp_sys_clkrst_struct.h>

#include <esp_rom_sys.h>
#include <esp_cache.h>
#include <esp_heap_caps.h>
#include <esp_h264_enc_single_hw.h>
#include <esp_h264_enc_param.h>
#include <esp_h264_enc_param_hw.h>
#include <lwip/sockets.h>
#include <lwip/tcp.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
namespace VideoRemote {
constexpr unsigned W=1280,H=720,FPS=30,RAW=W*H*2,ENCODE_CAP=512*1024-64,TX=512*1024;
constexpr uint32_t KEYFRAME_MS=5000,TX_MAX_AGE_MS=5000,TX_MAX_STALL_MS=2500;
static httpd_handle_t server;
static bool (*auth)(httpd_req_t *,bool);
static QueueHandle_t taps;
static TaskHandle_t encoderTask;
static std::atomic<int> stage{0}; // 0 idle, 2 reserving, 3 input, 4 encoding, 5 output, 6 publishing
static std::atomic<bool> connected{false},initialized{false},encoderReady{false};
static MediaQuiesce::WorkerResource encoderResource;
static std::atomic<uintptr_t> pinned{0};
static std::atomic<uint32_t> session{0},encoded{0},errors{0},captureUs{0},encodeUs{0},lastBytes{0};
static std::atomic<uint32_t> bitrate{4000000};
static std::atomic<uint32_t> tcpBitrate{1000000};
static const uint16_t *input;
static uint8_t *output,*tx;
static std::atomic<uint32_t> skipped{0};
static portMUX_TYPE pixelsMux=portMUX_INITIALIZER_UNLOCKED;
static const uint16_t *rendering=nullptr,*latestPixels=nullptr;
static uint32_t latestAt=0,latestRawSequence=0,acceptedRawSequence=0;
static std::atomic<uint32_t> skippedWritebacks{0},openUs{0};
static std::atomic<bool> roiEnabled{false};
static std::atomic<int> videoQp{38},videoTextQp{42};
static std::atomic<bool> forceKey{false};
static std::atomic<bool> localTakeover{false},captureHeld{false},displayIsRemote{false},displayIsBlank{false},displayFailed{false};
static std::atomic<int> selectedLcdMode{int(LcdMode::Standby)};
static const char *lcdModeName(){return selectedLcdMode==int(LcdMode::Mirror)?"mirror":selectedLcdMode==int(LcdMode::Notice)?"notice":"standby";}

struct ViewerSession {
  uint32_t id=0;
  bool rtc=false;
  bool operator==(const ViewerSession &other) const {return id==other.id&&rtc==other.rtc;}
};
static ViewerSession frameSession;
static uint32_t frameAt,frameSequence=0,frameBytes=0,frameEncodeUs=0;
static bool frameKey;
static int fd=-1;
static size_t used=0,sent=0;
static unsigned credit=0;static bool closing=false;
static uint32_t progressAt=0,queuedAt=0,requestedAt=0,lastSentAt=0,lastSentSequence=0;
static uint32_t tcpCutAt=0,tcpRiseAt=0;
static int lastSendError=0;
static bool firstAuPending=false,bootstrapInFlight=false;
static uint32_t bootstrapWriteAt=0;
static bool viewerActive(){return !CaptureMaintenance::uploading()&&(connected||VideoRtc::active());}
static void requestLatest(ViewerSession viewer);
static bool canStartVideo(){return lcdMode()==LcdMode::Standby||LcdBusGuard::videoAllowed();}
static constexpr uint32_t rtcIntervalMs(uint32_t previous,int qp,uint32_t bytes,uint32_t rate){
  const uint32_t target=qp==VideoQuality::Controller::MAX_QP?
    std::clamp<uint32_t>(uint64_t(bytes)*8800/rate,1000/FPS,200):1000/FPS;
  return target>=previous?target:target+(previous-target)*3/4;
}
static_assert(rtcIntervalMs(33,50,10000,1000000)==88);
static_assert(rtcIntervalMs(33,50,100000,1000000)==200);
static_assert(rtcIntervalMs(200,49,10000,1000000)==158);
static void retire(){if(fd>=0&&!closing){Serial.printf("H264: retiring stalled/oversize connection age=%lu progressAge=%lu sent=%u/%u errno=%d\n",(unsigned long)(millis()-queuedAt),(unsigned long)(millis()-progressAt),unsigned(sent),unsigned(used),lastSendError);closing=true;if(httpd_sess_trigger_close(server,fd)!=ESP_OK)shutdown(fd,SHUT_RDWR);}}
static bool flush(){
  if(fd<0||closing)return false;
  if(sent==used){used=sent=0;return true;}
  const uint32_t now=millis(),age=now-queuedAt;
  // A target bitrate is a ceiling, not a promise about this Wi-Fi path.
  // Adapt compression before a slow TCP window builds seconds of references.
  if(age>120&&uint32_t(now-tcpCutAt)>=250){tcpBitrate=std::max<uint32_t>(500000,tcpBitrate.load()*4/5);tcpCutAt=tcpRiseAt=now;}
  // A trickling TCP socket must not accumulate seconds of old video merely
  // because each small write makes progress. Never truncate a partial WS AU.
  if(uint32_t(now-progressAt)>(bootstrapInFlight?7000u:TX_MAX_STALL_MS)||age>(bootstrapInFlight?9000u:TX_MAX_AGE_MS)){retire();return false;}
  // Keep individual writes below the SDK's 16 KiB TCP send buffer. A large
  // IDR remains one WebSocket message, assembled over bounded TCP writes.
  // The first IDR shares a cold TCP path with page assets. Pace only this AU;
  // a short retransmission must not throw away the only decodable picture.
  if(bootstrapInFlight&&uint32_t(now-bootstrapWriteAt)<6)return true;
  int n=send(fd,tx+sent,std::min<size_t>(used-sent,bootstrapInFlight?2048:4096),MSG_DONTWAIT);
  if(n>0&&bootstrapInFlight){bootstrapWriteAt=now;if(sent+size_t(n)==used)bootstrapInFlight=false;}
  lastSendError=n<0?errno:0;
  if(n>0){httpd_sess_update_lru_counter(server,fd);sent+=n;progressAt=millis();if(sent==used){if(age<80&&uint32_t(now-tcpRiseAt)>=1500){tcpBitrate=std::min<uint32_t>(bitrate.load(),tcpBitrate.load()+std::max<uint32_t>(25000,tcpBitrate.load()/20));tcpRiseAt=now;}used=sent=0;}}
  else if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR||errno==ENOMEM||errno==ENOBUFS))return true;
  else {retire();return false;}
  return true;
}
static int queueSend(httpd_handle_t,int socket,const char *data,size_t size,int){
  if(socket!=fd||closing||size>TX-(used-sent))return HTTPD_SOCK_ERR_FAIL;
  if(sent){memmove(tx,tx+sent,used-sent);used-=sent;sent=0;}
  if(!used)queuedAt=progressAt=millis();memcpy(tx+used,data,size);used+=size;
  return flush()?int(size):HTTPD_SOCK_ERR_FAIL;
}
static esp_err_t response(httpd_req_t *r,const char *status,const char *message){httpd_resp_set_status(r,status);httpd_resp_set_type(r,"application/json");httpd_resp_set_hdr(r,"Cache-Control","no-store");return httpd_resp_send(r,message,HTTPD_RESP_USE_STRLEN);}
static esp_err_t before(httpd_req_t *r){
  if(!auth(r,false)){response(r,"403 Forbidden","{\"message\":\"Use the local device address.\"}");return ESP_FAIL;}
  if(localControl()){response(r,"423 Locked","{\"localTakeover\":true,\"message\":\"Local control. Press RECONNECT to request video.\"}");return ESP_FAIL;}
  if(WebRemote::hasViewer()){response(r,"409 Conflict","{\"message\":\"The spectrum viewer is in use. Close it before starting video.\"}");return ESP_FAIL;}
  if(!canStartVideo()){response(r,"503 Service Unavailable","{\"message\":\"LCD scanout fault. Select standby to start video.\"}");return ESP_FAIL;}
  if(fd>=0||VideoRtc::active()){response(r,"409 Conflict","{\"message\":\"One H.264 viewer at a time. Close the other video tab.\"}");return ESP_FAIL;}
  return ESP_OK;
}
static esp_err_t after(httpd_req_t *r){
  if(localControl()||WebRemote::hasViewer())return ESP_FAIL;
  fd=httpd_req_to_sockfd(r);int yes=1;setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&yes,sizeof(yes));
  // A viewer can vanish even before there is a first encoded frame to send.
  // Let TCP retire that dead socket and restore availability for the LCD.
  int idle=8,interval=3,count=3;
  setsockopt(fd,SOL_SOCKET,SO_KEEPALIVE,&yes,sizeof(yes));
  setsockopt(fd,IPPROTO_TCP,TCP_KEEPIDLE,&idle,sizeof(idle));
  setsockopt(fd,IPPROTO_TCP,TCP_KEEPINTVL,&interval,sizeof(interval));
  setsockopt(fd,IPPROTO_TCP,TCP_KEEPCNT,&count,sizeof(count));
  if(httpd_sess_set_send_override(server,fd,queueSend)!=ESP_OK){fd=-1;return ESP_FAIL;}
  used=sent=0;closing=false;credit=4;lastSentAt=lastSentSequence=0;requestedAt=0;
  firstAuPending=true;bootstrapInFlight=false;bootstrapWriteAt=0;
  tcpBitrate=std::min<uint32_t>(1000000,bitrate.load());tcpCutAt=tcpRiseAt=millis();++session;forceKey=true;connected=true;return ESP_OK;
}
static esp_err_t websocket(httpd_req_t *r){
  if(r->method==HTTP_GET)return ESP_FAIL;
  httpd_ws_frame_t p{};if(httpd_ws_recv_frame(r,&p,0)!=ESP_OK||p.len>8)return ESP_FAIL;
  uint8_t bytes[9]{};p.payload=bytes;if(httpd_ws_recv_frame(r,&p,p.len)!=ESP_OK)return ESP_FAIL;
  if(p.type==HTTPD_WS_TYPE_TEXT&&p.len==4&&!memcmp(bytes,"next",4))credit=std::min(4u,credit+1);
  if(p.type==HTTPD_WS_TYPE_TEXT&&p.len==4&&!memcmp(bytes,"sync",4))forceKey=true;
  return ESP_OK;
}
static esp_err_t tap(httpd_req_t *r){
  if(!auth(r,true))return response(r,"403 Forbidden","{\"message\":\"Reload to authorize controls.\"}");
  if(localControl())return response(r,"423 Locked","{\"localTakeover\":true,\"message\":\"Local control. Press RECONNECT to request video.\"}");
  if(r->content_len<2||r->content_len>128)return response(r,"400 Bad Request","{\"message\":\"Invalid tap.\"}");
  char bytes[129]{};size_t got=0;while(got<r->content_len){int n=httpd_req_recv(r,bytes+got,r->content_len-got);if(n<=0)return ESP_FAIL;got+=n;}
  auto root=cJSON_Parse(bytes);auto x=cJSON_GetObjectItemCaseSensitive(root,"x"),y=cJSON_GetObjectItemCaseSensitive(root,"y"),seq=cJSON_GetObjectItemCaseSensitive(root,"sequence");
  bool valid=cJSON_IsNumber(x)&&cJSON_IsNumber(y)&&cJSON_IsNumber(seq)&&std::isfinite(x->valuedouble)&&std::isfinite(y->valuedouble)&&std::isfinite(seq->valuedouble)&&floor(seq->valuedouble)==seq->valuedouble&&seq->valuedouble>=0&&seq->valuedouble<=UINT32_MAX&&x->valuedouble==x->valueint&&y->valuedouble==y->valueint&&x->valueint>=0&&x->valueint<int(W)&&y->valueint>=0&&y->valueint<int(H);
  Tap value{};if(valid)value={x->valueint,y->valueint,millis()};
  bool fresh=valid&&(VideoRtc::active()?VideoRtc::frameFresh(uint32_t(seq->valuedouble)):(connected&&!closing&&seq->valuedouble>0&&seq->valuedouble<=lastSentSequence&&uint32_t(lastSentSequence-uint32_t(seq->valuedouble))<=16&&uint32_t(millis()-lastSentAt)<2000));
  cJSON_Delete(root);
  if(!valid)return response(r,"400 Bad Request","{\"message\":\"Tap outside the display.\"}");
  if(!fresh)return response(r,"409 Conflict","{\"message\":\"Wait for a fresh video frame before clicking.\"}");
  if(xQueueSend(taps,&value,0)!=pdTRUE)return response(r,"503 Service Unavailable","{\"message\":\"Touch queue busy.\"}");
  return response(r,"202 Accepted","{\"accepted\":true}");
}
static esp_err_t quality(httpd_req_t *r){
  if(!auth(r,true))return response(r,"403 Forbidden","{\"message\":\"Reload to authorize video controls.\"}");
  if(r->content_len<2||r->content_len>64)return response(r,"400 Bad Request","{\"message\":\"Invalid video quality.\"}");
  char body[65]{};size_t got=0;while(got<r->content_len){int n=httpd_req_recv(r,body+got,r->content_len-got);if(n<=0)return ESP_FAIL;got+=n;}
  auto root=cJSON_Parse(body);auto b=cJSON_GetObjectItemCaseSensitive(root,"bitrate"),lcd=cJSON_GetObjectItemCaseSensitive(root,"lcd"),resume=cJSON_GetObjectItemCaseSensitive(root,"resume");
  const bool one=cJSON_IsObject(root)&&cJSON_GetArraySize(root)==1;
  bool valid=one&&cJSON_IsNumber(b)&&(b->valuedouble==1000000||b->valuedouble==2000000||b->valuedouble==4000000||b->valuedouble==8000000);
  if(valid){bitrate=uint32_t(b->valuedouble);VideoRtc::setBitrate(bitrate);}
  else if(one&&cJSON_IsString(lcd)&&lcd->valuestring){
    if(!strcmp(lcd->valuestring,"mirror")){selectedLcdMode=int(LcdMode::Mirror);valid=true;}
    else if(!strcmp(lcd->valuestring,"notice")){selectedLcdMode=int(LcdMode::Notice);valid=true;}
    else if(!strcmp(lcd->valuestring,"standby")){selectedLcdMode=int(LcdMode::Standby);valid=true;}
  }else if(one&&cJSON_IsTrue(resume)){WebRemote::resumeRemoteControl();valid=true;}
  cJSON_Delete(root);
  return response(r,valid?"202 Accepted":"400 Bad Request",valid?"{\"accepted\":true}":"{\"message\":\"Choose a video bitrate, LCD mode, or explicit resume.\"}");
}
// JetKVM Mini: bound the output slot, keep source buffers immutable, and
// do not encode until a consumer has capacity. The native portrait image is
// rotated in the browser, eliminating PPA copies on the acquisition path.
static bool allocate(){
  output=(uint8_t*)heap_caps_aligned_alloc(64,ENCODE_CAP,MALLOC_CAP_SPIRAM);
  if(!output)return false;initialized=true;return true;
}
static bool setVideoQp(esp_h264_enc_param_hw_handle_t params,int qp,int textQp){
  // Six nonoverlapping tiles cover all portrait 45x80 macroblocks. Absolute
  // QP avoids the SDK's unstable automatic RC after large noisy-waterfall IDRs.
  // Startup/periodic IDRs use coarser text to bound their network burst; normal
  // P-frames refine it gradually. RF pixels and graph timing are untouched.
  esp_h264_enc_roi_cfg_t cfg{ESP_H264_ROI_MODE_FIX_QP,0};
  const int8_t dynamic=qp,text=textQp,labels=std::max(textQp,28);
  esp_h264_enc_roi_reg_t regions[]={{0,64,45,16,text,0},{0,0,3,64,text,1},{3,0,9,64,dynamic,2},{12,0,3,64,labels,3},{43,0,2,64,labels,4},{15,0,28,64,dynamic,5}};
  auto result=esp_h264_enc_hw_cfg_roi(params,cfg);
  for(auto &region:regions)if(result==ESP_H264_ERR_OK)result=esp_h264_enc_hw_set_roi_region(params,region);
  roiEnabled=result==ESP_H264_ERR_OK;
  if(!roiEnabled){cfg.roi_mode=ESP_H264_ROI_MODE_DISABLE;esp_h264_enc_hw_cfg_roi(params,cfg);}
  else {videoQp=qp;videoTextQp=textQp;}
  return roiEnabled;
}
// Claim under the same lock used by the encoder. A check followed by an
// unlocked render would allow a new encode to race the first pixel write.
bool claimRender(const uint16_t *pixels){
  portENTER_CRITICAL(&pixelsMux);bool ok=pinned.load()!=reinterpret_cast<uintptr_t>(pixels);
  if(ok)rendering=pixels;portEXIT_CRITICAL(&pixelsMux);return ok;
}
bool cleanEncoderInput(uint8_t *addr,uint32_t length){
  if(stage==4&&length==RAW&&pinned.load()==reinterpret_cast<uintptr_t>(addr)){++skippedWritebacks;return true;}return false;
}
static void worker(void *){
  esp_h264_enc_handle_t encoder=nullptr;esp_h264_enc_param_hw_handle_t params=nullptr;
  VideoQuality::Controller quality;
  ViewerSession openedSession;
  uint32_t appliedBitrate=0,lastKeyAt=0,rtcRequestedAt=0,rtcFrameInterval=1000/FPS;
  for(;;){
    if(CaptureMaintenance::uploading()){vTaskDelay(1);continue;}
    const bool watching=viewerActive();
    // Wi-Fi, SDR and the ordinary viewer start without any encoder allocation.
    const bool preparing=watching&&(!initialized||!encoder);
    if(preparing&&!encoderResource.begin([](){return CaptureMaintenance::uploading();})){vTaskDelay(1);continue;}
    if(watching&&!initialized&&!allocate()){++errors;encoderResource.finish();vTaskDelay(pdMS_TO_TICKS(1000));continue;}
    if(watching&&initialized&&!encoder){
      const uint32_t openAt=micros();
      // Same clock selection used by JetKVM Mini's P4 hardware encoder.
      HP_SYS_CLKRST.soc_clk_ctrl1.reg_h264_sys_clk_en=1;
      HP_SYS_CLKRST.peri_clk_ctrl26.reg_h264_clk_en=1;
      HP_SYS_CLKRST.peri_clk_ctrl26.reg_h264_clk_src_sel=1;esp_rom_delay_us(100);
      // Equal QP bounds select the SDK's supported fixed-QP mode: no software
      // rate-controller instance is created. Public ROI parameters adjust QP
      // between frames from measured AU sizes and receiver bitrate feedback.
      esp_h264_enc_cfg_hw_t cfg{};cfg.pic_type=ESP_H264_RAW_FMT_RGB565_LE;cfg.gop=FPS*8;cfg.fps=FPS;cfg.res={H,W};appliedBitrate=VideoRtc::active()?VideoRtc::encoderBitrate(bitrate):bitrate.load();cfg.rc={appliedBitrate,38,38};
      auto e=esp_h264_enc_hw_new(&cfg,&encoder);if(e==ESP_H264_ERR_OK)e=esp_h264_enc_open(encoder);
      if(e==ESP_H264_ERR_OK)e=esp_h264_enc_hw_get_param_hd(encoder,&params);
      if(e!=ESP_H264_ERR_OK){Serial.printf("H264 open failed %d\n",int(e));++errors;if(encoder){esp_h264_enc_del(encoder);encoder=nullptr;}if(preparing)encoderResource.finish();vTaskDelay(pdMS_TO_TICKS(1000));continue;}
      quality.reset(appliedBitrate,FPS);if(!setVideoQp(params,std::max(quality.qp(),42),42))++errors;LcdBusGuard::protectScanout();openUs=micros()-openAt;encoderReady=true;
    }
    if(preparing)encoderResource.finish();
    // RTP scheduling never waits behind HTTP signaling or a slow API client.
    // The encoder worker owns this path; HTTP poll() owns only the MSE socket.
    if(VideoRtc::active()){
      const ViewerSession rtcViewer{VideoRtc::currentSession(),true};
      if(VideoRtc::forceKeyRequested())forceKey=true;
      int complete=5;
      if(stage.compare_exchange_strong(complete,6)){
        if(!frameSession.rtc&&connected&&frameSession.id==session.load())stage=5;
        else if(!(frameSession==rtcViewer)||!frameBytes)stage=0;
        else if(uint32_t(millis()-frameAt)>250){++skipped;forceKey=true;stage=0;}
        else if(VideoRtc::ready()&&VideoRtc::submit(rtcViewer.id,output,frameBytes,frameKey,frameAt,frameSequence,H,W))stage=0;
        else stage=5;
      }
      // The encoder output and RTP slot form a bounded two-stage pipeline.
      // Overlap hardware encoding with wire delivery, retaining at most one
      // completed fresh AU while the previous one crosses the network.
      if(VideoRtc::connected()&&!VideoRtc::keyInFlight()&&encoderReady&&uint32_t(millis()-rtcRequestedAt)>=rtcFrameInterval&&stage==0){rtcRequestedAt=millis();requestLatest(rtcViewer);}
    }
    int expected=3;
    if(encoder&&stage.compare_exchange_strong(expected,4)){
      if(!encoderResource.begin([](){return CaptureMaintenance::uploading();})){pinned=0;frameBytes=0;stage=0;vTaskDelay(1);continue;}
      const uint32_t requested=frameSession.rtc?VideoRtc::encoderBitrate(bitrate.load()):std::min(tcpBitrate.load(),bitrate.load());
      const bool opening=!(openedSession==frameSession);
      if(opening){quality.reset(requested,FPS);rtcFrameInterval=1000/FPS;}
      quality.observe(0,true,requested); // Apply a rate cut before encoding its first frame.
      const bool requestedKey=forceKey.exchange(false)||opening||uint32_t(frameAt-lastKeyAt)>=KEYFRAME_MS;
      // Give each new viewer a small independently decodable first picture.
      // Subsequent P pictures refine the labels; periodic IDRs keep normal detail.
      const bool compactKey=opening||(requestedKey&&frameSession.rtc&&
        frameSession.id==VideoRtc::currentSession()&&VideoRtc::startupKeyPending());
      const auto qp=compactKey
        ?VideoQuality::FrameQuantizers{51,51,51}:VideoQuality::frameQuantizers(quality.qp(),videoTextQp.load(),requestedKey);
      if((!roiEnabled||videoQp!=qp.dynamic||videoTextQp!=qp.text)&&!setVideoQp(params,qp.dynamic,qp.text))++errors;
      if(requestedKey){
        if(esp_h264_enc_force_idr(&params->base)!=ESP_H264_ERR_OK){++errors;forceKey=true;pinned=0;frameBytes=0;stage=5;encoderResource.finish();continue;}
      }
      uint32_t at=micros();esp_h264_enc_in_frame_t in{};in.raw_data={reinterpret_cast<uint8_t*>(const_cast<uint16_t*>(input)),RAW};in.pts=frameAt;
      esp_h264_enc_out_frame_t out{};out.raw_data={output,ENCODE_CAP};
      auto e=esp_h264_enc_process(encoder,&in,&out);encodeUs=frameEncodeUs=micros()-at;
      // Hardware has finished reading. Renderer may reuse this buffer now.
      pinned=0;
      if(e!=ESP_H264_ERR_OK||!out.length||out.length>ENCODE_CAP){if(e==ESP_H264_ERR_OVERFLOW||out.length>ENCODE_CAP)quality.observe(ENCODE_CAP,false,requested);++errors;Serial.printf("H264 process failed %d bytes=%lu\n",int(e),(unsigned long)out.length);forceKey=true;frameBytes=0;}
      else {
        frameBytes=out.length;lastBytes=frameBytes;frameKey=out.frame_type==ESP_H264_FRAME_TYPE_IDR;
        if(frameKey){lastKeyAt=frameAt;openedSession=frameSession;}
        quality.observe(frameBytes,frameKey,requested);++encoded;
        if(frameSession.rtc&&!frameKey){
          // Once compression reaches its ceiling, sample fresh UI frames at
          // the link's byte budget. Include RTP/SRTP overhead. Slow down
          // immediately and recover gradually without queuing old pictures.
          rtcFrameInterval=rtcIntervalMs(rtcFrameInterval,quality.qp(),frameBytes,requested);
        }
      }
      stage=5;
      encoderResource.finish();
    }
    // Retain the first successful allocation for this boot. Its 51,904-byte
    // contiguous INTERNAL reference buffer cannot reliably be reallocated
    // after general network use fragments the heap. Idle produces no frames.
    vTaskDelay(pdMS_TO_TICKS(watching||stage.load()!=0?1:20));
  }
}
// Called AFTER LCD present has written all CPU-dirty pixels to memory.
// Publish only a completed, cache-clean frame; no pixel copy or rotation.
void capture(const uint16_t *portrait){
  portENTER_CRITICAL(&pixelsMux);rendering=nullptr;latestPixels=portrait;latestAt=millis();++latestRawSequence;portEXIT_CRITICAL(&pixelsMux);
}
static void requestLatest(ViewerSession viewer){
  if(!LcdBusGuard::videoAllowed()||captureHeld||localTakeover||CaptureMaintenance::uploading())return;
  int idle=0;if(!stage.compare_exchange_strong(idle,2))return;
  uint32_t at=micros();portENTER_CRITICAL(&pixelsMux);
  if(!captureHeld&&!localTakeover&&!CaptureMaintenance::uploading()&&encoderReady&&viewerActive()&&latestPixels&&latestPixels!=rendering&&latestRawSequence!=acceptedRawSequence){
    input=latestPixels;pinned=reinterpret_cast<uintptr_t>(input);frameAt=latestAt;frameSession=viewer;++frameSequence;acceptedRawSequence=latestRawSequence;stage=3;
  }else stage=0;
  portEXIT_CRITICAL(&pixelsMux);captureUs=micros()-at;
}
void poll(){
  if(CaptureMaintenance::uploading()){pollMaintenance();return;}
  if(localTakeover&&fd>=0)retire();
  if(VideoRtc::active())return;
  const ViewerSession mseViewer{session.load(),false};
  int complete=5;
  if(stage.compare_exchange_strong(complete,6)){
    if(frameSession.rtc&&VideoRtc::active())stage=5;
    else if(fd<0||closing||!(frameSession==mseViewer)||!frameBytes)stage=0;
    else if(uint32_t(millis()-frameAt)>250||(firstAuPending&&!frameKey)){++skipped;forceKey=true;stage=0;}
    else if(!used&&frameBytes+34<TX){
      // RFC6455 requires the shortest length form. Static/quiet captures can
      // compress below 126 bytes; browsers reject an extended length for them.
      const size_t n=frameBytes+24;size_t prefix=n<126?2:n<=65535?4:10;tx[0]=0x82;tx[1]=n<126?n:n<=65535?126:127;
      if(prefix==4){tx[2]=n>>8;tx[3]=n;}else if(prefix==10){memset(tx+2,0,4);for(unsigned i=0;i<4;++i)tx[6+i]=n>>(24-8*i);}
      auto p=tx+prefix;uint32_t magic=0x31564652;memcpy(p,&magic,4);memcpy(p+4,&frameSequence,4);memcpy(p+8,&frameAt,4);memcpy(p+12,&frameEncodeUs,4);
      uint16_t meta[]={H,W,uint16_t((frameKey?1:0)|2),FPS};memcpy(p+16,meta,8);memcpy(p+24,output,frameBytes);
      bootstrapInFlight=firstAuPending;firstAuPending=false;
      used=n+prefix;sent=0;queuedAt=progressAt=millis();lastSentAt=frameAt;lastSentSequence=frameSequence;stage=0;
    }else if(frameBytes+34>=TX){++errors;retire();stage=0;}
    else stage=5;
  }
  // TCP's bounded send buffer plus this one-AU slot provide backpressure.
  // A second per-frame application ACK window stalls on reverse-path TCP
  // retransmissions even while the viewer can still receive and decode.
  const bool consume=fd>=0&&flush()&&!used;
  if(consume&&encoderReady&&uint32_t(millis()-requestedAt)>=1000/FPS&&stage==0){requestedAt=millis();requestLatest(mseViewer);}
}
bool active(){return viewerActive()||stage.load()!=0;}
bool needsHttpPump(){return connected.load()||(stage.load()==5&&!VideoRtc::active());}
void closed(int socket){if(socket!=fd)return;fd=-1;connected=false;used=sent=0;credit=false;closing=false;}
bool nextTap(Tap &t){if(localControl()){if(taps)xQueueReset(taps);return false;}return taps&&xQueueReceive(taps,&t,0)==pdTRUE;}
bool hasViewer(){return !localControl()&&encoderReady&&(connected||VideoRtc::connected());}
LcdMode lcdMode(){return LcdMode(selectedLcdMode.load());}
bool localControl(){return localTakeover.load()||CaptureMaintenance::uploading();}
bool displayRemote(){return displayIsRemote.load();}
bool displayBlank(){return displayIsBlank.load();}
void reportDisplayState(bool remote,bool blank,bool failed){displayIsRemote=remote;displayIsBlank=blank;displayFailed=failed;}
void takeLocalControl(){localTakeover=true;forceKey=true;if(taps)xQueueReset(taps);VideoRtc::stopForLocal();Serial.println("REMOTE: local control reclaimed");}
void resumeLocalControl(){if(CaptureMaintenance::uploading())return;if(taps)xQueueReset(taps);localTakeover=false;forceKey=true;}
void pollMaintenance(){
  if(!CaptureMaintenance::uploading())return;
  // This function belongs to HTTP, just like fd/used/sent. A queued server
  // close cannot run until the current OTA handler returns; detach and stop
  // wire traffic now, then let the server clean up its socket afterward.
  const int retired=fd;fd=-1;connected=false;used=sent=0;credit=0;closing=false;
  if(retired>=0){shutdown(retired,SHUT_RDWR);httpd_sess_trigger_close(server,retired);}
  portENTER_CRITICAL(&pixelsMux);
  MediaQuiesce::cancelPendingInput(stage,[&](){
    // If the encoder won 3->4, leave its input pinned until process returns.
    pinned=0;input=nullptr;
  });
  // The encoder may have entered its output-check branch before admission was
  // blocked. Retire publication atomically; leave worker-owned metadata alone.
  MediaQuiesce::discardOutput(stage,[](){});
  portEXIT_CRITICAL(&pixelsMux);
}
bool quiescent(){return !connected.load()&&encoderResource.idle()&&!pinned.load()&&stage.load()==0&&VideoRtc::quiescent();}
bool maintenanceSelfTest(){return MediaQuiesce::selfTest();}
bool beginDisplayChange(){captureHeld=true;portENTER_CRITICAL(&pixelsMux);const bool safe=!pinned.load()&&stage.load()!=2;portEXIT_CRITICAL(&pixelsMux);return safe;}
void finishDisplayChange(){
  // The retained scene and the encoder's own reference picture remain valid
  // across LCD standby. A display-buffer swap need not inject another IDR.
  portENTER_CRITICAL(&pixelsMux);rendering=nullptr;latestPixels=nullptr;input=nullptr;captureHeld=false;portEXIT_CRITICAL(&pixelsMux);
}
void diagnostics(){Serial.printf("MEDIA QUIESCE selftest=%d uploading=%d encoderIdle=%d rtcIdle=%d stage=%d pinned=%d\n",int(maintenanceSelfTest()),int(CaptureMaintenance::uploading()),int(encoderResource.idle()),int(VideoRtc::quiescent()),stage.load(),int(pinned.load()!=0));if(initialized||viewerActive())Serial.printf("H264 clients=%d rtc=%d stage=%d frames=%lu errors=%lu captureUs=%lu encodeUs=%lu bytes=%lu skipped=%lu cleanInput=%lu openUs=%lu roi=%d bitrate=%lu rcFixes=%lu qp=%d textQp=%d\n",int(connected.load()),int(VideoRtc::active()),stage.load(),(unsigned long)encoded.load(),(unsigned long)errors.load(),(unsigned long)captureUs.load(),(unsigned long)encodeUs.load(),(unsigned long)lastBytes.load(),(unsigned long)skipped.load(),(unsigned long)skippedWritebacks.load(),(unsigned long)openUs.load(),int(roiEnabled.load()),(unsigned long)bitrate.load(),(unsigned long)rf_h264_rc_fix_count(),videoQp.load(),videoTextQp.load());VideoRtc::diagnostics();const auto lcd=LcdBusGuard::snapshot();Serial.printf("LCD monitoring=%d underruns=%lu vsyncs=%lu fifo=%lu qos=%lu/%lu enabled=%d/%d\n",lcd.monitoring,(unsigned long)lcd.underruns,(unsigned long)lcd.vsyncs,(unsigned long)lcd.fifoDepth,(unsigned long)lcd.readQos,(unsigned long)lcd.writeQos,lcd.bridgeEnabled,lcd.dpiEnabled);}
static esp_err_t stats(httpd_req_t *r){
  if(!auth(r,false))return response(r,"403 Forbidden","{}");
  httpd_resp_set_hdr(r,"X-RF-Token",WebRemote::controlToken());
  const auto lcd=LcdBusGuard::snapshot();
  char json[1024];snprintf(json,sizeof(json),"{\"now\":%lu,\"frames\":%lu,\"errors\":%lu,\"captureUs\":%lu,\"cleanInput\":%lu,\"encodeUs\":%lu,\"skipped\":%lu,\"bitrate\":%lu,\"effectiveTcpBitrate\":%lu,\"connected\":%s,\"ready\":%s,\"rtc\":%s,\"stage\":%d,\"outputCapacity\":%u,\"openUs\":%lu,\"roi\":%s,\"rcFixes\":%lu,\"qp\":%d,\"textQp\":%d,\"lcdMode\":\"%s\",\"localTakeover\":%s,\"displayRemoteActive\":%s,\"displayBlank\":%s,\"displayError\":%s,\"lcd\":{\"monitoring\":%s,\"underruns\":%lu,\"vsyncs\":%lu,\"fifo\":%lu,\"readQos\":%lu,\"writeQos\":%lu,\"faulted\":%s}}",(unsigned long)millis(),(unsigned long)encoded.load(),(unsigned long)errors.load(),(unsigned long)captureUs.load(),(unsigned long)skippedWritebacks.load(),(unsigned long)encodeUs.load(),(unsigned long)skipped.load(),(unsigned long)bitrate.load(),(unsigned long)tcpBitrate.load(),viewerActive()?"true":"false",encoderReady?"true":"false",VideoRtc::active()?"true":"false",stage.load(),ENCODE_CAP,(unsigned long)openUs.load(),roiEnabled?"true":"false",(unsigned long)rf_h264_rc_fix_count(),videoQp.load(),videoTextQp.load(),lcdModeName(),localTakeover?"true":"false",displayIsRemote?"true":"false",displayIsBlank?"true":"false",displayFailed?"true":"false",lcd.monitoring?"true":"false",(unsigned long)lcd.underruns,(unsigned long)lcd.vsyncs,(unsigned long)lcd.fifoDepth,(unsigned long)lcd.readQos,(unsigned long)lcd.writeQos,lcd.faulted?"true":"false");
  return response(r,"200 OK",json);
}
void begin(httpd_handle_t s,bool (*authorize)(httpd_req_t *,bool)){
  server=s;auth=authorize;taps=xQueueCreate(8,sizeof(Tap));tx=(uint8_t*)heap_caps_malloc(TX,MALLOC_CAP_SPIRAM);ESP_ERROR_CHECK(taps&&tx?ESP_OK:ESP_ERR_NO_MEM);
  VideoRtc::begin(server,authorize);VideoRtc::setLocalControlCheck(localControl);VideoRtc::setAdmission([](){return !connected.load()&&!WebRemote::hasViewer()&&canStartVideo()&&!localTakeover.load();});
  httpd_uri_t route{};route.uri="/video-stream";route.method=HTTP_GET;route.handler=websocket;route.is_websocket=true;route.ws_pre_handshake_cb=before;route.ws_post_handshake_cb=after;
  ESP_ERROR_CHECK(httpd_register_uri_handler(server,&route));route={};route.uri="/api/tap";route.method=HTTP_POST;route.handler=tap;ESP_ERROR_CHECK(httpd_register_uri_handler(server,&route));
  route.uri="/api/video";route.handler=quality;ESP_ERROR_CHECK(httpd_register_uri_handler(server,&route));
  route.method=HTTP_GET;route.handler=stats;ESP_ERROR_CHECK(httpd_register_uri_handler(server,&route));
  ESP_ERROR_CHECK(xTaskCreatePinnedToCore(worker,"h264-ui",6144,nullptr,3,&encoderTask,1)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
}
}

// The LCD driver's present() already performs C2M synchronization on this
// exact full framebuffer. It remains pinned and read-only through encode.
// Preserve the SDK's normal cache operations for every other buffer/range.
extern "C" void __real_esp_h264_cache_check_and_writeback(uint8_t *,uint32_t);
extern "C" void __wrap_esp_h264_cache_check_and_writeback(uint8_t *addr,uint32_t length){
  if(!VideoRemote::cleanEncoderInput(addr,length))__real_esp_h264_cache_check_and_writeback(addr,length);
}
