// SPDX-License-Identifier: GPL-3.0-or-later
#include "web_remote.h"
#include "video_remote.h"
#include "raw_rtc.h"
#include "listen_dsp.h"
#include "decode_service.h"
#include "decode_capture.h"
#include "raw_iq_capture.h"
#include "local_listen.h"
#include "capture_maintenance.h"
#include "ota_update.h"
#include "hosted_recovery_policy.h"
#include "listen_policy.h"
#include "spectrum.h"
#include "web_assets.h"
#include "settings_save.h"
#include "web_stream_policy.h"
#include "raw_spectrum_packet.h"
#include "waterfall_palette.h"
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_netif.h>
// Checked SDK patches export these only alongside their actual correction.
// A stale/unpatched archive must fail to link rather than silently regress.
extern "C" int rf_hosted_lifecycle_fix_version(void);
extern "C" int rf_sdio_handoff_fix_version(void);
extern "C" void rf_wifi_packet_diagnostics(void);
#include <Preferences.h>
#include <ESPmDNS.h>
#include <esp_sntp.h>
#include <esp_http_server.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <cJSON.h>
#include <lwip/sockets.h>
#include <lwip/tcp.h>
#include <time.h>
#include <atomic>
#include <cstring>
#include <cmath>
#include <cerrno>
#include <climits>

// Hybrid builds can retain an older SDK after an interrupted SDK rebuild.
// Refuse to ship the streaming fix unless its memory configuration is active.
#if !CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP || CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL < 32768 || CONFIG_LWIP_TCP_SND_BUF_DEFAULT > 16384
#error "Rebuild the custom SDK from performance.sdkconfig before flashing."
#endif

namespace WebRemote {
constexpr unsigned MAX_CLIENTS=3,FRAME_SLOTS=192,MAX_BINS=4096,MAX_BATCH=3,MAX_PENDING=180;
constexpr uint32_t MAX_HISTORY_AGE_MS=WebStreamPolicy::MaxHistoryAgeMs;
struct Frame {uint32_t sequence,at,revision,epoch,span,rate,interval;uint64_t center;uint16_t fft,bins,active,total,flags;uint8_t data[MAX_BINS];};
// A small sliding window covers LAN round-trip latency without allowing a
// background tab to build an unbounded TCP queue. Credits are per viewer.
constexpr unsigned STREAM_WINDOW=8;
constexpr size_t TX_CAPACITY=16384;
static_assert(4+48+MAX_BATCH*(16+MAX_BINS)<=TX_CAPACITY,"Spectrum batch must fit the bounded socket queue");
struct Client {
  int fd=-1;
  uint32_t cursor=0,stateAt=0,stateVersion=0,progressAt=0,leaseGeneration=0;
  uint32_t lastSpectrumAt=0,lastSpectrumGapMs=0,maxSpectrumGapMs=0,lastLive=0,queuedAt=0;
  uint32_t packets=0,historyRows=0,liveRows=0,skippedRows=0;
  uint64_t spectrumBytes=0,socketBytes=0;
  unsigned credit=STREAM_WINDOW;uint8_t *tx=nullptr;size_t used=0,sent=0;
  bool closing=false,liveProtocol=false,packedRows=false,spectrumSent=false,liveSent=false;
};
// These totals and all Client fields belong to the HTTP task. Publication
// totals below belong to frameMutex, shared only with the receiver publisher.
struct StreamTotals {
  uint64_t packets=0,spectrumBytes=0,socketBytes=0,statePackets=0,historyRows=0,liveRows=0;
  uint64_t codecInputBytes=0,codecOutputBytes=0,codecTimeUs=0,codecRows=0,codecPackedRows=0;
  uint32_t maxSpectrumGapMs=0,bufferRetries=0,retiredClients=0;
  int lastSocketError=0;
  const char *lastRetireReason="";
};
static StreamTotals streamTotals;
static uint64_t publishedRows=0,publishedBytes=0,rtcPacketsCopied=0,rtcBytesCopied=0;
constexpr size_t WIRE_PAYLOAD_CAPACITY=48+MAX_BATCH*(16+MAX_BINS);
static_assert(MAX_BATCH==WebStreamPolicy::PacketRows&&MAX_PENDING==WebStreamPolicy::MaxPending&&
              MAX_BINS==WebStreamPolicy::MaxBins,"Wire and selection limits must agree");
struct QueuedControl {Control value;uint32_t leaseGeneration;};
static uint8_t *clientTx=nullptr;
static Frame *frames=nullptr,*copy=nullptr;
static SemaphoreHandle_t frameMutex,stateMutex,netMutex;
static QueueHandle_t controls,wifiRequests;
static State state;static NetworkInfo info;static Client clients[MAX_CLIENTS];
static std::atomic<uint32_t> epoch{1},listeners{0},remoteDrops{0};
static std::atomic<uint32_t> listenSession{0};
static bool listeningAvailable=false;
constexpr size_t DECODE_ROWS=8,DECODE_JSON_BYTES=16384;
static DecodeService::Message *decodeRows=nullptr;
static char *decodeJsonBuffer=nullptr;
// Only the HTTP owner closes sockets. A generation survives an immediate
// authenticated resume, so an old connection can never regain its lease.
static std::atomic<uint32_t> leaseGeneration{1},retiredGeneration{1};
static std::atomic<uint32_t> allocFailures{0},failedSize{0},failedCaps{0};
static std::atomic<uint32_t> partialWrites{0},blockedWrites{0},txHighWater{0};
static std::atomic<uint32_t> streamDispatchMaxMs{0},streamQueuedAt{0},viewerSkippedRows{0};
static std::atomic<bool> frozen{false},scanWanted{false},workPending{false};
static std::atomic<uint32_t> socketAdmissions{0};
static uint32_t written=0,commandId=0;static httpd_handle_t server=nullptr;
static char token[33]{};static String scanJson="[]";
const char *controlToken(){return token;}
static std::atomic<uint32_t> httpHeartbeat{0};
static std::atomic<bool> heartbeatQueued{false};
static std::atomic<uint32_t> networkRequestAt{0},apInfoAt{0},wifiOutstanding{0};
static std::atomic<bool> networkSettingsDirty{false};
static HostedRecovery::Gate maintenanceOwner;
static std::atomic<uint32_t> displayMaintenanceRequest{0},displayMaintenanceAck{0};
void maintenanceDisplayReady(bool ready){if(ready)displayMaintenanceAck=displayMaintenanceRequest.load(std::memory_order_acquire);}
bool healthy(){
  const auto now=millis();static uint32_t requestedAt=0;
  if(server&&uint32_t(now-requestedAt)>=500&&!heartbeatQueued.exchange(true)){
    requestedAt=now;
    if(httpd_queue_work(server,[](void*){httpHeartbeat=millis();heartbeatQueued=false;},nullptr)!=ESP_OK)heartbeatQueued=false;
  }
  const uint32_t heartbeat=httpHeartbeat.load(std::memory_order_acquire);
  return server&&heartbeat&&uint32_t(millis()-heartbeat)<3000;
}
void requestRecoveryAP(){WifiConfig config;config.setupAP=true;config.temporary=true;configureWifi(config);}
bool networkReady(){
  const auto n=network();if(!n.enabled||n.ap)return true;
  const auto request=networkRequestAt.load(),probe=apInfoAt.load();const uint32_t now=millis();
  return n.connected&&((request&&uint32_t(now-request)<10000)||(probe&&uint32_t(now-probe)<10000));
}

template<size_t N> void textCopy(char (&to)[N],const char *from){snprintf(to,N,"%s",from?from:"");}
static void lock(SemaphoreHandle_t mutex){xSemaphoreTake(mutex,portMAX_DELAY);}
static void stopListening(uint32_t session,const char *reason){
  uint32_t owner=listenSession.load();
  // With no browser owner the same IQ tap can belong to DecodeService. A raw
  // viewer closing or a local-display takeover must not invalidate that tap.
  if(!owner||(session&&owner!=session))return;
  if(listenSession.compare_exchange_strong(owner,0))ListenDsp::invalidate(reason);
}
void stopBrowserListening(){if(listenSession.load())stopListening(0,"Local speaker selected");DecodeService::stop("Audio selected");}
bool localControl(){return VideoRemote::localControl();}
bool hasViewer(){return (listeners.load()!=0||RawRtc::active())&&!localControl();}
void takeLocalControl(){stopListening(0,"Local control");VideoRemote::takeLocalControl();RawRtc::stopForLocal();++leaseGeneration;if(controls)xQueueReset(controls);scanWanted=false;}
void resumeRemoteControl(){if(controls)xQueueReset(controls);VideoRemote::resumeLocalControl();}
bool nextControl(Control &control){
  if(!controls)return false;
  if(localControl()){xQueueReset(controls);return false;}
  QueuedControl next;
  while(xQueueReceive(controls,&next,0)==pdTRUE){
    if(localControl()){xQueueReset(controls);return false;}
    if(next.leaseGeneration==leaseGeneration.load()){control=next.value;return true;}
  }return false;
}
void publishState(const State &next){
  if(!stateMutex)return;
  if(listenSession.load()&&(!Sources::rtl(next.source)||next.span>1600000||next.paused||(!next.capturePaused&&Receiver::state!=2)))stopListening(0,"Receiver is not continuously capturing");
  lock(stateMutex);state=next;state.viewEpoch=epoch.load();xSemaphoreGive(stateMutex);frozen=next.paused||next.capturePaused;
}
uint32_t nextEpoch(){return ++epoch;}
bool streaming(){return hasViewer()&&!frozen.load();}
NetworkInfo network(){NetworkInfo value;if(!netMutex)return value;lock(netMutex);value=info;xSemaphoreGive(netMutex);value.clients=listeners.load()+(RawRtc::active()?1:0);return value;}
bool configureWifi(const WifiConfig &config){
  if(!wifiRequests||CaptureMaintenance::uploading()||maintenanceOwner.current()==HostedRecovery::Owner::Recovery)return false;
  ++wifiOutstanding;
  if(CaptureMaintenance::uploading()||maintenanceOwner.current()==HostedRecovery::Owner::Recovery){--wifiOutstanding;return false;}
  if(xQueueSend(wifiRequests,&config,0)==pdTRUE)return true;
  --wifiOutstanding;return false;
}
bool requestScan(){auto n=network();if(CaptureMaintenance::uploading()||maintenanceOwner.current()==HostedRecovery::Owner::Recovery||!n.enabled||n.hostAP||scanWanted.exchange(true))return false;
  if(CaptureMaintenance::uploading()){scanWanted=false;return false;}return true;}

void publishSpectrum(const uint8_t *intensities,int n,const RxConfig &cfg,const SpectrumRow &row){
  // All sources call this on the same receiver task, after the real FFT/duty
  // measurements. A skipped publication never acquires the ring or copies bins.
  static WebStreamPolicy::PublicationClock cadence;
  static uint32_t lastEpoch=0,lastRevision=0,lastRtc=0,lastSocket=0;
  static bool pendingFrameGap=false;
  if(!streaming()||!frames){cadence.reset();pendingFrameGap=false;return;}
  const uint32_t view=epoch.load(),rtc=RawRtc::session(),socket=socketAdmissions.load();
  if(view!=lastEpoch||row.revision!=lastRevision||rtc!=lastRtc||socket!=lastSocket){
    cadence.reset();
    // Keep a real USB gap when a second viewer joins the existing capture.
    if(view!=lastEpoch||row.revision!=lastRevision)pendingFrameGap=false;
    lastEpoch=view;lastRevision=row.revision;lastRtc=rtc;lastSocket=socket;
  }
  pendingFrameGap|=row.gap;
  if(!cadence.due(row.at))return;
  if(xSemaphoreTake(frameMutex,std::max<TickType_t>(1,pdMS_TO_TICKS(1)))!=pdTRUE){++remoteDrops;pendingFrameGap=true;cadence.reset();return;}
  auto &out=frames[(written+1)%FRAME_SLOTS];out.sequence=++written;out.at=row.at;out.revision=row.revision;out.epoch=view;
  out.center=cfg.center;out.span=cfg.span;out.rate=Sources::rate(cfg);out.interval=row.intervalUs;out.fft=n;
  int first=Sources::bin(0,cfg);
  out.bins=Sources::end(Spectrum::WIDTH-1,cfg)-first;
  out.active=row.active;out.total=row.total;out.flags=pendingFrameGap?1:0;pendingFrameGap=false;
  memcpy(out.data,intensities+first,out.bins);
  ++publishedRows;publishedBytes+=out.bins;
  xSemaphoreGive(frameMutex);
}

// TCP and RTC share the same little-endian spectrum and row headers.
static void packetHeader(uint8_t *p,const Frame &f,uint16_t version,uint16_t count,bool gap){
  using RawSpectrum::put16;using RawSpectrum::put32;
  put32(p,0x31534652);put16(p+4,version);put16(p+6,48);put32(p+8,f.epoch);put32(p+12,f.revision);
  put32(p+16,uint32_t(f.center));put32(p+20,f.span);put32(p+24,f.rate);put16(p+28,f.fft);put16(p+30,f.bins);
  put16(p+32,count);put16(p+34,gap);put32(p+36,millis());put32(p+40,remoteDrops.load());put32(p+44,uint32_t(f.center>>32));
}
static void rowHeader(uint8_t *p,const Frame &f,uint16_t flags,uint16_t stored){
  using RawSpectrum::put16;using RawSpectrum::put32;
  put32(p,f.sequence);put32(p+4,f.at);put32(p+8,f.interval);put16(p+12,flags);put16(p+14,stored);
}
static size_t copyLatestPacket(uint8_t *destination,size_t capacity,uint32_t &lastSequence){
  // DataChannel worker owns destination. It takes no pointers into the producer ring.
  if(!destination||!frameMutex||xSemaphoreTake(frameMutex,0)!=pdTRUE)return 0;
  if(!publishedRows){xSemaphoreGive(frameMutex);return 0;}
  const auto &f=frames[written%FRAME_SLOTS];const size_t length=48+16+f.bins;
  if(f.sequence!=written||f.sequence==lastSequence||!f.bins||f.bins>MAX_BINS||length>capacity){xSemaphoreGive(frameMutex);return 0;}
  packetHeader(destination,f,3,1,false);
  rowHeader(destination+48,f,(f.flags&WebStreamPolicy::Gap)|WebStreamPolicy::Live|WebStreamPolicy::History,0);
  memcpy(destination+64,f.data,f.bins);
  lastSequence=f.sequence;++rtcPacketsCopied;rtcBytesCopied+=length;
  xSemaphoreGive(frameMutex);return length;
}

static bool listenPacketCurrent(uint32_t sid,uint32_t generation){
  if(!sid||sid!=listenSession.load()||sid!=RawRtc::session()||!RawRtc::connected()||localControl()||frozen.load()||Receiver::state!=2)return false;
  return ListenDsp::generationCurrent(generation)&&sid==listenSession.load()&&sid==RawRtc::session();
}
static size_t copyListenPacket(uint8_t *destination,size_t capacity,uint32_t &cursor){
  const uint32_t sid=listenSession.load();
  if(!sid||sid!=RawRtc::session()||!RawRtc::connected()||localControl()||frozen.load()||Receiver::state!=2)return 0;
  const size_t length=ListenDsp::copyFrame(destination,capacity,cursor);
  if(!length||sid!=listenSession.load())return 0;
  uint32_t generation=0;
  if(length>=ListenPolicy::Header)memcpy(&generation,destination+8,sizeof(generation));
  return listenPacketCurrent(sid,generation)?length:0;
}

static constexpr char contentSecurityPolicy[]="default-src 'self'; script-src 'self'; style-src 'self'; font-src 'self'; connect-src 'self'; img-src 'self' data:; media-src 'self' blob:; frame-ancestors 'none'; form-action 'self'";
static void headers(httpd_req_t *req,const char *cacheControl="no-store"){
  httpd_resp_set_hdr(req,"Cache-Control",cacheControl);httpd_resp_set_hdr(req,"X-Content-Type-Options","nosniff");
  httpd_resp_set_hdr(req,"X-Frame-Options","DENY");
  httpd_resp_set_hdr(req,"Content-Security-Policy",contentSecurityPolicy);
}
static esp_err_t jsonUnavailable(httpd_req_t *req){
  // This path must work when JSON allocation itself has failed.
  headers(req);httpd_resp_set_status(req,"503 Service Unavailable");httpd_resp_set_type(req,"application/json");
  return httpd_resp_send(req,"{\"message\":\"Device status temporarily unavailable. Retry shortly.\"}",HTTPD_RESP_USE_STRLEN);
}
static esp_err_t result(httpd_req_t *req,const char *status,const char *message){
  cJSON *body=cJSON_CreateObject();
  if(!body)return jsonUnavailable(req);
  if(!cJSON_AddStringToObject(body,"message",message)){cJSON_Delete(body);return jsonUnavailable(req);}
  char *json=cJSON_PrintUnformatted(body);cJSON_Delete(body);
  if(!json)return jsonUnavailable(req);
  headers(req);httpd_resp_set_status(req,status);httpd_resp_set_type(req,"application/json");
  const auto error=httpd_resp_send(req,json,HTTPD_RESP_USE_STRLEN);free(json);return error;
}
static esp_err_t localHeld(httpd_req_t *req){headers(req);httpd_resp_set_status(req,"423 Locked");httpd_resp_set_type(req,"application/json");return httpd_resp_send(req,"{\"localTakeover\":true,\"message\":\"Local control. Press RECONNECT to request remote viewing.\"}",HTTPD_RESP_USE_STRLEN);}
static bool sameOrigin(httpd_req_t *req,bool mutation){
  char host[96]{},origin[112]{},provided[40]{};httpd_req_get_hdr_value_str(req,"Host",host,sizeof(host));
  auto net=network();String value(host);bool valid=value==net.ip||value==String(net.ip)+":80"||value==net.apIp||value==String(net.apIp)+":80"||value=="rf-scope.local"||value=="rf-scope.local:80";
  if(!valid)return false;
  if(httpd_req_get_hdr_value_len(req,"Origin")){if(httpd_req_get_hdr_value_str(req,"Origin",origin,sizeof(origin))!=ESP_OK||String(origin)!="http://"+value)return false;}
  if(mutation){if(httpd_req_get_hdr_value_str(req,"X-RF-Token",provided,sizeof(provided))!=ESP_OK||strcmp(provided,token))return false;}
  networkRequestAt.store(millis(),std::memory_order_release);return true;
}
static cJSON *bodyJson(httpd_req_t *req){
  if(req->content_len<2||req->content_len>1024)return nullptr;char bytes[1025];size_t got=0;
  while(got<req->content_len){int n=httpd_req_recv(req,bytes+got,req->content_len-got);if(n<=0)return nullptr;got+=n;}bytes[got]=0;
  const char *end=nullptr;auto root=cJSON_ParseWithLengthOpts(bytes,got+1,&end,true);if(!cJSON_IsObject(root)){cJSON_Delete(root);return nullptr;}return root;
}
static cJSON *localSpeakerJson(){
  const auto a=LocalListen::status();auto root=cJSON_CreateObject();if(!root)return nullptr;
  auto number=[&](const char *key,double value){cJSON_AddNumberToObject(root,key,value);};
  auto boolean=[&](const char *key,bool value){cJSON_AddBoolToObject(root,key,value);};
  boolean("available",a.available);boolean("enabled",a.enabled);boolean("ready",a.ready);boolean("browser",a.browser);
  boolean("maintenancePaused",a.maintenancePaused);boolean("buffering",a.buffering);
  number("mode",int(a.mode));number("volume",a.volume);number("squelch",a.squelch);number("frequencyHz",double(a.frequencyHz));
  number("generation",a.generation);number("receiverRevision",a.receiverRevision);number("queuedMs",a.queuedMs);number("inputQueued",a.inputQueued);
  number("inputDrops",a.inputDrops);number("outputDrops",a.outputDrops);number("underruns",a.underruns);number("rebuffers",a.rebuffers);
  number("signalDb",a.signalDb);number("processUs",a.processUs);number("maxProcessUs",a.maxProcessUs);number("samples",a.samples);number("blocks",a.blocks);
  number("dspResets",a.dspResets);number("gapResets",a.gapResets);number("resetUs",a.resetUs);number("maxResetUs",a.maxResetUs);
  number("audioRmsDb",a.audioRmsDb);number("audioPeakDb",a.audioPeakDb);boolean("audioLevelValid",a.audioLevelValid);
  number("audioLevelAt",a.audioLevelAt);number("audioLevelAgeMs",a.audioLevelAgeMs);number("audioLevelSamples",a.audioLevelSamples);number("audioLevelWindowMs",a.audioLevelWindowMs);
  cJSON_AddStringToObject(root,"reason",a.reason);return root;
}
static esp_err_t localSpeakerResponse(httpd_req_t *req){
  auto root=localSpeakerJson();char *json=root?cJSON_PrintUnformatted(root):nullptr;cJSON_Delete(root);
  if(!json)return jsonUnavailable(req);headers(req);httpd_resp_set_type(req,"application/json");
  auto error=httpd_resp_send(req,json,HTTPD_RESP_USE_STRLEN);free(json);return error;
}
static esp_err_t getLocalListen(httpd_req_t *req){
  if(!sameOrigin(req,false))return result(req,"403 Forbidden","Use the device's local address.");
  return localSpeakerResponse(req);
}
static esp_err_t postLocalListen(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Reload this device page to authorize the speaker.");
  auto root=bodyJson(req);if(!root)return result(req,"400 Bad Request","Invalid speaker settings.");
  auto integer=[](const cJSON *v,double low,double high){return cJSON_IsNumber(v)&&std::isfinite(v->valuedouble)&&floor(v->valuedouble)==v->valuedouble&&v->valuedouble>=low&&v->valuedouble<=high;};
  const auto enabled=cJSON_GetObjectItemCaseSensitive(root,"enabled"),generation=cJSON_GetObjectItemCaseSensitive(root,"generation"),revision=cJSON_GetObjectItemCaseSensitive(root,"receiverRevision");
  bool valid=cJSON_IsBool(enabled)&&integer(generation,0,UINT32_MAX)&&integer(revision,0,UINT32_MAX);
  auto settings=LocalListen::settings();settings.enabled=cJSON_IsTrue(enabled);settings.browser=true;settings.volume=1;
  for(auto v=root->child;v;v=v->next){
    if(!strcmp(v->string,"enabled")||!strcmp(v->string,"generation")||!strcmp(v->string,"receiverRevision"))continue;
    if(!strcmp(v->string,"frequencyHz")){if(!integer(v,0,1765000000))valid=false;else settings.frequencyHz=uint64_t(v->valuedouble);}
    else if(!strcmp(v->string,"volume")){if(!integer(v,0,100))valid=false;else settings.volume=int(v->valuedouble);}
    else if(!strcmp(v->string,"squelch")){if(!integer(v,-100,0))valid=false;else settings.squelch=int(v->valuedouble);}
    else if(!strcmp(v->string,"mode")){if(!cJSON_IsString(v))valid=false;else if(!strcmp(v->valuestring,"am"))settings.mode=LocalListen::AM;else if(!strcmp(v->valuestring,"nfm"))settings.mode=LocalListen::FM;else if(!strcmp(v->valuestring,"wfm"))settings.mode=LocalListen::WFM;else if(!strcmp(v->valuestring,"usb"))settings.mode=LocalListen::USB;else if(!strcmp(v->valuestring,"lsb"))settings.mode=LocalListen::LSB;else valid=false;}
    else valid=false;
  }
  uint32_t expectedGeneration=valid?uint32_t(generation->valuedouble):0,expectedRevision=valid?uint32_t(revision->valuedouble):0;cJSON_Delete(root);
  if(!valid)return result(req,"400 Bad Request","Use valid speaker settings and current generations.");
  if(localControl())return localHeld(req);
  if(settings.enabled&&CaptureMaintenance::active())return result(req,"409 Conflict","Close settings before starting audio.");
  const auto reason=LocalListen::configureFromBrowser(settings,expectedGeneration,expectedRevision);
  return reason?result(req,"409 Conflict",reason):localSpeakerResponse(req);
}
static esp_err_t settingsMenu(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Reload this device page to authorize settings.");
  auto root=bodyJson(req);auto open=cJSON_GetObjectItemCaseSensitive(root,"open"),session=cJSON_GetObjectItemCaseSensitive(root,"session");
  bool valid=cJSON_IsBool(open)&&cJSON_IsNumber(session)&&std::isfinite(session->valuedouble)&&floor(session->valuedouble)==session->valuedouble&&session->valuedouble>=0&&session->valuedouble<=UINT32_MAX;
  if(root)for(auto v=root->child;v;v=v->next)if(strcmp(v->string,"open")&&strcmp(v->string,"session"))valid=false;
  const bool acquire=cJSON_IsTrue(open);uint32_t id=valid?uint32_t(session->valuedouble):0;cJSON_Delete(root);
  if(!valid)return result(req,"400 Bad Request","Use open and the menu session.");
  const auto lease=CaptureMaintenance::menuLease(id,acquire,millis());
  if(!lease&&acquire)return result(req,id?"409 Conflict":"503 Service Unavailable",id?"Settings session expired.":"Too many settings menus are open.");
  char body[128];snprintf(body,sizeof(body),"{\"session\":%lu,\"capturePaused\":%s,\"pauseApplied\":%s}",(unsigned long)lease,CaptureMaintenance::active()?"true":"false",Receiver::capturePauseApplied()?"true":"false");
  headers(req);httpd_resp_set_type(req,"application/json");return httpd_resp_send(req,body,HTTPD_RESP_USE_STRLEN);
}
static cJSON *listenJson(const State &s){
  const auto value=ListenDsp::snapshot();const auto limits=ListenPolicy::bounds(s.center,s.span,s.rate,Sources::low(s.source),Sources::high(s.source));
  auto root=cJSON_CreateObject();if(!root)return nullptr;
  #define LNUMBER(name,field) cJSON_AddNumberToObject(root,name,double(field))
  cJSON_AddBoolToObject(root,"available",listeningAvailable);
  cJSON_AddBoolToObject(root,"enabled",value.enabled);cJSON_AddBoolToObject(root,"ready",value.ready);
  cJSON_AddBoolToObject(root,"canListen",listeningAvailable&&Sources::rtl(s.source)&&s.span<=500000&&s.rate<=1024000&&!s.paused&&Receiver::state==2&&RawRtc::connected()&&!localControl());
  LNUMBER("frequencyHz",value.frequencyHz);LNUMBER("generation",value.generation);LNUMBER("rate",ListenPolicy::Rate);
  LNUMBER("session",listenSession.load());LNUMBER("uptime",millis());
  LNUMBER("minFrequency",limits.valid?limits.low:0);LNUMBER("maxFrequency",limits.valid?limits.high:0);
  LNUMBER("packets",value.packets);LNUMBER("samples",value.samples);LNUMBER("inputDrops",value.inputDrops);LNUMBER("outputDrops",value.outputDrops);
  LNUMBER("gaps",value.gaps);LNUMBER("lastInputAt",value.lastInputAt);LNUMBER("lastOutputAt",value.lastOutputAt);
  LNUMBER("queuedFrames",value.queuedFrames);LNUMBER("inputQueued",value.inputQueued);LNUMBER("maxProcessUs",value.maxProcessUs);LNUMBER("processUs",value.processUs);
  cJSON_AddStringToObject(root,"reason",value.reason);
  #undef LNUMBER
  return root;
}
static esp_err_t listenResponse(httpd_req_t *req){
  State current;lock(stateMutex);current=state;xSemaphoreGive(stateMutex);
  auto root=listenJson(current);char *json=root?cJSON_PrintUnformatted(root):nullptr;cJSON_Delete(root);
  if(!json)return result(req,"503 Service Unavailable","Listening status is unavailable.");
  headers(req);httpd_resp_set_type(req,"application/json");const auto error=httpd_resp_send(req,json,HTTPD_RESP_USE_STRLEN);free(json);return error;
}
static esp_err_t getListen(httpd_req_t *req){
  if(!sameOrigin(req,false))return result(req,"403 Forbidden","Use the device's local address.");
  return listenResponse(req);
}
static esp_err_t postListen(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Reload this device page to authorize listening.");
  auto root=bodyJson(req);const auto enabled=cJSON_GetObjectItemCaseSensitive(root,"enabled"),sid=cJSON_GetObjectItemCaseSensitive(root,"session");
  bool valid=cJSON_IsBool(enabled)&&cJSON_IsNumber(sid)&&std::isfinite(sid->valuedouble)&&floor(sid->valuedouble)==sid->valuedouble&&sid->valuedouble>0&&sid->valuedouble<=UINT32_MAX;
  if(root)for(auto item=root->child;item;item=item->next)if(strcmp(item->string,"enabled")&&strcmp(item->string,"session")&&strcmp(item->string,"frequencyHz")&&strcmp(item->string,"generation"))valid=false;
  if(!valid){cJSON_Delete(root);return result(req,"400 Bad Request","Use enabled, the current realtime session, and frequencyHz.");}
  const uint32_t session=uint32_t(sid->valuedouble);const bool start=cJSON_IsTrue(enabled);
  const auto frequency=cJSON_GetObjectItemCaseSensitive(root,"frequencyHz");double hz=cJSON_IsNumber(frequency)?frequency->valuedouble:0;
  const auto expected=cJSON_GetObjectItemCaseSensitive(root,"generation");
  const bool hasGeneration=cJSON_IsNumber(expected)&&std::isfinite(expected->valuedouble)&&floor(expected->valuedouble)==expected->valuedouble&&expected->valuedouble>=0&&expected->valuedouble<=UINT32_MAX;
  const uint32_t generation=hasGeneration?uint32_t(expected->valuedouble):0;
  if(expected&&!hasGeneration){cJSON_Delete(root);return result(req,"400 Bad Request","Invalid listening generation.");}
  cJSON_Delete(root);
  if(session!=RawRtc::session())return result(req,"409 Conflict","The realtime session has changed.");
  if(!start){
    if(listenSession.load()==session){
      if(!hasGeneration)return result(req,"400 Bad Request","Stopping an active channel requires its generation.");
      if(generation==ListenDsp::snapshot().generation)stopListening(session,"Stopped");
    }
    return listenResponse(req);
  }
  struct Admission {const char *status=nullptr,*message=nullptr;bool local=false;};
  const auto admission=[&]() -> Admission {
    DecodeService::InputGuard inputGuard;
    if(localControl())return {nullptr,nullptr,true};
    if(!listeningAvailable)return {"503 Service Unavailable","Optional listening buffers are unavailable; the waterfall is still running."};
    if(!RawRtc::connected())return {"409 Conflict","Listening requires the connected realtime data link."};
    State current;lock(stateMutex);current=state;xSemaphoreGive(stateMutex);
    if(!Sources::rtl(current.source)||current.span>1600000||current.paused||Receiver::state!=2||Receiver::configApplied!=current.receiverRevision)
      return {"409 Conflict","Select a live, continuous Nooelec window before listening."};
    if(current.span>500000||Receiver::actualRate.load()>1024000)
      return {"409 Conflict","Listening needs 500 kHz or narrower; select the 100 kHz listening view."};
    const auto limits=ListenPolicy::bounds(current.center,current.span,Receiver::actualRate.load(),Sources::low(current.source),Sources::high(current.source));
    if(!std::isfinite(hz)||floor(hz)!=hz||!limits.valid||hz<double(limits.low)||hz>double(limits.high))
      return {"400 Bad Request","Select a channel inside the continuous captured window."};
    LocalListen::stopForBrowser();
    DecodeService::stop("Browser audio selected");
    listenSession=session;
    if(!ListenDsp::configure(true,uint64_t(hz),0,current.receiverRevision,current.source)){
      stopListening(session,"Listening configuration failed");return {"503 Service Unavailable","Listening could not start."};
    }
    if(localControl()||!RawRtc::connected()||session!=RawRtc::session()||Receiver::configApplied!=current.receiverRevision){
      stopListening(session,"Receiver or session changed");return {"409 Conflict","The receiver or realtime session changed; select the channel again."};
    }
    return {};
  }();
  // A slow HTTP socket must never retain the shared audio/decoder handoff lock.
  if(admission.local)return localHeld(req);
  if(admission.status)return result(req,admission.status,admission.message);
  return listenResponse(req);
}
static cJSON *decodeStatusJson(){
  const auto s=DecodeService::snapshot();auto root=cJSON_CreateObject();if(!root)return nullptr;bool valid=true;
  #define DNUMBER(name,value) if(!cJSON_AddNumberToObject(root,name,double(value)))valid=false
  #define DBOOL(name,value) if(!cJSON_AddBoolToObject(root,name,value))valid=false
  #define DTEXT(name,value) if(!cJSON_AddStringToObject(root,name,value))valid=false
  DBOOL("available",s.available);DBOOL("narrowAvailable",s.narrowAvailable);DBOOL("adsbAvailable",s.adsbAvailable);DBOOL("loraAvailable",s.loraAvailable);DBOOL("flexAvailable",s.flexAvailable);DBOOL("dataAvailable",s.dataAvailable);
  DBOOL("enabled",s.enabled);DBOOL("ready",s.ready);DNUMBER("generation",s.generation);DNUMBER("receiverRevision",s.receiverRevision);
  DTEXT("mode",DecodeService::modeName(s.settings.mode));DNUMBER("frequencyHz",s.settings.frequencyHz);DNUMBER("bandwidth",s.settings.bandwidth);
  DNUMBER("baud",s.settings.baud);DTEXT("polarity",DecodeService::polarityName(s.settings.polarity));DNUMBER("sf",s.settings.sf);DTEXT("reason",s.reason);
  DNUMBER("samples",s.samples);DNUMBER("inputPackets",s.inputPackets);DNUMBER("inputGaps",s.inputGaps);DNUMBER("inputDrops",s.inputDrops);DNUMBER("outputDrops",s.outputDrops);DNUMBER("decoded",s.decoded);
  DNUMBER("latestSequence",s.latestSequence);DNUMBER("oldestSequence",s.oldestSequence);DNUMBER("retainedMessages",s.retainedMessages);DNUMBER("evictedMessages",s.evictedMessages);
  DNUMBER("stackFreeBytes",s.stackFreeBytes);DNUMBER("processUs",s.processUs);DNUMBER("maxProcessUs",s.maxProcessUs);DNUMBER("lastInputAt",s.lastInputAt);DNUMBER("lastResultAt",s.lastResultAt);
  DBOOL("synchronized",s.synchronized);DNUMBER("detectedBaud",s.detectedBaud);DNUMBER("syncs",s.syncs);DNUMBER("codewords",s.codewords);DNUMBER("bchErrors",s.bchErrors);DNUMBER("completedBatches",s.completedBatches);DNUMBER("preambleHits",s.preambleHits);DNUMBER("nearSyncMinBits",s.nearSyncMinBits);DNUMBER("signalDb",s.signalDb);DNUMBER("frequencyOffsetHz",s.frequencyOffsetHz);
  DNUMBER("flexLevels",s.flexLevels);DNUMBER("flexFrames",s.flexFrames);DNUMBER("flexFiwErrors",s.flexFiwErrors);DNUMBER("flexParityErrors",s.flexParityErrors);DNUMBER("flexVectorErrors",s.flexVectorErrors);DNUMBER("flexUnsupported",s.flexUnsupported);
  DNUMBER("dataAudioSamples",s.dataAudioSamples);DNUMBER("dataErasures",s.dataErasures);
  DBOOL("selfTestRunning",s.selfTestRunning);DNUMBER("selfTestPassed",s.selfTestPassed);DNUMBER("selfTestFailed",s.selfTestFailed);DNUMBER("uptime",millis());
  #undef DNUMBER
  #undef DBOOL
  #undef DTEXT
  if(!valid){cJSON_Delete(root);return nullptr;}return root;
}
static const char *decodeProtocol(DecodeService::Mode mode){
  switch(mode){case DecodeService::Mode::Pocsag:return "POCSAG";case DecodeService::Mode::Fsk:return "FSK";case DecodeService::Mode::Gfsk:return "GFSK";case DecodeService::Mode::Adsb:return "ADS-B";case DecodeService::Mode::LoRa:return "LORA";case DecodeService::Mode::Flex:return "FLEX";case DecodeService::Mode::Aprs:return "APRS";case DecodeService::Mode::Same:return "SAME";case DecodeService::Mode::Dtmf:return "DTMF";}return "UNKNOWN";
}
static cJSON *decodeMessageJson(const DecodeService::Message &message){
  auto root=cJSON_CreateObject();if(!root)return nullptr;bool valid=true;
  #define MNUMBER(name,value) if(!cJSON_AddNumberToObject(root,name,double(value)))valid=false
  #define MBOOL(name,value) if(!cJSON_AddBoolToObject(root,name,value))valid=false
  #define MTEXT(name,value) if(!cJSON_AddStringToObject(root,name,value))valid=false
  MNUMBER("sequence",message.sequence);MNUMBER("at",message.at);MNUMBER("generation",message.generation);MNUMBER("frequencyHz",message.frequencyHz);
  if(message.unixMs){MNUMBER("unixMs",message.unixMs);}
  MTEXT("mode",DecodeService::modeName(message.mode));MTEXT("protocol",decodeProtocol(message.mode));MTEXT("text",message.text);MTEXT("hex",message.hex);MTEXT("crc",message.integrity);
  MBOOL("verified",message.verified);MBOOL("truncated",message.truncated);MNUMBER("correctedBits",message.correctedBits);MNUMBER("payloadLength",message.payloadLength);MNUMBER("bandwidth",message.bandwidth);
  if(message.baud){MNUMBER("baud",message.baud);}if(message.address>=0){MNUMBER("address",message.address);}if(message.function>=0){MNUMBER("function",message.function);}
  if(message.sf){MNUMBER("sf",message.sf);}if(message.cr){MNUMBER("cr",message.cr);}
  if(message.hasSnr&&std::isfinite(message.snrDb)&&std::isfinite(message.cfoHz)){MNUMBER("snrDb",message.snrDb);MNUMBER("cfoHz",message.cfoHz);}
  if(message.mode==DecodeService::Mode::Flex){
    if(message.addressText[0]){MTEXT("addressText",message.addressText);}MNUMBER("symbolRate",message.symbolRate);MNUMBER("levels",message.levels);
    MNUMBER("phase",message.phase);MNUMBER("cycle",message.cycle);MNUMBER("frame",message.frame);MNUMBER("messageType",message.messageType);
    MNUMBER("fiw",message.fiw);MNUMBER("biw",message.biw);MNUMBER("vector",message.vector);MNUMBER("codewords",message.codewords);
    MBOOL("supported",message.supported);MBOOL("fragmented",message.fragmented);MBOOL("longAddress",message.longAddress);
  }
  #undef MNUMBER
  #undef MBOOL
  #undef MTEXT
  if(!valid){cJSON_Delete(root);return nullptr;}return root;
}
static esp_err_t decodeStatusResponse(httpd_req_t *req){
  auto root=cJSON_CreateObject(),status=decodeStatusJson();
  if(!root||!status){cJSON_Delete(root);cJSON_Delete(status);return jsonUnavailable(req);}
  if(!cJSON_AddItemToObject(root,"status",status)){cJSON_Delete(status);cJSON_Delete(root);return jsonUnavailable(req);}
  char *json=cJSON_PrintUnformatted(root);cJSON_Delete(root);if(!json)return jsonUnavailable(req);
  headers(req);httpd_resp_set_type(req,"application/json");const auto error=httpd_resp_send(req,json,HTTPD_RESP_USE_STRLEN);free(json);return error;
}
static bool decodeAfter(httpd_req_t *req,uint32_t &after){
  after=0;const size_t length=httpd_req_get_url_query_len(req);if(!length)return true;
  char query[32]{};if(length>=sizeof(query)||httpd_req_get_url_query_str(req,query,sizeof(query))!=ESP_OK||strncmp(query,"after=",6)||!query[6])return false;
  uint64_t value=0;for(const char *p=query+6;*p;++p){if(*p<'0'||*p>'9')return false;value=value*10+unsigned(*p-'0');if(value>UINT32_MAX)return false;}after=uint32_t(value);return true;
}
static esp_err_t getDecode(httpd_req_t *req){
  if(!sameOrigin(req,false))return result(req,"403 Forbidden","Use the device's local address.");
  uint32_t after=0;if(!decodeAfter(req,after))return result(req,"400 Bad Request","Use after as an unsigned sequence number.");
  if(!decodeRows||!decodeJsonBuffer)return jsonUnavailable(req);
  bool missed=false,more=false;size_t count=DecodeService::copyMessages(after,decodeRows,DECODE_ROWS,missed,more);
  auto root=cJSON_CreateObject(),status=decodeStatusJson(),rows=cJSON_CreateArray();
  if(!root||!status||!rows){cJSON_Delete(root);cJSON_Delete(status);cJSON_Delete(rows);return jsonUnavailable(req);}
  if(!cJSON_AddItemToObject(root,"status",status)){cJSON_Delete(status);cJSON_Delete(rows);cJSON_Delete(root);return jsonUnavailable(req);}
  if(!cJSON_AddItemToObject(root,"results",rows)){cJSON_Delete(rows);cJSON_Delete(root);return jsonUnavailable(req);}
  auto next=cJSON_AddNumberToObject(root,"next",count?decodeRows[count-1].sequence:after),pending=cJSON_AddBoolToObject(root,"more",more);
  bool valid=next&&pending&&cJSON_AddBoolToObject(root,"missed",missed);
  for(size_t n=0;n<count&&valid;++n){auto row=decodeMessageJson(decodeRows[n]);if(!row||!cJSON_AddItemToArray(rows,row)){cJSON_Delete(row);valid=false;}}
  if(!valid){cJSON_Delete(root);return jsonUnavailable(req);}
  // HTTP owns this fixed PSRAM scratch. Never put eight1.4KiB messages on its
  // stack. Escaped text can expand: shorten a batch without skipping a result.
  while(!cJSON_PrintPreallocated(root,decodeJsonBuffer,DECODE_JSON_BYTES,false)){
    if(!count){cJSON_Delete(root);return jsonUnavailable(req);}
    cJSON_DeleteItemFromArray(rows,int(--count));cJSON_SetBoolValue(pending,true);cJSON_SetNumberValue(next,count?decodeRows[count-1].sequence:after);
  }
  headers(req);httpd_resp_set_type(req,"application/json");const auto error=httpd_resp_send(req,decodeJsonBuffer,HTTPD_RESP_USE_STRLEN);cJSON_Delete(root);return error;
}
static esp_err_t rawIqStatusResponse(httpd_req_t *req){
  const auto s=RawIqCapture::status(millis());auto root=cJSON_CreateObject();if(!root)return jsonUnavailable(req);bool valid=true;
  #define INUM(name,value) if(!cJSON_AddNumberToObject(root,name,double(value)))valid=false
  #define ITEXT(name,value) if(!cJSON_AddStringToObject(root,name,value))valid=false
  #define IBOOL(name,value) if(!cJSON_AddBoolToObject(root,name,value))valid=false
  ITEXT("phase",RawIqCapture::phaseName(s.phase));ITEXT("reason",s.reason);ITEXT("format","CU8");ITEXT("sampleOrder","IQ");ITEXT("sampleCounterOrigin","receiver-applied-revision");
  IBOOL("ready",s.phase==RawIqCapture::Phase::Complete);IBOOL("active",s.phase==RawIqCapture::Phase::Armed||s.phase==RawIqCapture::Phase::Recording);IBOOL("timestampsApproximate",true);
  INUM("generation",s.generation);INUM("receiverRevision",s.receiverRevision);INUM("source",s.source);INUM("sampleRate",s.rate);INUM("nominalCenterHz",s.nominalCenterHz);INUM("rfCenterHz",s.rfCenterHz);INUM("hardwareCenterHz",s.hardwareCenterHz);
  INUM("displayedBandwidth",s.span);INUM("fft",s.fft);INUM("gain",s.gain);INUM("ifGain",s.ifGain);INUM("rtlAgc",s.rtlAgc);
  INUM("durationMs",s.request.durationMs);INUM("requestedPretriggerMs",s.request.pretriggerMs);INUM("timeoutMs",s.request.timeoutMs);IBOOL("immediate",s.request.immediate);
  if(s.request.immediate){if(!cJSON_AddNullToObject(root,"triggerDb"))valid=false;}else {INUM("triggerDb",s.request.triggerDb);}
  INUM("triggerDcExclusionBins",2);ITEXT("triggerWindow","displayed passband; existing per-block FFT; DC +/-2 bins excluded");
  INUM("targetSamples",s.targetSamples);INUM("capturedSamples",s.capturedSamples);INUM("bytes",uint64_t(s.capturedSamples)*2);INUM("pretriggerSamples",s.pretriggerSamples);INUM("firstSample",s.firstSample);INUM("triggerSample",s.triggerSample);INUM("usbDropped",s.usbDropped);INUM("triggerPeakDb",s.triggerPeakDb);
  INUM("armedAtMs",s.armedAtMs);INUM("firstSampleAtMs",s.firstSampleAtMs);INUM("triggerAtMs",s.triggerAtMs);INUM("completedAtMs",s.completedAtMs);
  #undef INUM
  #undef ITEXT
  #undef IBOOL
  char *json=valid?cJSON_PrintUnformatted(root):nullptr;cJSON_Delete(root);if(!json)return jsonUnavailable(req);
  headers(req);httpd_resp_set_type(req,"application/json");const auto error=httpd_resp_send(req,json,HTTPD_RESP_USE_STRLEN);free(json);return error;
}
static esp_err_t getRawIqStatus(httpd_req_t *req){if(!sameOrigin(req,false))return result(req,"403 Forbidden","Use the device's local address.");return rawIqStatusResponse(req);}
static esp_err_t postRawIqCapture(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Use the current device authorization token.");
  if(CaptureMaintenance::uploading())return result(req,"409 Conflict","Finish the firmware update before changing capture state.");
  auto root=bodyJson(req);if(!root)return result(req,"400 Bad Request","Use a capture action object.");
  const char *names[]={"action","durationMs","pretriggerMs","triggerDb","timeoutMs"};unsigned seen=0;bool valid=true;
  for(auto item=root->child;item;item=item->next){unsigned bit=0;for(unsigned n=0;n<5;++n)if(item->string&&!strcmp(item->string,names[n])){bit=1u<<n;break;}if(!bit||(seen&bit))valid=false;seen|=bit;}
  const auto action=cJSON_GetObjectItemCaseSensitive(root,"action");valid=valid&&cJSON_IsString(action)&&action->valuestring;
  const bool start=valid&&!strcmp(action->valuestring,"start"),cancel=valid&&!strcmp(action->valuestring,"cancel"),clear=valid&&!strcmp(action->valuestring,"clear");
  RawIqCapture::Request request;
  auto integer=[](const cJSON *v,uint32_t low,uint32_t high){return cJSON_IsNumber(v)&&std::isfinite(v->valuedouble)&&floor(v->valuedouble)==v->valuedouble&&v->valuedouble>=low&&v->valuedouble<=high;};
  if(start){
    const auto duration=cJSON_GetObjectItemCaseSensitive(root,"durationMs"),pre=cJSON_GetObjectItemCaseSensitive(root,"pretriggerMs"),trigger=cJSON_GetObjectItemCaseSensitive(root,"triggerDb"),timeout=cJSON_GetObjectItemCaseSensitive(root,"timeoutMs");
    valid=valid&&seen==31&&integer(duration,10,500)&&integer(pre,0,64)&&integer(timeout,1000,120000)&&(cJSON_IsNull(trigger)||(cJSON_IsNumber(trigger)&&std::isfinite(trigger->valuedouble)&&trigger->valuedouble>=-120&&trigger->valuedouble<=0));
    if(valid){request.durationMs=uint32_t(duration->valuedouble);request.pretriggerMs=uint32_t(pre->valuedouble);request.timeoutMs=uint32_t(timeout->valuedouble);request.immediate=cJSON_IsNull(trigger);if(!request.immediate)request.triggerDb=float(trigger->valuedouble);valid=request.pretriggerMs<request.durationMs;}
  }else valid=valid&&(cancel||clear)&&seen==1;
  cJSON_Delete(root);if(!valid)return result(req,"400 Bad Request","Use start with durationMs(10..500), pretriggerMs(0..64,<duration), triggerDb(-120..0 or null), timeoutMs(1000..120000); cancel/clear take action only.");
  if(cancel){RawIqCapture::cancel();return rawIqStatusResponse(req);}
  if(clear){if(!RawIqCapture::clear())return result(req,"409 Conflict","Cancel recording and finish the download before clearing.");return rawIqStatusResponse(req);}
  if(localControl())return localHeld(req);
  if(CaptureMaintenance::active()||Receiver::capturePaused()||Receiver::state!=2)return result(req,"409 Conflict","Close network settings and choose live continuous Nooelec reception.");
  State current;lock(stateMutex);current=state;xSemaphoreGive(stateMutex);
  if(!Sources::rtl(current.source)||current.paused||current.capturePaused||current.receiverRevision!=Receiver::configApplied.load()||current.rate!=Receiver::actualRate.load())return result(req,"409 Conflict","Wait for continuous Nooelec settings to finish applying.");
  RxConfig cfg;cfg.source=current.source;cfg.center=current.center;cfg.span=current.span;cfg.gain=current.gain;cfg.ifGain=current.ifGain;cfg.rtlAgc=current.rtlAgc;cfg.fftSize=current.fft;cfg.revision=current.receiverRevision;
  if(const char *error=RawIqCapture::arm(request,cfg,current.rate,millis()))return result(req,"409 Conflict",error);
  if(CaptureMaintenance::active()||Receiver::capturePaused()||Receiver::state!=2||Receiver::configApplied.load()!=current.receiverRevision)RawIqCapture::abort("Receiver changed while arming");
  return rawIqStatusResponse(req);
}
static esp_err_t getRawIqCapture(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Use the current device authorization token.");
  if(CaptureMaintenance::uploading())return result(req,"409 Conflict","Finish the firmware update before downloading.");
  RawIqCapture::View view;if(!RawIqCapture::acquire(view))return result(req,"409 Conflict","No complete, gap-free raw I/Q capture is available.");
  struct Release {RawIqCapture::View &view;~Release(){RawIqCapture::release(view);}} release{view};
  headers(req);httpd_resp_set_type(req,"application/octet-stream");httpd_resp_set_hdr(req,"Content-Disposition","attachment; filename=rf-scope-raw.cu8");
  char rate[24],center[32],samples[24],generation[24];snprintf(rate,sizeof(rate),"%lu",(unsigned long)view.status.rate);snprintf(center,sizeof(center),"%llu",(unsigned long long)view.status.rfCenterHz);snprintf(samples,sizeof(samples),"%lu",(unsigned long)view.status.capturedSamples);snprintf(generation,sizeof(generation),"%lu",(unsigned long)view.status.generation);
  httpd_resp_set_hdr(req,"X-IQ-Sample-Rate",rate);httpd_resp_set_hdr(req,"X-IQ-Center-Hz",center);httpd_resp_set_hdr(req,"X-IQ-Samples",samples);httpd_resp_set_hdr(req,"X-IQ-Generation",generation);
  esp_err_t error=ESP_OK;
  auto send=[&](const uint8_t *data,size_t bytes){for(size_t at=0;error==ESP_OK&&at<bytes;){const size_t n=std::min<size_t>(4096,bytes-at);error=httpd_resp_send_chunk(req,reinterpret_cast<const char*>(data+at),n);at+=n;}};
  send(view.first,view.firstBytes);send(view.second,view.secondBytes);return error==ESP_OK?httpd_resp_send_chunk(req,nullptr,0):error;
}
static esp_err_t getDecodeCapture(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Use the current device authorization token.");
  DecodeCapture::View view;
  if(!DecodeCapture::acquire(view))return result(req,"409 Conflict","No completed diagnostic capture is available.");
  struct Release {DecodeCapture::View &view;~Release(){DecodeCapture::release(view);}} release{view};
  uint8_t header[DecodeCapture::HeaderBytes];DecodeCapture::encodeHeader(view.status,header);
  headers(req);httpd_resp_set_type(req,"application/octet-stream");httpd_resp_set_hdr(req,"Content-Disposition","attachment; filename=rf-scope-selected-iq.rfc");
  esp_err_t error=httpd_resp_send_chunk(req,reinterpret_cast<const char*>(header),sizeof(header));
  for(size_t offset=0;error==ESP_OK&&offset<view.bytes;){const size_t n=std::min<size_t>(4096,view.bytes-offset);error=httpd_resp_send_chunk(req,reinterpret_cast<const char*>(view.data+offset),n);offset+=n;}
  return error==ESP_OK?httpd_resp_send_chunk(req,nullptr,0):error;
}
static esp_err_t postDecode(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Reload this device page to authorize decoding.");
  if(localControl())return localHeld(req);
  auto root=bodyJson(req);if(!root)return result(req,"400 Bad Request","Use a decoder settings object.");
  const char *names[]={"enabled","mode","frequencyHz","bandwidth","baud","polarity","sf","generation","receiverRevision","clear"};unsigned seen=0;bool valid=true;
  for(auto item=root->child;item;item=item->next){unsigned bit=0;for(unsigned n=0;n<sizeof(names)/sizeof(names[0]);++n)if(item->string&&!strcmp(item->string,names[n])){bit=1u<<n;break;}if(!bit||(seen&bit))valid=false;seen|=bit;}
  if(!valid){cJSON_Delete(root);return result(req,"400 Bad Request","Unknown or duplicate decoder setting.");}
  if(auto clear=cJSON_GetObjectItemCaseSensitive(root,"clear")){
    const bool clearing=seen==(1u<<9)&&cJSON_IsTrue(clear);cJSON_Delete(root);if(!clearing)return result(req,"400 Bad Request","Use clear:true by itself.");DecodeService::clearMessages();return decodeStatusResponse(req);
  }
  const auto previous=DecodeService::snapshot();auto settings=previous.settings;
  auto integer=[](const cJSON *value,double low,double high){return cJSON_IsNumber(value)&&std::isfinite(value->valuedouble)&&floor(value->valuedouble)==value->valuedouble&&value->valuedouble>=low&&value->valuedouble<=high;};
  const auto enabled=cJSON_GetObjectItemCaseSensitive(root,"enabled");valid=cJSON_IsBool(enabled);if(valid)settings.enabled=cJSON_IsTrue(enabled);
  if(auto mode=cJSON_GetObjectItemCaseSensitive(root,"mode")){
    bool matched=false;for(auto option:{DecodeService::Mode::Pocsag,DecodeService::Mode::Fsk,DecodeService::Mode::Gfsk,DecodeService::Mode::Adsb,DecodeService::Mode::LoRa,DecodeService::Mode::Flex,DecodeService::Mode::Aprs,DecodeService::Mode::Same,DecodeService::Mode::Dtmf})if(cJSON_IsString(mode)&&mode->valuestring&&!strcmp(mode->valuestring,DecodeService::modeName(option))){settings.mode=option;matched=true;break;}valid=valid&&matched;
  }
  if(auto frequency=cJSON_GetObjectItemCaseSensitive(root,"frequencyHz")){if(!integer(frequency,1,9007199254740991.0))valid=false;else settings.frequencyHz=uint64_t(frequency->valuedouble);}
  if(auto bandwidth=cJSON_GetObjectItemCaseSensitive(root,"bandwidth")){if(!cJSON_IsNumber(bandwidth)||!std::isfinite(bandwidth->valuedouble)||bandwidth->valuedouble<=0||bandwidth->valuedouble>2048000)valid=false;else settings.bandwidth=bandwidth->valuedouble;}
  if(auto baud=cJSON_GetObjectItemCaseSensitive(root,"baud")){if(!integer(baud,0,UINT32_MAX))valid=false;else settings.baud=uint32_t(baud->valuedouble);}
  if(auto sf=cJSON_GetObjectItemCaseSensitive(root,"sf")){if(!integer(sf,0,255))valid=false;else settings.sf=uint8_t(sf->valuedouble);}
  if(auto polarity=cJSON_GetObjectItemCaseSensitive(root,"polarity")){
    bool matched=false;for(auto option:{DecodeService::Polarity::Auto,DecodeService::Polarity::Normal,DecodeService::Polarity::Invert})if(cJSON_IsString(polarity)&&polarity->valuestring&&!strcmp(polarity->valuestring,DecodeService::polarityName(option))){settings.polarity=option;matched=true;break;}valid=valid&&matched;
  }
  const auto generation=cJSON_GetObjectItemCaseSensitive(root,"generation"),revision=cJSON_GetObjectItemCaseSensitive(root,"receiverRevision");
  if((generation&&!integer(generation,0,UINT32_MAX))||(revision&&!integer(revision,0,UINT32_MAX)))valid=false;
  if(!valid){cJSON_Delete(root);return result(req,"400 Bad Request","Invalid decoder setting type or value.");}
  State current;lock(stateMutex);current=state;xSemaphoreGive(stateMutex);
  const uint32_t expectedGeneration=generation?uint32_t(generation->valuedouble):0;
  const bool stale=(generation&&expectedGeneration!=previous.generation)||(revision&&uint32_t(revision->valuedouble)!=current.receiverRevision);cJSON_Delete(root);
  if(stale)return result(req,"409 Conflict","Decoder or receiver settings changed; refresh and retry.");
  RxConfig receiver;receiver.source=current.source;receiver.center=current.center;receiver.span=current.span;receiver.gain=current.gain;receiver.ifGain=current.ifGain;receiver.rtlAgc=current.rtlAgc;receiver.fftSize=current.fft;receiver.threshold=current.threshold;receiver.revision=current.receiverRevision;
  if(const char *error=DecodeService::configure(settings,receiver,current.paused,expectedGeneration))return result(req,"409 Conflict",error);
  return decodeStatusResponse(req);
}
static cJSON *makeState(){
  State s;lock(stateMutex);s=state;xSemaphoreGive(stateMutex);auto net=network();auto root=cJSON_CreateObject();
  if(!root)return nullptr;
  #define NUMBER(name,value) cJSON_AddNumberToObject(root,name,value)
  NUMBER("version",s.version);NUMBER("command",s.command);NUMBER("receiverRevision",s.receiverRevision);NUMBER("epoch",s.viewEpoch);NUMBER("holdRevision",s.holdRevision);
  NUMBER("appliedRevision",Receiver::configApplied.load());NUMBER("recoveries",Receiver::recoveries.load());
  NUMBER("fftCount",Receiver::ffts.load());NUMBER("usbBytes",Receiver::bytes.load());
  cJSON_AddBoolToObject(root,"audioIdle",LocalListen::quiescent());cJSON_AddBoolToObject(root,"decoderIdle",DecodeService::quiescent());
  cJSON_AddBoolToObject(root,"sweep",((s.source==3&&s.span>40000000)||(Sources::rtl(s.source)&&s.span>RtlCapture::FullSpan)));NUMBER("sweepMs",((s.source==3&&s.span>40000000)||(Sources::rtl(s.source)&&s.span>RtlCapture::FullSpan))?Receiver::sweepUs.load()/1000.0:0);
  NUMBER("source",s.source);NUMBER("coverage",s.coverage);NUMBER("minFrequency",Sources::low(s.source));NUMBER("maxFrequency",Sources::high(s.source));cJSON_AddStringToObject(root,"sourceName",Sources::name(s.source));
  NUMBER("tuningOffset",Sources::offset(s.source));NUMBER("hardwareCenter",s.center+Sources::offset(s.source));NUMBER("center",s.center);NUMBER("span",s.span);NUMBER("gain",s.gain);NUMBER("ifGain",s.ifGain);NUMBER("rtlAgc",s.rtlAgc);NUMBER("effectiveIfGain",!Sources::rtl(s.source)?-1:s.gain<0?265:s.ifGain);NUMBER("effectiveRtlAgc",!Sources::rtl(s.source)?-1:s.gain<0?1:s.rtlAgc);NUMBER("rate",s.rate);NUMBER("fft",s.fft);NUMBER("speed",s.speed);
  if(auto speaker=localSpeakerJson())cJSON_AddItemToObject(root,"localSpeaker",speaker);
  NUMBER("palette",s.palette);NUMBER("floor",s.floor);NUMBER("range",s.range);NUMBER("threshold",s.threshold);NUMBER("step",s.step);
  cJSON_AddBoolToObject(root,"capturePaused",Receiver::capturePaused());cJSON_AddBoolToObject(root,"capturePauseApplied",Receiver::capturePauseApplied());cJSON_AddBoolToObject(root,"settingsMenuOpen",CaptureMaintenance::settingsOpen());cJSON_AddBoolToObject(root,"updating",CaptureMaintenance::uploading());
  NUMBER("lcdFrames",s.lcdFrames);NUMBER("lcdIntervalP95Us",s.lcdIntervalP95Us);NUMBER("lcdIntervalP99Us",s.lcdIntervalP99Us);NUMBER("lcdIntervalMaxUs",s.lcdIntervalMaxUs);NUMBER("lcdRenderP99Us",s.lcdRenderP99Us);NUMBER("lcdLateFrames",s.lcdLateFrames);NUMBER("lcdMissedSlots",s.lcdMissedSlots);
  NUMBER("receiver",s.receiver);NUMBER("lcdFps",s.fps);NUMBER("peak",s.peak);NUMBER("duty",s.duty);NUMBER("rowAge",s.rowAge);
  cJSON_AddBoolToObject(root,"lcdRemote",VideoRemote::displayRemote());cJSON_AddBoolToObject(root,"lcdStandby",VideoRemote::displayBlank());
  NUMBER("dropped",double(s.dropped));NUMBER("queueDrops",s.queueDrops);NUMBER("remoteDrops",remoteDrops.load());NUMBER("uptime",millis());
  time_t now=time(nullptr);NUMBER("unix",now>1700000000?double(now):0);
  cJSON_AddBoolToObject(root,"paused",s.paused);cJSON_AddBoolToObject(root,"hold",s.hold);cJSON_AddBoolToObject(root,"gaps",s.gaps);
  cJSON_AddBoolToObject(root,"sourceFallback",s.sourceFallback);
  cJSON_AddStringToObject(root,"token",token);
  if(auto listening=listenJson(s))cJSON_AddItemToObject(root,"listen",listening);
  auto decoding=decodeStatusJson();if(!decoding||!cJSON_AddItemToObject(root,"decode",decoding)){cJSON_Delete(decoding);cJSON_Delete(root);return nullptr;}
  auto nw=cJSON_AddObjectToObject(root,"network");if(!nw){cJSON_Delete(root);return nullptr;}cJSON_AddBoolToObject(nw,"enabled",net.enabled);cJSON_AddBoolToObject(nw,"connected",net.connected);
  cJSON_AddBoolToObject(nw,"ap",net.ap);cJSON_AddBoolToObject(nw,"trying",net.trying);cJSON_AddBoolToObject(nw,"scanning",net.scanning);cJSON_AddBoolToObject(nw,"hasPassword",net.hasPassword);
  cJSON_AddStringToObject(nw,"mode",!net.enabled?"off":net.hostAP?"ap":"client");cJSON_AddStringToObject(nw,"savedSsid",net.savedSsid);
  cJSON_AddStringToObject(nw,"ssid",net.ssid);cJSON_AddStringToObject(nw,"ip",net.ip);cJSON_AddStringToObject(nw,"apSsid",net.apSsid);cJSON_AddStringToObject(nw,"apIp",net.apIp);
  cJSON_AddStringToObject(nw,"message",net.message);cJSON_AddNumberToObject(nw,"rssi",net.rssi);cJSON_AddNumberToObject(nw,"clients",net.clients);
  lock(netMutex);cJSON_AddItemToObject(nw,"networks",cJSON_Parse(scanJson.c_str()));xSemaphoreGive(netMutex);
  #undef NUMBER
  return root;
}
static size_t copyRawState(uint8_t *destination,size_t capacity){
  // Same state schema as /api/state. makeState snapshots state/net under their
  // mutexes and otherwise reads immutable token data or atomic receiver fields;
  // it does not touch HTTP-owned Client statistics or shared packet scratch.
  if(!destination||capacity<2||capacity>INT_MAX||!stateMutex||!netMutex)return 0;
  auto root=makeState();if(!root)return 0;
  const bool valid=cJSON_PrintPreallocated(root,reinterpret_cast<char*>(destination),
                                          static_cast<int>(capacity),false);
  cJSON_Delete(root);return valid?strlen(reinterpret_cast<char*>(destination)):0;
}
static esp_err_t getState(httpd_req_t *req){
  if(!sameOrigin(req,false))return result(req,"403 Forbidden","Use the device's local address.");
  auto root=makeState();char *text=root?cJSON_PrintUnformatted(root):nullptr;cJSON_Delete(root);
  if(!text)return jsonUnavailable(req);
  headers(req);httpd_resp_set_type(req,"application/json");
  const auto error=httpd_resp_send(req,text,HTTPD_RESP_USE_STRLEN);free(text);return error;
}
static esp_err_t getRemote(httpd_req_t *req){
  if(!sameOrigin(req,false))return result(req,"403 Forbidden","Use the device's local address.");
  headers(req);httpd_resp_set_type(req,"application/json");bool held=localControl(),raw=!held&&hasViewer(),video=!held&&(VideoRemote::active()||VideoRemote::hasViewer());
  const uint32_t rawClients=listeners.load()+(RawRtc::active()?1:0);
  char json[256];snprintf(json,sizeof(json),"{\"localTakeover\":%s,\"rawClients\":%lu,\"viewers\":%lu,\"owner\":\"%s\",\"lcdRemote\":%s,\"lcdStandby\":%s,\"token\":\"%s\"}",held?"true":"false",(unsigned long)rawClients,(unsigned long)(raw?rawClients:video?1:0),raw?"raw":video?"video":"none",VideoRemote::displayRemote()?"true":"false",VideoRemote::displayBlank()?"true":"false",token);
  return httpd_resp_send(req,json,HTTPD_RESP_USE_STRLEN);
}
static esp_err_t resumeRemote(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Reload this device page to authorize reconnecting.");
  if(CaptureMaintenance::uploading())return result(req,"409 Conflict","Finish or cancel the firmware update before reconnecting viewers.");
  auto root=bodyJson(req);bool valid=root&&root->child&&!root->child->next&&!strcmp(root->child->string,"resume")&&cJSON_IsTrue(root->child);cJSON_Delete(root);
  if(!valid)return result(req,"400 Bad Request","Use resume:true to request remote viewing.");
  if(VideoRemote::active()||VideoRemote::hasViewer())return result(req,"409 Conflict","The H264 viewer already owns remote viewing. Disconnect it first.");
  resumeRemoteControl();return result(req,"202 Accepted","Remote viewing is available.");
}
static bool integer(cJSON *v,int low,int high,int &out){if(!cJSON_IsNumber(v)||!std::isfinite(v->valuedouble)||floor(v->valuedouble)!=v->valuedouble||v->valuedouble<low||v->valuedouble>high)return false;out=int(v->valuedouble);return true;}
static bool parseControl(cJSON *root,Control &c){
  lock(stateMutex);int source=state.source;xSemaphoreGive(stateMutex);
  if(auto value=cJSON_GetObjectItemCaseSensitive(root,"source")){if(!integer(value,0,4,source))return false;}
  c.source=source; // Bind queued controls to the receiver they were validated for.

  for(auto v=root->child;v;v=v->next){const char *key=v->string;int n=0;uint32_t bit=0;int *dest=nullptr,lo=0,hi=0;
    if(!strcmp(key,"center")||!strcmp(key,"span")){bool center=!strcmp(key,"center");
      double value=v->valuedouble;if(!cJSON_IsNumber(v)||!std::isfinite(value)||floor(value)!=value||value<0||value>(center?6000000000.0:double(UINT32_MAX)))return false;
      uint64_t number=uint64_t(value);if(center?!Sources::validCenter(source,number):!Sources::validSpan(source,number))return false;
      bit=center?CENTER:SPAN;if(c.mask&bit)return false;c.mask|=bit;if(center)c.center=number;else c.span=number;continue;}
    if(!strcmp(key,"paused")||!strcmp(key,"hold")){if(!cJSON_IsBool(v))return false;bit=!strcmp(key,"paused")?PAUSED:HOLD;if(c.mask&bit)return false;c.mask|=bit;if(bit==PAUSED)c.paused=cJSON_IsTrue(v);else c.hold=cJSON_IsTrue(v);continue;}
    if(!strcmp(key,"autoLevel")||!strcmp(key,"resetLevels")||!strcmp(key,"clearHold")){if(!cJSON_IsTrue(v))return false;bit=!strcmp(key,"autoLevel")?AUTO_LEVEL:!strcmp(key,"resetLevels")?RESET_LEVELS:CLEAR_HOLD;if(c.mask&bit)return false;c.mask|=bit;continue;}
    if(!strcmp(key,"source")){bit=SOURCE;dest=&c.source;lo=0;hi=4;}
    else if(!strcmp(key,"gain")){bit=GAIN;dest=&c.gain;lo=-1;hi=Sources::maxGain(source);}
    else if(!strcmp(key,"ifGain")){if(!Sources::rtl(source))return false;bit=IF_GAIN;dest=&c.ifGain;lo=163;hi=265;}
    else if(!strcmp(key,"rtlAgc")){if(!Sources::rtl(source))return false;bit=RTL_AGC;dest=&c.rtlAgc;lo=0;hi=1;}
    else if(!strcmp(key,"fft")){bit=FFT;dest=&c.fft;lo=256;hi=!Sources::rtl(source)?2048:4096;}
    else if(!strcmp(key,"speed")){bit=SPEED;dest=&c.speed;lo=5;hi=40;}
    else if(!strcmp(key,"palette")){bit=PALETTE;dest=&c.palette;lo=0;hi=WaterfallPalette::COUNT-1;}
    else if(!strcmp(key,"floor")){bit=FLOOR;dest=&c.floor;lo=-115;hi=-20;}
    else if(!strcmp(key,"range")){bit=RANGE;dest=&c.range;lo=20;hi=100;}
    else if(!strcmp(key,"threshold")){bit=THRESHOLD;dest=&c.threshold;lo=-110;hi=-5;}
    else if(!strcmp(key,"step")){bit=STEP;dest=&c.step;lo=0;hi=!Sources::rtl(source)?4:3;}else return false;
    if(c.mask&bit||!integer(v,lo,hi,n))return false;
    if(bit==STEP&&source==3&&n<2)return false;
    if(bit==GAIN&&source==3&&n>=0&&n%10)return false;
    if(bit==IF_GAIN&&n!=163&&n!=265)return false;if(bit==GAIN&&source==2&&n==0)return false;
    if(bit==FFT&&!Spectrum::validSize(n))return false;if(bit==SPEED&&n!=5&&n!=10&&n!=20&&n!=40)return false;
    if(bit==GAIN&&Sources::rtl(source)){const int values[]={-1,0,9,14,27,37,77,87,125,144,157,166,197,207,229,254,280,297,328,338,364,372,386,402,421,434,439,445,480,496};if(std::find(std::begin(values),std::end(values),n)==std::end(values))return false;}
    c.mask|=bit;*dest=n;
  }
  return c.mask&&!(c.mask&AUTO_LEVEL&&c.mask&(RESET_LEVELS|FLOOR|RANGE))&&!(c.mask&RESET_LEVELS&&c.mask&(FLOOR|RANGE));
}
static esp_err_t control(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Reload this device page to authorize controls.");
  if(localControl())return localHeld(req);uint32_t generation=leaseGeneration.load();
  auto root=bodyJson(req);Control c;bool ok=root&&parseControl(root,c);cJSON_Delete(root);if(!ok)return result(req,"400 Bad Request","Invalid control values; nothing changed.");
  if(localControl()||generation!=leaseGeneration.load())return localHeld(req);
  c.id=++commandId;QueuedControl queued{c,generation};if(xQueueSend(controls,&queued,0)!=pdTRUE)return result(req,"503 Service Unavailable","Controls are busy. Try again.");
  headers(req);httpd_resp_set_status(req,"202 Accepted");httpd_resp_set_type(req,"application/json");char json[80];snprintf(json,sizeof(json),"{\"accepted\":true,\"command\":%lu}",(unsigned long)c.id);return httpd_resp_send(req,json,HTTPD_RESP_USE_STRLEN);
}
static bool parseWifi(cJSON *root,WifiConfig &cfg){
  if(!root->child)return false;
  for(auto v=root->child;v;v=v->next)for(auto other=v->next;other;other=other->next)if(!strcmp(v->string,other->string))return false;
  auto current=network();cfg.enabled=current.enabled;textCopy(cfg.ssid,current.ssid);bool hasSSID=false;
  for(auto v=root->child;v;v=v->next){if(!strcmp(v->string,"ssid")){if(!cJSON_IsString(v)||!v->valuestring||strlen(v->valuestring)>32||!strlen(v->valuestring))return false;textCopy(cfg.ssid,v->valuestring);hasSSID=true;}
    else if(!strcmp(v->string,"password")){if(!cJSON_IsString(v)||!v->valuestring)return false;size_t len=strlen(v->valuestring);if(len!=0&&(len<8||len>63))return false;textCopy(cfg.password,v->valuestring);cfg.replacePassword=true;}
    else if(!strcmp(v->string,"enabled")){if(!cJSON_IsBool(v))return false;cfg.enabled=cJSON_IsTrue(v);}
    else if(!strcmp(v->string,"setupAP")){if(!cJSON_IsBool(v))return false;cfg.setupAP=cJSON_IsTrue(v);}else return false;
  }
  return !hasSSID||!strcmp(cfg.ssid,current.ssid)||!strcmp(cfg.ssid,current.savedSsid)||cfg.replacePassword;
}
static esp_err_t wifi(httpd_req_t *req){
  if(!sameOrigin(req,true))return result(req,"403 Forbidden","Reload this device page to authorize Wi-Fi changes.");
  if(CaptureMaintenance::uploading())return result(req,"409 Conflict","Finish or cancel the firmware update before changing Wi-Fi.");
  if(localControl())return localHeld(req);uint32_t generation=leaseGeneration.load();
  auto root=bodyJson(req);WifiConfig cfg;bool ok=root&&parseWifi(root,cfg);cJSON_Delete(root);if(!ok)return result(req,"400 Bad Request","Use a 1-32 byte network name and an 8-63 byte password, or an empty password for an open network.");
  if(localControl()||generation!=leaseGeneration.load())return localHeld(req);
  if(!configureWifi(cfg))return result(req,"503 Service Unavailable","A network change is pending.");return result(req,"202 Accepted",!cfg.enabled?"Wi-Fi is turning off. Turn it back on from the LCD.":cfg.setupAP?"Switching to host AP only. Join the network shown on the LCD and open http://192.168.4.1/.":"Switching to Wi-Fi client only. Use the address shown on the LCD after it connects.");
}
static esp_err_t scan(httpd_req_t *req){if(!sameOrigin(req,true))return result(req,"403 Forbidden","Reload this device page.");if(localControl())return localHeld(req);if(!requestScan())return result(req,"409 Conflict","Select Connect to Wi-Fi before scanning.");return result(req,"202 Accepted","Scanning nearby networks.");}
void serialWifi(const char *json){auto root=cJSON_Parse(json);WifiConfig cfg;bool ok=cJSON_IsObject(root)&&parseWifi(root,cfg);cJSON_Delete(root);Serial.println(ok&&configureWifi(cfg)?"WIFI: configuration queued":"WIFI: invalid or busy");}

void networkDiagnostics(){
  auto n=network();
  Serial.printf("NETWORK enabled=%d connected=%d ap=%d ip=%s apIp=%s viewers=%u rssi=%d heap=%u largest=%u\n",n.enabled,n.connected,n.ap,n.ip,n.apIp,n.clients,n.rssi,ESP.getFreeHeap(),unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)));
  Serial.printf("WIFI MODE actual=%u selected=%s\n",unsigned(WiFi.getMode()),!n.enabled?"off":n.hostAP?"ap":"client");
  if(WiFi.getMode()==WIFI_STA){
    wifi_ps_type_t powerSave=WIFI_PS_MIN_MODEM;auto powerResult=esp_wifi_get_ps(&powerSave);
    Serial.printf("STA POWER save=%d result=%s\n",int(powerSave),esp_err_to_name(powerResult));
    wifi_ap_record_t record{};auto associated=esp_wifi_sta_get_ap_info(&record);
    auto staNetif=WiFi.STA.netif();esp_netif_dhcp_status_t clientDhcp=ESP_NETIF_DHCP_INIT;
    if(staNetif)esp_netif_dhcpc_get_status(staNetif,&clientDhcp);
    Serial.printf("STA STATUS status=%u bits=%08lx associated=%s netif=%d up=%d DHCP=%d target=%s\n",unsigned(WiFi.status()),(unsigned long)WiFi.STA.getStatusBits(),esp_err_to_name(associated),staNetif!=nullptr,staNetif&&esp_netif_is_netif_up(staNetif),int(clientDhcp),n.ssid);
  }
  auto apNetif=WiFi.AP.netif();esp_netif_dhcp_status_t dhcp=ESP_NETIF_DHCP_INIT;
  auto err=apNetif?esp_netif_dhcps_get_status(apNetif,&dhcp):ESP_ERR_INVALID_STATE;
  Serial.printf("AP NETIF present=%d up=%d DHCP=%d result=%s\n",apNetif!=nullptr,apNetif&&esp_netif_is_netif_up(apNetif),int(dhcp),esp_err_to_name(err));
  rf_wifi_packet_diagnostics();
  Serial.printf("NET MEMORY internal=%u minimum=%u psram=%u allocFailures=%lu failedSize=%lu failedCaps=%08lx\n",
    unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)),unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)),
    unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),(unsigned long)allocFailures.load(),(unsigned long)failedSize.load(),(unsigned long)failedCaps.load());
  Serial.printf("NET STREAM partial=%lu blocked=%lu maxQueued=%lu limit=%u\n",(unsigned long)partialWrites.load(),(unsigned long)blockedWrites.load(),(unsigned long)txHighWater.load(),unsigned(TX_CAPACITY));
  Serial.printf("NET HISTORY skippedRows=%lu dispatchMaxMs=%lu slots=%u maxAgeMs=%lu\n",(unsigned long)viewerSkippedRows.load(),(unsigned long)streamDispatchMaxMs.load(),FRAME_SLOTS,(unsigned long)MAX_HISTORY_AGE_MS);
}
// The SDK's send-all loops restart the socket timeout on every partial write.
// Budget the whole static response, including headers, on the HTTP task. A
// failed write closes this HTTP/1.1 session; the browser retries that part.
static bool sendStaticBytes(int fd,const uint8_t *bytes,size_t length,uint32_t started){
  while(length&&uint32_t(millis()-started)<800){
    int n=send(fd,bytes,std::min<size_t>(length,4096),MSG_DONTWAIT);
    if(n>0){bytes+=n;length-=size_t(n);continue;}
    if(n==0||(errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR&&errno!=ENOMEM&&errno!=ENOBUFS))return false;
    vTaskDelay(1);
  }
  return length==0;
}
static esp_err_t asset(httpd_req_t *req){
  const char *query=strchr(req->uri,'?');
  const size_t length=query?size_t(query-req->uri):strlen(req->uri);
  const char *version=query&&!strncmp(query,"?v=",3)?query+3:nullptr;
  const WebAsset *found=nullptr;
  for(const auto &item:WEB_ASSETS){
    if(strlen(item.path)!=length||strncmp(req->uri,item.path,length))continue;
    if(version&&item.version[0]&&strcmp(version,item.version))continue;
    if(!version&&!strcmp(item.path,"/viewer-part.js"))continue;
    found=&item;break;
  }
  if(!found&&length==5&&!strncmp(req->uri,"/wifi",length))found=&WEB_ASSETS[0];
  if(!found)return result(req,"404 Not Found","Page not found.");
  const bool requestedVersion=found->version[0]&&version;
  char header[640];
  const int size=snprintf(header,sizeof(header),
    "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %u\r\nContent-Encoding: gzip\r\n"
    "Cache-Control: %s\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n"
    "Content-Security-Policy: %s\r\n\r\n",found->type,unsigned(found->size),
    requestedVersion?"public, max-age=31536000, immutable":"no-store",contentSecurityPolicy);
  if(size<=0||size>=int(sizeof(header)))return ESP_FAIL;
  const int fd=httpd_req_to_sockfd(req);
  const uint32_t started=millis();
  return sendStaticBytes(fd,reinterpret_cast<const uint8_t*>(header),size,started)&&
         sendStaticBytes(fd,found->data,found->size,started)?ESP_OK:ESP_FAIL;
}
static void socketClosed(httpd_handle_t,int fd){VideoRemote::closed(fd);for(auto &client:clients)if(client.fd==fd){client=Client{};--listeners;break;}close(fd);}
static void retireClient(Client &client,const char *reason){
  if(client.closing)return;client.closing=true;
  ++streamTotals.retiredClients;streamTotals.lastRetireReason=reason;
  Serial.printf("RF WEB: closing viewer fd=%d (%s)\n",client.fd,reason);
  if(httpd_sess_trigger_close(server,client.fd)!=ESP_OK)shutdown(client.fd,SHUT_RDWR);
}
static bool flushClient(Client &client){
  if(client.closing)return false;
  if(localControl()||client.leaseGeneration!=leaseGeneration.load()){retireClient(client,"local control");return false;}
  if(client.sent==client.used){client.used=client.sent=0;return true;}
  const uint32_t now=millis();
  if(now-client.progressAt>=5000){retireClient(client,"send stalled");return false;}
  // A partially written WebSocket message must finish intact. Tiny amounts of
  // progress cannot keep an obsolete message and its viewer lease alive forever.
  if(now-client.queuedAt>=8000){retireClient(client,"send too old");return false;}
  // This server uses plain TCP. Never wait for a slow peer on the shared
  // HTTP task, and retain every unsent byte across partial socket writes.
  // On the paced link offer one MSS per pump. A three-row catch-up packet
  // otherwise fills most of the C6's TCP send window in one call.
  const size_t request=std::min<size_t>(client.used-client.sent,CONFIG_LWIP_TCP_MSS);
  int n=send(client.fd,client.tx+client.sent,request,MSG_DONTWAIT);
  if(n>0){if(size_t(n)<request)++partialWrites;client.sent+=n;client.socketBytes+=n;streamTotals.socketBytes+=n;client.progressAt=millis();if(client.sent==client.used)client.used=client.sent=0;}
  else if(n<0){
    const int error=errno;
    if(error==ENOMEM||error==ENOBUFS){++streamTotals.bufferRetries;++blockedWrites;}
    else if(error==EAGAIN||error==EWOULDBLOCK||error==EINTR)++blockedWrites;
    else{streamTotals.lastSocketError=error;retireClient(client,"socket error");return false;}
  }else{retireClient(client,"socket closed");return false;}
  return true;
}
static int queueSend(httpd_handle_t,int fd,const char *data,size_t size,int){
  for(auto &client:clients)if(client.fd==fd&&!client.closing){
    if(size>TX_CAPACITY-(client.used-client.sent)){retireClient(client,"output queue full");return HTTPD_SOCK_ERR_FAIL;}
    if(client.sent){memmove(client.tx,client.tx+client.sent,client.used-client.sent);client.used-=client.sent;client.sent=0;}
    if(!client.used)client.queuedAt=client.progressAt=millis();
    memcpy(client.tx+client.used,data,size);client.used+=size;
    txHighWater=std::max(txHighWater.load(),uint32_t(client.used-client.sent));
    // Includes SDK-generated text/PONG/CLOSE frames. Returning the copied
    // length is valid even if TCP accepted only part: we own the remainder.
    return flushClient(client)?int(size):HTTPD_SOCK_ERR_FAIL;
  }return HTTPD_SOCK_ERR_INVALID;
}
static esp_err_t beforeUpgrade(httpd_req_t *req){
  if(!sameOrigin(req,false)){result(req,"403 Forbidden","Use the device's local address.");return ESP_FAIL;}
  if(localControl()){localHeld(req);return ESP_FAIL;}
  if(VideoRemote::active()||VideoRemote::hasViewer()){result(req,"409 Conflict","The H264 viewer already owns remote viewing. Disconnect it first.");return ESP_FAIL;}
  if(listeners.load()+(RawRtc::active()?1:0)>=MAX_CLIENTS){result(req,"503 Service Unavailable","Three live viewers are already connected.");return ESP_FAIL;}
  return ESP_OK;
}
static esp_err_t afterUpgrade(httpd_req_t *req){
  uint32_t generation=leaseGeneration.load();if(localControl()||VideoRemote::active()||VideoRemote::hasViewer()||listeners.load()+(RawRtc::active()?1:0)>=MAX_CLIENTS)return ESP_FAIL;
  for(auto &client:clients)if(client.fd<0){client=Client{};client.fd=httpd_req_to_sockfd(req);client.leaseGeneration=generation;int yes=1;setsockopt(client.fd,IPPROTO_TCP,TCP_NODELAY,&yes,sizeof(yes));
    client.tx=clientTx+(&client-clients)*TX_CAPACITY;
    if(httpd_sess_set_send_override(server,client.fd,queueSend)!=ESP_OK){client=Client{};return ESP_FAIL;}
    lock(frameMutex);client.cursor=written;xSemaphoreGive(frameMutex);++socketAdmissions;++listeners;
    if(localControl()||generation!=leaseGeneration.load()){retireClient(client,"local control during upgrade");return ESP_FAIL;}return ESP_OK;}
  return ESP_FAIL;
}
static esp_err_t websocket(httpd_req_t *req){
  if(req->method==HTTP_GET)return result(req,"400 Bad Request","A WebSocket upgrade is required.");
  for(auto &client:clients)if(client.fd==httpd_req_to_sockfd(req)&&(localControl()||client.leaseGeneration!=leaseGeneration.load())){retireClient(client,"local control");return ESP_FAIL;}
  httpd_ws_frame_t packet{};auto e=httpd_ws_recv_frame(req,&packet,0);if(e!=ESP_OK)return e;if(packet.len>16)return ESP_FAIL;
  uint8_t message[17]{};packet.payload=message;e=httpd_ws_recv_frame(req,&packet,packet.len);if(e!=ESP_OK)return e;
  if(packet.type==HTTPD_WS_TYPE_TEXT)for(auto &client:clients)if(client.fd==httpd_req_to_sockfd(req)){
    if(packet.len==4&&!memcmp(message,"live",4))client.liveProtocol=true;
    else if(packet.len==5&&!memcmp(message,"pack1",5)&&client.liveProtocol)client.packedRows=true;
    else if(unsigned credits=WebStreamPolicy::creditMessage(message,packet.len))client.credit=std::min(STREAM_WINDOW,client.credit+credits);
  }
  return ESP_OK;
}
static bool queueWebSocket(Client &client,uint8_t opcode,const uint8_t *payload,size_t length){
  // The HTTP task builds spectrum frames directly inside this idle client's
  // bounded queue. flushClient retains any unsent suffix for the next poll.
  if(client.used||length>WIRE_PAYLOAD_CAPACITY){retireClient(client,"WebSocket queue unavailable");return false;}
  uint8_t *body=client.tx+4;
  if(payload!=body)memcpy(body,payload,length);
  const size_t prefix=length<126?2:4;
  uint8_t *packet=body-prefix;packet[0]=0x80|opcode;
  if(prefix==2)packet[1]=length;else{packet[1]=126;packet[2]=length>>8;packet[3]=length;}
  client.sent=4-prefix;client.used=4+length;client.queuedAt=client.progressAt=millis();
  txHighWater=std::max(txHighWater.load(),uint32_t(length+prefix));return flushClient(client);
}
static bool sendFrame(Client &client){
  const uint32_t now=millis();
  if(!WebStreamPolicy::due(now,client.lastSpectrumAt,client.spectrumSent))return false;
  unsigned count=0,historyCount=0,liveCount=0;uint32_t nextCursor=client.cursor,liveSequence=client.lastLive,skippedRows=0;
  bool skipped=false;lock(frameMutex);
  if(publishedRows&&client.liveProtocol){
    // History retains chronological captures, while a separate LIVE role always
    // carries the newest snapshot. Repeated LIVE rows never move the history
    // cursor or create synthetic history during catch-up.
    const auto selected=WebStreamPolicy::select(written,client.cursor,client.lastLive,client.liveSent,
      [](uint32_t seq)->const Frame &{return frames[seq%FRAME_SLOTS];},true);
    count=selected.count;historyCount=selected.historyCount;nextCursor=selected.cursor;
    skippedRows=selected.skipped;skipped=skippedRows!=0;
    for(unsigned i=0;i<count;++i){const auto &f=frames[selected.sequence[i]%FRAME_SLOTS];
      memcpy(&copy[i],&f,offsetof(Frame,data)+f.bins);
      copy[i].flags=(f.flags&WebStreamPolicy::Gap)|selected.roles[i];
      if(selected.roles[i]&WebStreamPolicy::Live){liveSequence=f.sequence;++liveCount;}
    }
  }else if(publishedRows&&written!=client.cursor){
    // RFSv2 compatibility: up to three chronological rows, with the same
    // bounded captured history and explicit skips as the original viewer.
    const uint32_t pending=written-client.cursor,retained=std::min<uint32_t>(pending,MAX_PENDING);
    const uint32_t start=written-retained+1;
    for(uint32_t i=0;i<retained&&count<MAX_BATCH;++i){const uint32_t seq=start+i;const auto &f=frames[seq%FRAME_SLOTS];
      if(f.sequence!=seq||uint32_t(frames[written%FRAME_SLOTS].at-f.at)>MAX_HISTORY_AGE_MS)continue;
      if(count&&!WebStreamPolicy::sameConfig(f,copy[0]))count=0;
      memcpy(&copy[count++],&f,offsetof(Frame,data)+f.bins);
    }
    if(count){historyCount=count;nextCursor=copy[count-1].sequence;skippedRows=uint32_t(nextCursor-client.cursor)-count;skipped=skippedRows!=0;}
  }
  xSemaphoreGive(frameMutex);
  if(!count)return false;
  uint8_t *wire=client.tx+4;size_t offset=48;
  const uint16_t version=client.packedRows?4:client.liveProtocol?3:2;
  packetHeader(wire,copy[0],version,count,skipped);
  for(unsigned i=0;i<count;++i){
    const auto &f=copy[i];uint8_t *payload=wire+offset+16;
    size_t packed=0;
    if(client.packedRows){
      // Both buffers already exist. The receiver ring lock is released before packing.
      const uint32_t start=micros();
      packed=SpectrumRowCodec::encode(f.data,f.bins,payload,f.bins);
      streamTotals.codecTimeUs+=uint32_t(micros()-start);
      ++streamTotals.codecRows;if(packed)++streamTotals.codecPackedRows;
      streamTotals.codecInputBytes+=f.bins;streamTotals.codecOutputBytes+=packed?packed:f.bins;
    }
    const uint16_t stored=packed?uint16_t(packed):f.bins;
    rowHeader(wire+offset,f,f.flags,client.packedRows?stored:0);
    if(!packed)memcpy(payload,f.data,f.bins);
    offset+=16+stored;
  }
  if(!queueWebSocket(client,HTTPD_WS_TYPE_BINARY,wire,offset))return false;
  const size_t packetBytes=offset+(offset<126?2:4);
  const uint32_t enqueuedAt=millis();
  if(client.spectrumSent){client.lastSpectrumGapMs=enqueuedAt-client.lastSpectrumAt;client.maxSpectrumGapMs=std::max(client.maxSpectrumGapMs,client.lastSpectrumGapMs);streamTotals.maxSpectrumGapMs=std::max(streamTotals.maxSpectrumGapMs,client.lastSpectrumGapMs);}
  client.lastSpectrumAt=enqueuedAt;client.spectrumSent=true;client.cursor=nextCursor;
  if(liveCount){client.lastLive=liveSequence;client.liveSent=true;}
  ++client.packets;client.spectrumBytes+=packetBytes;client.historyRows+=historyCount;client.liveRows+=liveCount;client.skippedRows+=skippedRows;
  ++streamTotals.packets;streamTotals.spectrumBytes+=packetBytes;streamTotals.historyRows+=historyCount;streamTotals.liveRows+=liveCount;
  viewerSkippedRows+=skippedRows;--client.credit;return true;
}
static void streamWork(void *){
  streamDispatchMaxMs=std::max(streamDispatchMaxMs.load(),millis()-streamQueuedAt.load());
  uint32_t generation=leaseGeneration.load();
  for(auto &client:clients)if(client.fd>=0&&(localControl()||client.leaseGeneration!=generation))retireClient(client,"local control");
  retiredGeneration=generation;
  uint32_t now=millis(),version;lock(stateMutex);version=state.version;xSemaphoreGive(stateMutex);
  for(auto &client:clients){if(client.fd<0||!flushClient(client)||client.used)continue;
    if(now-client.stateAt>=500||client.stateVersion!=version){auto root=makeState();char *json=root?cJSON_PrintUnformatted(root):nullptr;
      if(!json){cJSON_Delete(root);retireClient(client,"state allocation failed");continue;}
      const bool queued=queueWebSocket(client,HTTPD_WS_TYPE_TEXT,reinterpret_cast<const uint8_t*>(json),strlen(json));free(json);cJSON_Delete(root);if(!queued)continue;++streamTotals.statePackets;client.stateAt=now;client.stateVersion=version;
    }
    if(client.credit&&!client.used)sendFrame(client);
  }VideoRemote::poll();workPending=false;
}

static void streamTask(void *){
  // Wi-Fi scans and C6 status RPCs can take seconds. Never put the live stream
  // scheduler behind those operations, even though acquisition stays active.
  for(;;){if(server&&(listeners||VideoRemote::needsHttpPump()||leaseGeneration.load()!=retiredGeneration.load())&&!workPending.exchange(true)){
      streamQueuedAt=millis();
      if(httpd_queue_work(server,streamWork,nullptr)!=ESP_OK)workPending=false;}
    vTaskDelay(std::max<TickType_t>(1,pdMS_TO_TICKS(5)));}
}

static esp_err_t getStream(httpd_req_t *req){
  if(!sameOrigin(req,false))return result(req,"403 Forbidden","Use the device's local address.");
  // Called only by HTTP owner: Client/socket counters cannot change here.
  // Hold frameMutex only for a bounded metadata snapshot, never JSON work.
  struct Backlog {uint32_t rows=0,ageMs=0;};Backlog backlog[MAX_CLIENTS]{};
  const uint32_t now=millis();uint32_t latestSequence=0,latestAge=0;
  uint64_t captured=0,capturedBytes=0,rtcCopied=0,rtcBytes=0;
  lock(frameMutex);captured=publishedRows;capturedBytes=publishedBytes;rtcCopied=rtcPacketsCopied;rtcBytes=rtcBytesCopied;
  if(captured){latestSequence=written;const auto &latest=frames[written%FRAME_SLOTS];latestAge=now-latest.at;
    for(unsigned i=0;i<MAX_CLIENTS;++i)if(clients[i].fd>=0){
      const uint32_t pending=written-clients[i].cursor,retained=std::min<uint32_t>(pending,MAX_PENDING);
      const uint32_t start=written-retained+1;
      for(uint32_t n=0;n<retained;++n){const uint32_t seq=start+n;const auto &f=frames[seq%FRAME_SLOTS];
        if(f.sequence!=seq||uint32_t(latest.at-f.at)>MAX_HISTORY_AGE_MS||
           (clients[i].liveProtocol&&!WebStreamPolicy::sameConfig(f,latest)))continue;
        if(!backlog[i].rows)backlog[i].ageMs=now-f.at;++backlog[i].rows;
      }
    }
  }
  xSemaphoreGive(frameMutex);
  cJSON *root=cJSON_CreateObject(),*list=cJSON_CreateArray();bool ok=root&&list;
  if(ok){ok=cJSON_AddItemToObject(root,"clients",list);if(!ok)cJSON_Delete(list);}
  else if(list)cJSON_Delete(list);
  auto number=[&](cJSON *to,const char *key,double value){if(ok&&!cJSON_AddNumberToObject(to,key,value))ok=false;};
  auto boolean=[&](cJSON *to,const char *key,bool value){if(ok&&!cJSON_AddBoolToObject(to,key,value))ok=false;};
  number(root,"now",now);number(root,"paceMs",WebStreamPolicy::MinPacketPeriodMs);
  number(root,"publishLimitFps",WebStreamPolicy::PublicationRate);
  number(root,"historyLimitRows",MAX_PENDING);number(root,"historyLimitMs",MAX_HISTORY_AGE_MS);
  boolean(root,"localTakeover",localControl());boolean(root,"paused",frozen.load());
  number(root,"publishedRows",captured);number(root,"publishedBinBytes",capturedBytes);
  boolean(root,"rtcActive",RawRtc::active());number(root,"rawViewers",listeners.load()+(RawRtc::active()?1:0));
  number(root,"rtcPacketsCopied",rtcCopied);number(root,"rtcBytesCopied",rtcBytes);
  number(root,"wsCodecRows",streamTotals.codecRows);number(root,"wsCodecPackedRows",streamTotals.codecPackedRows);
  number(root,"wsCodecInputBytes",streamTotals.codecInputBytes);number(root,"wsCodecOutputBytes",streamTotals.codecOutputBytes);
  number(root,"wsCodecTimeUs",streamTotals.codecTimeUs);
  number(root,"latestSequence",latestSequence);number(root,"latestAgeMs",latestAge);
  number(root,"packetsQueued",streamTotals.packets);number(root,"spectrumBytesQueued",streamTotals.spectrumBytes);
  number(root,"socketBytesSent",streamTotals.socketBytes);number(root,"statePacketsQueued",streamTotals.statePackets);
  number(root,"historyRowsQueued",streamTotals.historyRows);number(root,"liveRowsQueued",streamTotals.liveRows);
  number(root,"skippedRows",viewerSkippedRows.load());number(root,"remoteDrops",remoteDrops.load());
  number(root,"partialWrites",partialWrites.load());number(root,"blockedWrites",blockedWrites.load());
  number(root,"bufferRetries",streamTotals.bufferRetries);number(root,"retiredClients",streamTotals.retiredClients);
  number(root,"lastSocketError",streamTotals.lastSocketError);
  if(ok&&!cJSON_AddStringToObject(root,"lastRetireReason",streamTotals.lastRetireReason))ok=false;
  number(root,"txHighWater",txHighWater.load());number(root,"dispatchMaxMs",streamDispatchMaxMs.load());
  number(root,"maxSendGapMs",streamTotals.maxSpectrumGapMs);
  for(unsigned i=0;i<MAX_CLIENTS&&ok;++i){const auto &c=clients[i];if(c.fd<0)continue;
    auto item=cJSON_CreateObject();if(!item){ok=false;break;}
    if(!cJSON_AddItemToArray(list,item)){cJSON_Delete(item);ok=false;break;}
    number(item,"fd",c.fd);number(item,"protocol",c.packedRows?4:c.liveProtocol?3:2);boolean(item,"closing",c.closing);
    number(item,"credit",c.credit);number(item,"cursor",c.cursor);number(item,"lastLiveSequence",c.lastLive);
    number(item,"pendingBytes",c.used-c.sent);number(item,"pendingAgeMs",c.used>c.sent?now-c.queuedAt:0);
    number(item,"backlogRows",backlog[i].rows);number(item,"backlogAgeMs",backlog[i].ageMs);
    number(item,"lastSendAgeMs",c.spectrumSent?now-c.lastSpectrumAt:0);number(item,"lastSendGapMs",c.lastSpectrumGapMs);
    number(item,"maxSendGapMs",c.maxSpectrumGapMs);number(item,"packetsQueued",c.packets);
    number(item,"spectrumBytesQueued",c.spectrumBytes);number(item,"socketBytesSent",c.socketBytes);
    number(item,"historyRowsQueued",c.historyRows);number(item,"liveRowsQueued",c.liveRows);number(item,"skippedRows",c.skippedRows);
  }
  char json[4096];if(ok)ok=cJSON_PrintPreallocated(root,json,sizeof(json),false);cJSON_Delete(root);
  headers(req);httpd_resp_set_type(req,"application/json");
  if(!ok){httpd_resp_set_status(req,"503 Service Unavailable");return httpd_resp_send(req,"{\"message\":\"Stream telemetry unavailable.\"}",HTTPD_RESP_USE_STRLEN);}
  return httpd_resp_send(req,json,HTTPD_RESP_USE_STRLEN);
}

static void networkTask(void *){
  Preferences prefs;prefs.begin("rf-network",false);WifiConfig saved;
  saved.enabled=prefs.getBool("enabled",true);textCopy(saved.ssid,prefs.getString("ssid","").c_str());textCopy(saved.password,prefs.getString("password","").c_str());
  saved.setupAP=prefs.getBool("hostAP",!saved.ssid[0]);
  Serial.printf("RF WIFI: lifecycle fix=%d SDIO handoff=%d\n",rf_hosted_lifecycle_fix_version(),rf_sdio_handoff_fix_version());
  char apName[33],apPassword[17];snprintf(apName,sizeof(apName),"RF-Scope-%04X",unsigned(ESP.getEfuseMac()&65535));
  constexpr char keyAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  static_assert(sizeof(keyAlphabet) - 1 == 32);
  String apKey = prefs.getString("apkey", "");
  if (apKey.length() != 12 || strspn(apKey.c_str(), keyAlphabet) != 12) {
    uint8_t randomBytes[12];
    esp_fill_random(randomBytes, sizeof(randomBytes));
    char key[sizeof(randomBytes) + 1]{};
    for (size_t i = 0; i < sizeof(randomBytes); ++i) {
      key[i] = keyAlphabet[randomBytes[i] & 31];
    }
    apKey = key;
    prefs.putString("apkey", apKey);
  }
  textCopy(apPassword,apKey.c_str());
  WifiConfig active=saved;bool ap=false,started=false,wasConnected=false,mdns=false,ntp=false;
  uint32_t attemptAt=0,refreshAt=0,rssiAt=0,associatedAt=0;int cachedRssi=0;char message[112]="Wi-Fi starting";HostedRecovery::Monitor transportHealth;
  WiFi.useStaticBuffers(true);WiFi.persistent(false);WiFi.setHostname("rf-scope");WiFi.setAutoReconnect(false);
  auto stopServices=[&](){
    if(mdns){MDNS.end();mdns=false;}if(ntp){esp_sntp_stop();ntp=false;}
    if(info.scanning){esp_wifi_scan_stop();WiFi.scanDelete();lock(netMutex);info.scanning=false;xSemaphoreGive(netMutex);}
    scanWanted=false;
    // Stop DHCP before destroying an AP netif. Never call softAPdisconnect(),
    // which clears/restarts the AP and can leave an orphan DHCP socket.
    if(auto netif=WiFi.AP.netif()){
      auto err=esp_netif_dhcps_stop(netif);
      if(err!=ESP_OK&&err!=ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED)Serial.printf("RF AP: DHCP stop failed: %s\n",esp_err_to_name(err));
    }
    if(auto netif=WiFi.STA.netif()){
      auto err=esp_netif_dhcpc_stop(netif);
      if(err!=ESP_OK&&err!=ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED)Serial.printf("RF WIFI: DHCP client stop failed: %s\n",esp_err_to_name(err));
    }
  };
  auto publish=[&](){
    NetworkInfo n;lock(netMutex);n=info;xSemaphoreGive(netMutex);
    n.enabled=active.enabled;n.hostAP=active.setupAP;n.connected=wasConnected;n.ap=ap;
    n.trying=active.enabled&&!active.setupAP&&!wasConnected&&active.ssid[0];n.hasPassword=saved.password[0];n.rssi=wasConnected?cachedRssi:0;
    textCopy(n.ssid,active.ssid);textCopy(n.savedSsid,saved.ssid);
    textCopy(n.ip,wasConnected?WiFi.localIP().toString().c_str():"");
    textCopy(n.apSsid,apName);textCopy(n.apPassword,apPassword);textCopy(n.apIp,ap?WiFi.softAPIP().toString().c_str():"");textCopy(n.message,message);
    ++n.version;lock(netMutex);info=n;xSemaphoreGive(netMutex);refreshAt=millis();
  };
  WifiConfig requested;bool pendingRequest=false,networkSavePending=false;uint32_t requestAt=0;
  for(;;){uint32_t now=millis();
    if(!pendingRequest&&xQueueReceive(wifiRequests,&requested,0)==pdTRUE){pendingRequest=true;requestAt=now;}
    // Deliver the acceptance response before switching away from its interface.
    if(pendingRequest&&!CaptureMaintenance::uploading()&&now-requestAt>=400){pendingRequest=false;transportHealth.observe(false,false);apInfoAt=0;
      if(!requested.replacePassword&&!strcmp(requested.ssid,saved.ssid))textCopy(requested.password,saved.password);
      const bool unchanged=active.enabled==requested.enabled&&active.setupAP==requested.setupAP&&
        (requested.setupAP||(!strcmp(requested.ssid,active.ssid)&&!strcmp(requested.password,active.password)));
      if(!unchanged||active.temporary!=requested.temporary||!started||(active.enabled&&(active.setupAP?!ap:!wasConnected))){
        stopServices();active=requested;started=false;ap=false;wasConnected=false;
        textCopy(message,!active.enabled?"Wi-Fi is off.":active.setupAP?"Starting host AP...":"Connecting to Wi-Fi...");publish();
        // Exactly one interface, even during transitions. No WIFI_AP_STA and no
        // automatic AP fallback when a selected client network is unavailable.
        const auto mode=!active.enabled?WIFI_OFF:active.setupAP?WIFI_AP:WIFI_STA;
        // Retire the old interface before creating the new one. Hosted channel
        // teardown can unregister callbacks; never let it touch a new interface.
        bool modeReady=WiFi.mode(WIFI_OFF)&&(!active.enabled||WiFi.mode(mode));
        if(!modeReady){
          WiFi.mode(WIFI_OFF);textCopy(message,"Wi-Fi mode could not start. Select the mode to retry.");attemptAt=millis();
        }
        if(!active.temporary&&(saved.enabled!=active.enabled||saved.setupAP!=active.setupAP)){
          saved.enabled=active.enabled;saved.setupAP=active.setupAP;
          networkSavePending=true;networkSettingsDirty=true;SettingsSave::changed(millis());
        }
      }
      --wifiOutstanding;
    }
    now=millis();
    if(active.enabled){
      if(!started){
        const auto mode=active.setupAP?WIFI_AP:WIFI_STA;
        if(WiFi.getMode()!=mode&&!WiFi.mode(mode)){
          textCopy(message,"Wi-Fi mode could not start. Select the mode to retry.");publish();vTaskDelay(pdMS_TO_TICKS(1000));continue;
        }
        WiFi.setSleep(false);started=true;attemptAt=millis();
        if(active.setupAP){
          ap=WiFi.softAPConfig(IPAddress(192,168,4,1),IPAddress(192,168,4,1),IPAddress(255,255,255,0))&&WiFi.softAP(apName,apPassword);
          if(!ap){stopServices();WiFi.mode(WIFI_OFF);textCopy(message,"Host AP failed. Select HOST AP to retry.");}
          else {textCopy(message,"Hosting AP. Join it and open 192.168.4.1.");Serial.println("RF WIFI: host AP only at 192.168.4.1");}
        }else if(active.ssid[0]){
          auto result=WiFi.begin(active.ssid,active.password);Serial.printf("RF WIFI: join requested status=%u\n",unsigned(result));textCopy(message,"Connecting to Wi-Fi...");
        }else textCopy(message,"Select a network and enter its password.");
      }
      now=millis(); // Interface startup may block; compare retries to fresh time.
      if(!active.setupAP){
        bool connected=WiFi.status()==WL_CONNECTED&&uint32_t(WiFi.localIP());
        if(connected&&!wasConnected){
          associatedAt=millis();transportHealth.observe(false,false);
          textCopy(message,"Connected to Wi-Fi. Host AP is off.");Serial.printf("RF WEB: client only http://%s/\n",WiFi.localIP().toString().c_str());
          if(!active.temporary&&(strcmp(active.ssid,saved.ssid)||strcmp(active.password,saved.password))){
            textCopy(saved.ssid,active.ssid);textCopy(saved.password,active.password);
            networkSavePending=true;networkSettingsDirty=true;SettingsSave::changed(millis());
          }
          if(!mdns)mdns=MDNS.begin("rf-scope");if(!ntp){configTime(0,0,"pool.ntp.org","time.cloudflare.com");ntp=true;}
        }
        if(!connected&&wasConnected){attemptAt=now;textCopy(message,"Wi-Fi disconnected. Reconnecting; host AP stays off.");WiFi.reconnect();}
        if(!CaptureMaintenance::uploading()&&!connected&&active.ssid[0]&&uint32_t(now-attemptAt)>30000){
          // A stale hosted interface can associate without delivering an IP.
          // Repeated begin() calls leave that state intact. Retire DHCP and the
          // whole client interface before retrying, always in client-only mode.
          Serial.println("RF WIFI: no client IP after 30 seconds; restarting client interface");
          stopServices();WiFi.mode(WIFI_OFF);started=false;wasConnected=false;
          textCopy(message,"Could not join Wi-Fi. Check settings; retrying client mode.");publish();
          vTaskDelay(pdMS_TO_TICKS(250));continue;
        }
        wasConnected=connected;
        if(!CaptureMaintenance::uploading()&&scanWanted.exchange(false)&&!info.scanning){WiFi.scanDelete();int code=WiFi.scanNetworks(true,true,false,120);if(code==WIFI_SCAN_RUNNING){lock(netMutex);info.scanning=true;xSemaphoreGive(netMutex);}}
        if(info.scanning){int count=WiFi.scanComplete();if(count>=0){
          auto list=cJSON_CreateArray();for(int i=0;i<std::min(count,16);++i){auto item=cJSON_CreateObject();cJSON_AddStringToObject(item,"ssid",WiFi.SSID(i).c_str());cJSON_AddNumberToObject(item,"rssi",WiFi.RSSI(i));cJSON_AddBoolToObject(item,"secured",WiFi.encryptionType(i)!=WIFI_AUTH_OPEN);cJSON_AddItemToArray(list,item);}char *json=cJSON_PrintUnformatted(list);
          lock(netMutex);scanJson=json;info.scanning=false;info.scanCount=std::min(count,6);for(int i=0;i<info.scanCount;++i)textCopy(info.networks[i],WiFi.SSID(i).c_str());xSemaphoreGive(netMutex);free(json);cJSON_Delete(list);WiFi.scanDelete();
        }else if(count==WIFI_SCAN_FAILED){lock(netMutex);info.scanning=false;xSemaphoreGive(netMutex);}}
      }else {wasConnected=false;scanWanted=false;}
    }else {wasConnected=false;scanWanted=false;}
    if(networkSavePending&&!CaptureMaintenance::uploading()&&SettingsSave::ready(millis())){
      bool ok=prefs.putBool("enabled",saved.enabled)>0;
      ok&=prefs.putBool("hostAP",saved.setupAP)>0;
      // Preferences returns zero for a successfully stored empty string too.
      prefs.putString("ssid",saved.ssid);prefs.putString("password",saved.password);
      ok&=prefs.getString("ssid","")==saved.ssid;ok&=prefs.getString("password","")==saved.password;
      networkSavePending=!ok;networkSettingsDirty=networkSavePending;Serial.printf("NVS WIFI SAVE: idle=%lu ok=%d\n",(unsigned long)SettingsSave::idle(millis()),ok);
      if(!ok)SettingsSave::changed(millis());
    }
    // Hosted RSSI is a synchronous radio RPC (up to five seconds). Keep the
    // last reading during live delivery; connection/IP events remain active.
    auto recoveryEligible=[&](){return active.enabled&&!active.setupAP&&!active.temporary&&started&&wasConnected&&
      WiFi.status()==WL_CONNECTED&&uint32_t(WiFi.localIP())&&!pendingRequest&&!wifiOutstanding.load()&&
      !info.scanning&&!scanWanted.load()&&!CaptureMaintenance::uploading()&&!OtaUpdate::maintenance()&&
      !OtaUpdate::pendingVerification()&&!networkSavePending&&uint32_t(millis()-associatedAt)>=30000;};
    const bool probeAllowed=wasConnected&&!active.setupAP&&!pendingRequest&&!wifiOutstanding.load()&&!info.scanning&&!scanWanted.load()&&
      !CaptureMaintenance::uploading()&&!VideoRemote::active()&&!listeners.load()&&!RawRtc::active();
    if(!probeAllowed)transportHealth.observe(false,false);
    if(probeAllowed&&uint32_t(now-rssiAt)>=5000){
      // RSSI() discards its RPC error and returns0. Inspect the real result:
      // missing Hosted disconnect events can otherwise leave a dead link
      // looking associated forever. Never probe during flash/media teardown.
      wifi_ap_record_t record{};const uint32_t began=millis();const esp_err_t err=esp_wifi_sta_get_ap_info(&record);const uint32_t took=millis()-began;rssiAt=millis();
      const bool good=err==ESP_OK&&record.rssi<0;
      if(good){cachedRssi=record.rssi;apInfoAt.store(millis(),std::memory_order_release);}
      const bool ordinary=err==ESP_ERR_WIFI_NOT_CONNECT||err==ESP_ERR_WIFI_NOT_INIT||err==ESP_ERR_WIFI_NOT_STARTED;
      //0x2fxx are transport/RPC errors in pinned esp_hosted2.12.13. Also
      // recognize a full five-second failed RPC without relying on that ABI.
      const bool fault=err!=ESP_OK&&!ordinary&&((uint32_t(err)>=0x2f00&&uint32_t(err)<0x3000)||took>=4000);
      if(fault)Serial.printf("RF WIFI: AP-info transport err=0x%x time=%lu consecutive=%u\n",unsigned(err),(unsigned long)took,transportHealth.count()+1);
      const bool eligible=recoveryEligible();
      if(transportHealth.observe(eligible,fault)&&maintenanceOwner.claim(HostedRecovery::Owner::Recovery)){
        // User intent or an OTA can change while the RPC is blocked. Claim
        // ownership and recheck before restarting the already-valid app.
        if(!recoveryEligible()){maintenanceOwner.release(HostedRecovery::Owner::Recovery);transportHealth.observe(false,false);}
        else{LocalListen::invalidate("Wi-Fi recovering");textCopy(message,"Wi-Fi transport stalled; restarting safely.");wasConnected=false;publish();Serial.println("RF WIFI: restarting after3 confirmed transport failures");vTaskDelay(pdMS_TO_TICKS(150));ESP.restart();}
      }
    }
    if(uint32_t(millis()-refreshAt)>=250)publish();
    vTaskDelay(std::max<TickType_t>(1,pdMS_TO_TICKS(5)));
  }
}
void begin(){
  // The failure hook cannot allocate or block; report its counters on demand.
  ESP_ERROR_CHECK(heap_caps_register_failed_alloc_callback([](size_t size,uint32_t caps,const char *){failedSize=size;failedCaps=caps;++allocFailures;}));
  ESP_ERROR_CHECK(Network.begin()?ESP_OK:ESP_FAIL);
  WiFi.onEvent([](arduino_event_id_t event,arduino_event_info_t data){
    if(event==ARDUINO_EVENT_WIFI_AP_START)Serial.println("RF AP: interface started");
    else if(event==ARDUINO_EVENT_WIFI_AP_STOP)Serial.println("RF AP: interface stopped");
    else if(event==ARDUINO_EVENT_WIFI_AP_STACONNECTED)Serial.println("RF AP: client associated");
    else if(event==ARDUINO_EVENT_WIFI_AP_STADISCONNECTED)Serial.println("RF AP: client disconnected");
    else if(event==ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED)Serial.printf("RF AP: DHCP lease %s\n",IPAddress(data.wifi_ap_staipassigned.ip.addr).toString().c_str());
    else if(event==ARDUINO_EVENT_WIFI_STA_DISCONNECTED)Serial.printf("RF WIFI: disconnected reason=%u\n",unsigned(data.wifi_sta_disconnected.reason));
    else if(event==ARDUINO_EVENT_WIFI_STA_START)Serial.println("RF WIFI: client interface started");
    else if(event==ARDUINO_EVENT_WIFI_STA_CONNECTED)Serial.println("RF WIFI: client associated");
    else if(event==ARDUINO_EVENT_WIFI_STA_GOT_IP)Serial.println("RF WIFI: client got IP");
  });
  frameMutex=xSemaphoreCreateMutex();stateMutex=xSemaphoreCreateMutex();netMutex=xSemaphoreCreateMutex();controls=xQueueCreate(12,sizeof(QueuedControl));wifiRequests=xQueueCreate(2,sizeof(WifiConfig));
  frames=(Frame*)heap_caps_calloc(FRAME_SLOTS,sizeof(Frame),MALLOC_CAP_SPIRAM);copy=(Frame*)heap_caps_malloc(MAX_BATCH*sizeof(Frame),MALLOC_CAP_SPIRAM);
  clientTx=(uint8_t*)heap_caps_malloc(MAX_CLIENTS*TX_CAPACITY,MALLOC_CAP_SPIRAM);
  ESP_ERROR_CHECK(frameMutex&&stateMutex&&netMutex&&controls&&wifiRequests&&frames&&copy&&clientTx?ESP_OK:ESP_ERR_NO_MEM);
  uint8_t random[16];esp_fill_random(random,16);for(int i=0;i<16;++i)snprintf(token+i*2,3,"%02x",random[i]);
  listeningAvailable=ListenDsp::begin();DecodeService::begin();
  DecodeService::setAudioStopCallback([](){stopListening(0,"Device decoder selected");LocalListen::stopForBrowser();});
  decodeRows=static_cast<DecodeService::Message*>(heap_caps_malloc(DECODE_ROWS*sizeof(DecodeService::Message),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  decodeJsonBuffer=static_cast<char*>(heap_caps_malloc(DECODE_JSON_BYTES,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  httpd_config_t config=HTTPD_DEFAULT_CONFIG();config.stack_size=8192;config.task_priority=2;config.core_id=1;config.max_open_sockets=7;config.max_uri_handlers=48;config.max_resp_headers=10;config.lru_purge_enable=true;config.recv_wait_timeout=2;config.send_wait_timeout=1;config.close_fn=socketClosed;config.open_fn=[](httpd_handle_t,int fd)->esp_err_t{int yes=1;return setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&yes,sizeof(yes))==0?ESP_OK:ESP_FAIL;};
  ESP_ERROR_CHECK(httpd_start(&server,&config));
  auto route=[](const char *uri,httpd_method_t method,esp_err_t(*handler)(httpd_req_t*),bool ws=false){httpd_uri_t r{};r.uri=uri;r.method=method;r.handler=handler;r.is_websocket=ws;if(ws){r.ws_pre_handshake_cb=beforeUpgrade;r.ws_post_handshake_cb=afterUpgrade;}ESP_ERROR_CHECK(httpd_register_uri_handler(server,&r));};
  route("/api/state",HTTP_GET,getState);route("/api/stream",HTTP_GET,getStream);route("/api/remote",HTTP_GET,getRemote);route("/api/remote",HTTP_POST,resumeRemote);route("/api/control",HTTP_POST,control);route("/api/wifi",HTTP_POST,wifi);route("/api/scan",HTTP_POST,scan);route("/stream",HTTP_GET,websocket,true);
  route("/api/listen",HTTP_GET,getListen);route("/api/listen",HTTP_POST,postListen);
  route("/api/local-listen",HTTP_GET,getLocalListen);route("/api/local-listen",HTTP_POST,postLocalListen);
  route("/api/settings-menu",HTTP_POST,settingsMenu);
  OtaUpdate::Hooks otaHooks;
  otaHooks.enterMaintenance=[](){
    if(!maintenanceOwner.claim(HostedRecovery::Owner::Ota))return false;
    CaptureMaintenance::ota(true);
    if(wifiOutstanding.load()||networkSettingsDirty.load()||scanWanted.load()||network().scanning||DecodeService::snapshot().selfTestRunning){CaptureMaintenance::ota(false);maintenanceOwner.release(HostedRecovery::Owner::Ota);return false;}
    const uint32_t displayRequest=++displayMaintenanceRequest;
    LocalListen::setMaintenancePaused(true);takeLocalControl();
    // HTTP owns these WS clients. Detach and shut down now; queued close
    // callbacks cannot run until this handler returns, so never wait for them.
    for(auto &client:clients)if(client.fd>=0){const int fd=client.fd;client=Client{};--listeners;shutdown(fd,SHUT_RDWR);httpd_sess_trigger_close(server,fd);}
    const uint32_t since=millis();
    while(uint32_t(millis()-since)<12000){
      VideoRemote::pollMaintenance();
      if(Receiver::capturePauseApplied()&&RawRtc::quiescent()&&VideoRemote::quiescent()&&displayMaintenanceAck.load()==displayRequest)return true;
      delay(5);
    }
    CaptureMaintenance::ota(false);maintenanceOwner.release(HostedRecovery::Owner::Ota);return false;
  };
  otaHooks.leaveMaintenance=[](){CaptureMaintenance::ota(false);maintenanceOwner.release(HostedRecovery::Owner::Ota);};
  otaHooks.requestRecoveryAP=requestRecoveryAP;
  ESP_ERROR_CHECK(OtaUpdate::begin(server,sameOrigin,otaHooks)?ESP_OK:ESP_FAIL);
  route("/api/decode",HTTP_GET,getDecode);route("/api/decode",HTTP_POST,postDecode);
  route("/api/decode/iq",HTTP_GET,getDecodeCapture);
  route("/api/capture/iq",HTTP_POST,postRawIqCapture);route("/api/capture/iq/status",HTTP_GET,getRawIqStatus);route("/api/capture/iq.bin",HTTP_GET,getRawIqCapture);
  VideoRemote::begin(server,sameOrigin);
  RawRtc::setAdmission([](){return !CaptureMaintenance::uploading()&&listeners.load()<MAX_CLIENTS&&!VideoRemote::active()&&!VideoRemote::hasViewer()&&!localControl();});
  RawRtc::setLocalControlCheck(VideoRemote::localControl);RawRtc::setPacketProvider(copyLatestPacket);RawRtc::setStateProvider(copyRawState);
  RawRtc::setListenProvider(copyListenPacket,[](uint32_t session){stopListening(session,"Realtime viewer disconnected");});
  RawRtc::setListenValidityCheck(listenPacketCurrent);
  RawRtc::begin(server,sameOrigin);
  route("/",HTTP_GET,asset);route("/wifi",HTTP_GET,asset);for(const char *path:WEB_STATIC_PATHS)route(path,HTTP_GET,asset);
  ESP_ERROR_CHECK(xTaskCreatePinnedToCore(networkTask,"rf-network",8192,nullptr,2,nullptr,1)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
  ESP_ERROR_CHECK(xTaskCreatePinnedToCore(streamTask,"rf-stream",3072,nullptr,2,nullptr,1)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
}
}
