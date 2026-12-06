// SPDX-License-Identifier: GPL-3.0-or-later
// Local H.264 WebRTC sender. HTTP carries signaling only; SRTP media uses UDP.
#include "video_rtc.h"
#include "capture_maintenance.h"
#include "media_quiesce_policy.h"
#include "video_rtc_profile.h"
#include "video_rtc_cc.h"
#include "video_rtc_packet.h"
#include <Arduino.h>
#include <atomic>
#include <algorithm>
#include <string>
#include <cJSON.h>
#include <cerrno>
#include <cmath>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_peer.h>
#include <esp_peer_default.h>
#include <lwip/sockets.h>
#include <lwip/inet.h>

// Keep peer packet pools outside the USB/DMA internal heap. These override the
// component's documented weak media_lib allocation functions, not RTOS objects.
extern "C" void *media_lib_malloc(size_t n){return heap_caps_malloc(n,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
extern "C" void *media_lib_calloc(size_t n,size_t size){return heap_caps_calloc(n,size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
extern "C" void *media_lib_realloc(void *p,size_t n){return heap_caps_realloc(p,n,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
extern "C" void media_lib_free(void *p){heap_caps_free(p);}

namespace VideoRtc {
constexpr size_t AU_CAP=512*1024,MAX_SIGNAL=16384;
constexpr unsigned HISTORY=32;
struct Signal {uint32_t session,id;uint8_t type;char *text;uint32_t address=0;}; // 1 offer/answer, 2 candidate, 3 stop
struct Frame {uint32_t sequence,captureAt,rtpTimestamp,sentAt,sendUs,bytes;bool key;};
struct Pending {uint32_t session,captureAt,sequence;size_t length;unsigned width,height;bool key;};
static QueueHandle_t incoming,outgoing;
static SemaphoreHandle_t signalMutex;
static uint32_t outboundId=0;
static bool (*auth)(httpd_req_t *,bool);
static bool (*admit)();
static std::atomic<bool (*)()> localControlCheck{nullptr};
static bool localControl(){auto check=localControlCheck.load();return CaptureMaintenance::uploading()||(check&&check());}
static std::atomic<bool> isActive{false},isConnected{false},forceKey{false},needKey{true};
static std::atomic<bool> compactKey{true};
static MediaQuiesce::WorkerResource peerResource;
static std::atomic<uint32_t> sessionId{0},lastSeen{0},sentFrames{0},sessionFrames{0},sendErrors{0},skipped{0},state{0};
static std::atomic<uint32_t> targetBitrate{4000000},rtpPackets{0},pacedWaitUs{0},pliRequests{0},suppressedPli{0},keyFrames{0},lastKeySent{0};
static RtcRate::Controller congestion;
static std::atomic<uint32_t> effectiveBitrate{2000000},rembBitrate{0},twccBitrate{0},lossPermille{0},rembReports{0},twccReports{0},feedbackAt{0},rateCuts{0},rateRises{0};
struct Timing {std::atomic<uint32_t> calls{0},totalUs{0},maxUs{0};};
static Timing agentTime,udpTime,cryptoTime,auTime,loopTime;
static std::atomic<uint32_t> udpErrors{0},lastUdpErrno{0},lastAuUs{0};
static std::atomic<uint32_t> rtxAttempted{0},rtxSent{0},staleRtxDropped{0};
static RtcPacket::History wireHistory;
static TaskHandle_t rtcTask;
static uint32_t lastPliAccepted=0;
static int64_t packetDeadlineUs=0;
static std::atomic<int> slot{0}; // free, copying, ready, sending
static std::atomic<bool> pendingIsKey{false};
static uint8_t *accessUnit;
static Pending pending;
static portMUX_TYPE historyMux=portMUX_INITIALIZER_UNLOCKED;
static Frame history[HISTORY]{};
static unsigned historyHead=0,historyCount=0;
static Frame currentFrame{};
static std::atomic<uint32_t> workerSession{0};
static std::atomic<uint32_t> openedAt{0};
// Only the HTTP server task reads/writes these admission and retry identifiers.
static uint32_t offerNonce=0,offerAddress=0,lastCandidateId=0,lastBootstrapRequest=0;
static std::atomic<unsigned> encodedWidth{720},encodedHeight{1280};
static std::atomic<int> lastError{0};
static webrtc_h264_offer_profiles_t offeredProfiles{};
static void publishCongestion(){effectiveBitrate=congestion.rate;rembBitrate=congestion.remb;twccBitrate=congestion.twcc;lossPermille=congestion.lossPermille;rembReports=congestion.rembReports;twccReports=congestion.twccReports;feedbackAt=congestion.feedbackAt;rateCuts=congestion.cuts;rateRises=congestion.rises;}
static int onRemb(esp_peer_remb_report_t *report,void *){
  if(report&&workerSession==sessionId&&active()){congestion.receiveRemb(report->bitrate,millis());publishCongestion();}return 0;
}
static int onTwcc(esp_peer_twcc_report_t *report,void *){
  if(report&&workerSession==sessionId&&active()&&std::isfinite(report->lost_ratio)){
    const uint32_t loss=uint32_t(std::clamp(report->lost_ratio,0.0f,1.0f)*1000.0f);
    congestion.receiveTwcc(report->recv_bitrate,loss,report->sent_packets,millis());publishCongestion();
  }return 0;
}

static esp_err_t response(httpd_req_t *r,const char *status,const char *body){
  httpd_resp_set_status(r,status);httpd_resp_set_type(r,"application/json");httpd_resp_set_hdr(r,"Cache-Control","no-store");return httpd_resp_send(r,body,HTTPD_RESP_USE_STRLEN);
}
static char *copyText(const char *text,size_t n){if(n>MAX_SIGNAL)return nullptr;auto p=(char*)heap_caps_malloc(n+1,MALLOC_CAP_SPIRAM);if(p){memcpy(p,text,n);p[n]=0;}return p;}
static bool enqueue(QueueHandle_t q,uint32_t sid,uint8_t type,const char *text,uint32_t address=0){
  Signal s{sid,0,type,nullptr,address};if(text){s.text=copyText(text,strlen(text));if(!s.text)return false;}
  if(xQueueSend(q,&s,0)==pdTRUE)return true;free(s.text);return false;
}
static void discardSignals(QueueHandle_t q){Signal s;while(xQueueReceive(q,&s,0)==pdTRUE)free(s.text);}
static bool validSession(cJSON *root){auto id=cJSON_GetObjectItemCaseSensitive(root,"session");return cJSON_IsNumber(id)&&id->valuedouble==double(sessionId.load())&&id->valuedouble>0;}
static uint32_t optionalId(cJSON *root,const char *name){
  auto item=cJSON_GetObjectItemCaseSensitive(root,name);
  if(!cJSON_IsNumber(item)||item->valuedouble<1||item->valuedouble>UINT32_MAX)return 0;
  auto id=uint32_t(item->valuedouble);return double(id)==item->valuedouble?id:0;
}
static uint32_t ipv4Peer(httpd_req_t *request){
  sockaddr_storage peer{};socklen_t length=sizeof(peer);
  if(getpeername(httpd_req_to_sockfd(request),reinterpret_cast<sockaddr *>(&peer),&length)!=0)return 0;
  if(peer.ss_family==AF_INET)return reinterpret_cast<const sockaddr_in *>(&peer)->sin_addr.s_addr;
#if LWIP_IPV6
  if(peer.ss_family==AF_INET6){
    const auto &address=reinterpret_cast<const sockaddr_in6 *>(&peer)->sin6_addr;
    if(IN6_IS_ADDR_V4MAPPED(&address)){uint32_t ipv4;memcpy(&ipv4,&address.s6_addr[12],sizeof(ipv4));return ipv4;}
  }
#endif
  return 0;
}
static cJSON *body(httpd_req_t *r){
  if(r->content_len<2||r->content_len>MAX_SIGNAL)return nullptr;
  auto data=(char*)heap_caps_malloc(r->content_len+1,MALLOC_CAP_SPIRAM);if(!data)return nullptr;
  size_t n=0;while(n<r->content_len){int got=httpd_req_recv(r,data+n,r->content_len-n);if(got<=0){free(data);return nullptr;}n+=got;}
  data[n]=0;auto root=cJSON_ParseWithLength(data,n+1);free(data);if(!cJSON_IsObject(root)){cJSON_Delete(root);return nullptr;}return root;
}
// Chrome hides LAN candidates behind mDNS names. In this local HTTP session the
// TCP peer address identifies the same LAN interface, without requiring DNS/STUN.
static std::string normalizeCandidates(const char *input,const char *clientIp){
  std::string out;const char *p=input;
  while(*p){const char *end=strchr(p,'\n');size_t n=end?size_t(end-p)+1:strlen(p);std::string line(p,n);
    if((line.rfind("a=candidate:",0)==0||line.rfind("candidate:",0)==0)&&line.size()<1024){
      char scratch[1024];memcpy(scratch,line.data(),line.size());scratch[line.size()]=0;char *save=nullptr,*part[8]{};
      for(unsigned i=0;i<8;i++)part[i]=strtok_r(i?nullptr:scratch," \r\n",&save);
      if(part[7]&&part[4]&&!strcasecmp(part[2],"udp")&&!strcmp(part[6],"typ")&&!strcmp(part[7],"host")){
        size_t len=strlen(part[4]);if(*clientIp&&len>6&&!strcasecmp(part[4]+len-6,".local"))line.replace(size_t(part[4]-scratch),len,clientIp);
      }
    }out+=line;p+=n;
  }return out;
}
static bool current(void *context){return uintptr_t(context)==workerSession.load()&&workerSession==sessionId&&active();}
static int onMessage(esp_peer_msg_t *msg,void *context){
  if(!current(context)||!msg||!msg->data||msg->size<=0)return 0;
  if(msg->type!=ESP_PEER_MSG_TYPE_SDP&&msg->type!=ESP_PEER_MSG_TYPE_CANDIDATE)return 0;
  const size_t n=strnlen((const char*)msg->data,size_t(msg->size));
  auto text=copyText((const char*)msg->data,n);if(!text){lastError=ESP_PEER_ERR_NO_MEM;return -1;}
  if(msg->type==ESP_PEER_MSG_TYPE_SDP)webrtc_h264_answer_use_offer_profiles(text,n,&offeredProfiles);
  xSemaphoreTake(signalMutex,portMAX_DELAY);
  if(!current(context)){xSemaphoreGive(signalMutex);free(text);return 0;}
  Signal s{workerSession,++outboundId,uint8_t(msg->type==ESP_PEER_MSG_TYPE_SDP?1:2),text};
  bool ok=xQueueSend(outgoing,&s,0)==pdTRUE;xSemaphoreGive(signalMutex);
  if(!ok){free(text);lastError=ESP_PEER_ERR_OVER_LIMITED;return -1;}return 0;
}
static int onState(esp_peer_state_t next,void *context){
  if(!current(context))return 0;
  if(next==ESP_PEER_STATE_VIDEO_PLI_RECEIVED){
    ++pliRequests;uint32_t now=millis();
    // A decoder repeats PLI while an IDR is still crossing Wi-Fi. Do not turn
    // that feedback into a stream of giant IDRs which prevents any completing.
    if(needKey||forceKey||keyInFlight()||(lastKeySent&&uint32_t(now-lastKeySent.load())<300)||(lastPliAccepted&&uint32_t(now-lastPliAccepted)<300)){++suppressedPli;return 0;}
    lastPliAccepted=now;forceKey=true;needKey=true;return 0;
  }
  state=uint32_t(next);
  if(next==ESP_PEER_STATE_CONNECTED){isConnected=true;forceKey=true;needKey=true;congestion.connected(millis());publishCongestion();Serial.printf("RTC connected session=%lu\n",(unsigned long)workerSession);}
  else if(next==ESP_PEER_STATE_DISCONNECTED||next==ESP_PEER_STATE_CONNECT_FAILED||next==ESP_PEER_STATE_CLOSED){isConnected=false;isActive=false;if(next==ESP_PEER_STATE_CONNECT_FAILED)lastError=ESP_PEER_ERR_FAIL;}
  return 0;
}
static int packetSize(esp_peer_rtp_frame_t *packet,bool *inPlace,void *){if(!packet||!inPlace)return -1;*inPlace=true;packet->encoded_size=packet->orig_size;return 0;}
static uint32_t pacingRate(){uint32_t target=effectiveBitrate.load();return target+target/4;} // wire overhead + bounded IDR headroom
static bool pacePacket(size_t bytes){
  int64_t now=esp_timer_get_time();if(packetDeadlineUs<now-2000)packetDeadlineUs=now;
  int64_t wait=packetDeadlineUs-now;const int64_t began=now;
  // Yield even the final fractional tick. Busy waiting here multiplies across
  // hundreds of packets and starves the lower-priority LCD/controls task.
  while(wait>0){if(!active()||workerSession!=sessionId)return false;vTaskDelay(1);now=esp_timer_get_time();wait=packetDeadlineUs-now;}
  now=esp_timer_get_time();if(now>began)pacedWaitUs+=uint32_t(now-began);
  // IP/UDP + SRTP authentication overhead count toward the paced wire rate.
  packetDeadlineUs=std::max(packetDeadlineUs,now)+int64_t((bytes+38)*8ULL*1000000ULL/pacingRate());
  return active()&&workerSession==sessionId;
}
static int recordTimestamp(esp_peer_rtp_frame_t *packet,void *){
  if(packet&&packet->orig_data&&packet->orig_size>=12&&slot==3){
    const auto p=packet->orig_data;currentFrame.rtpTimestamp=(uint32_t(p[4])<<24)|(uint32_t(p[5])<<16)|(uint32_t(p[6])<<8)|p[7];
  }return 0;
}
static void measured(Timing &timing,uint32_t us){++timing.calls;timing.totalUs+=us;uint32_t high=timing.maxUs;while(high<us&&!timing.maxUs.compare_exchange_weak(high,us)){};}
static void resetTiming(Timing &t){t.calls=0;t.totalUs=0;t.maxUs=0;}
bool mediaPacket(const void *data,size_t bytes){
  if(xTaskGetCurrentTaskHandle()!=rtcTask||!data||bytes<12)return false;auto p=(const uint8_t*)data;
  return (p[0]&0xc0)==0x80&&!(p[1]>=192&&p[1]<=223);
}
bool paceWire(const void *data,size_t bytes){if(!mediaPacket(data,bytes))return true;bool ok=pacePacket(bytes);if(ok)++rtpPackets;return ok;}
RtcPacket::Kind classifyWire(const void *data,size_t bytes){
  auto kind=wireHistory.classify(static_cast<const uint8_t *>(data),bytes,millis(),slot==3);
  if(kind==RtcPacket::Kind::FreshRtx||kind==RtcPacket::Kind::StaleRtx)++rtxAttempted;
  if(kind==RtcPacket::Kind::StaleRtx)++staleRtxDropped;
  return kind;
}
void wireSent(const void *data,size_t bytes,RtcPacket::Kind kind){
  wireHistory.sent(static_cast<const uint8_t *>(data),bytes,millis(),kind);
  if(kind==RtcPacket::Kind::FreshRtx)++rtxSent;
}
void recordAgent(uint32_t us){measured(agentTime,us);}
void recordCrypto(uint32_t us){measured(cryptoTime,us);}
void recordUdp(uint32_t us,bool error,int code){measured(udpTime,us);if(error){++udpErrors;lastUdpErrno=code;forceKey=true;needKey=true;}}
static void closePeer(esp_peer_handle_t &peer){
  if(workerSession==sessionId){isConnected=false;isActive=false;}
  peerResource.close([&](){if(peer){esp_peer_close(peer);peer=nullptr;}if(slot==2)slot=0;workerSession=0;});
}
static void worker(void *){
  esp_peer_handle_t peer=nullptr;esp_peer_default_cfg_t extra{};
  char clientIp[INET_ADDRSTRLEN]{};
  vTaskDelay(pdMS_TO_TICKS(1000));esp_peer_pre_generate_cert();
  for(;;){
    // Close an offer that raced the physical takeover after admission checked
    // the shared lease. Peer/socket lifetime stays entirely on this worker.
    if(isActive&&localControl())stopForLocal();
    Signal s;
    // Peer negotiation and media remain tick-paced. A new offer or stop
    // wakes a peerless worker directly, including during local takeover.
    if(xQueueReceive(incoming,&s,peer?0:portMAX_DELAY)==pdTRUE){
      if(s.session!=sessionId||(s.type!=3&&!active())){free(s.text);continue;}
      if(s.type==1){
        closePeer(peer);workerSession=s.session;sessionFrames=0;isConnected=false;compactKey=true;needKey=true;forceKey=true;state=ESP_PEER_STATE_NEW_CONNECTION;lastError=0;
        if(!peerResource.begin([](){return CaptureMaintenance::uploading()||!active();})){workerSession=0;free(s.text);continue;}
        clientIp[0]=0;if(s.address){in_addr address{s.address};inet_ntop(AF_INET,&address,clientIp,sizeof(clientIp));}
        rtpPackets=0;pacedWaitUs=0;pliRequests=0;suppressedPli=0;keyFrames=0;lastKeySent=0;lastPliAccepted=0;packetDeadlineUs=0;
        congestion.reset(targetBitrate.load(),millis());publishCongestion();
        resetTiming(agentTime);resetTiming(udpTime);resetTiming(cryptoTime);resetTiming(auTime);resetTiming(loopTime);udpErrors=0;lastUdpErrno=0;lastAuUs=0;
        wireHistory.reset();rtxAttempted=0;rtxSent=0;staleRtxDropped=0;
        xSemaphoreTake(signalMutex,portMAX_DELAY);discardSignals(outgoing);outboundId=0;xSemaphoreGive(signalMutex);portENTER_CRITICAL(&historyMux);historyCount=historyHead=0;portEXIT_CRITICAL(&historyMux);
        extra={};extra.agent_recv_timeout=1;extra.max_candidates=4;extra.keep_role=true;extra.alive_binding_retries=3;
        extra.rtp_cfg.send_pool_size=768*1024;extra.rtp_cfg.send_queue_num=640;extra.rtp_cfg.max_resend_count=1;
        extra.twcc_cfg.enable=true;extra.twcc_cfg.send_period=200;extra.twcc_cfg.history_size=256;
        esp_peer_cfg_t cfg{};cfg.role=ESP_PEER_ROLE_CONTROLLED;cfg.ice_trans_policy=ESP_PEER_ICE_TRANS_POLICY_ALL;cfg.video_info={ESP_PEER_VIDEO_CODEC_H264,720,1280,30};
        cfg.ctx=reinterpret_cast<void *>(uintptr_t(s.session));
        cfg.video_dir=ESP_PEER_MEDIA_DIR_SEND_ONLY;cfg.audio_dir=ESP_PEER_MEDIA_DIR_NONE;cfg.no_auto_reconnect=true;cfg.enable_data_channel=false;cfg.extra_cfg=&extra;cfg.extra_size=sizeof(extra);cfg.on_state=onState;cfg.on_msg=onMessage;cfg.on_twcc=onTwcc;cfg.on_remb=onRemb;
        int e=esp_peer_open(&cfg,esp_peer_get_default_impl(),&peer);
        if(!e){esp_peer_rtp_transform_cb_t transform{packetSize,recordTimestamp};e=esp_peer_set_rtp_transformer(peer,ESP_PEER_RTP_TRANSFORM_ROLE_SENDER,&transform,nullptr);}
        if(!e)e=esp_peer_new_connection(peer);
        if(!e){auto normalized=normalizeCandidates(s.text,clientIp);webrtc_h264_offer_profiles_parse(normalized.data(),normalized.size(),&offeredProfiles);esp_peer_msg_t offer{ESP_PEER_MSG_TYPE_SDP,(uint8_t*)normalized.data(),int(normalized.size()+1)};e=esp_peer_send_msg(peer,&offer);}
        if(e){lastError=e;++sendErrors;Serial.printf("RTC open/signal failed %d\n",e);closePeer(peer);}
      }else if(s.type==2&&peer&&workerSession==s.session){auto normalized=normalizeCandidates(s.text,clientIp);esp_peer_msg_t candidate{ESP_PEER_MSG_TYPE_CANDIDATE,(uint8_t*)normalized.data(),int(normalized.size()+1)};int e=esp_peer_send_msg(peer,&candidate);if(e)lastError=e;}
      else if(s.type==3)closePeer(peer);
      free(s.text);
    }
    if(peer&&workerSession==sessionId&&(!active()||uint32_t(millis()-lastSeen.load())>12000)){Serial.println("RTC stopped/heartbeat expired");closePeer(peer);}
    if(peer&&workerSession!=sessionId)closePeer(peer);
    if(peer&&!isConnected&&uint32_t(millis()-openedAt.load())>20000){lastError=ESP_PEER_ERR_FAIL;closePeer(peer);}
    if(peer&&active()){
      int64_t loopAt=esp_timer_get_time();int loopError=esp_peer_main_loop(peer);measured(loopTime,uint32_t(esp_timer_get_time()-loopAt));
      if(loopError&&loopError!=ESP_PEER_ERR_WOULD_BLOCK){lastError=loopError;++sendErrors;closePeer(peer);continue;}
      congestion.step(targetBitrate.load(),millis());publishCongestion();
      int expected=2;if(slot.compare_exchange_strong(expected,3)){
        if(pending.session!=workerSession||!connected()||uint32_t(millis()-pending.captureAt)>200||(needKey&&!pending.key)){++skipped;forceKey=true;needKey=true;}
        else{
          currentFrame={pending.sequence,pending.captureAt,0,0};esp_peer_video_frame_t frame{pending.captureAt,accessUnit,int(pending.length)};
          int64_t auAt=esp_timer_get_time();int e=esp_peer_send_video(peer,&frame);lastAuUs=uint32_t(esp_timer_get_time()-auAt);measured(auTime,lastAuUs.load());if(e){lastError=e;++sendErrors;forceKey=true;needKey=true;}
          else{++sentFrames;if(workerSession==sessionId&&active()){if(pending.key){needKey=false;compactKey=false;lastKeySent=millis();++keyFrames;}currentFrame.sentAt=millis();currentFrame.sendUs=lastAuUs;currentFrame.bytes=pending.length;currentFrame.key=pending.key;portENTER_CRITICAL(&historyMux);history[historyHead]=currentFrame;historyHead=(historyHead+1)%HISTORY;if(historyCount<HISTORY)++historyCount;portEXIT_CRITICAL(&historyMux);++sessionFrames;}}
        }slot=0;
      }
    }else if(slot==2)slot=0;
    if(peer)vTaskDelay(1);
  }
}
// Reuse an answer already produced by the peer worker. Never wait for ICE or
// consume the answer here; normal cursor polling can replay a lost response.
static char *immediateAnswer(uint32_t sid){
  if(xSemaphoreTake(signalMutex,0)!=pdTRUE)return nullptr;
  Signal first{};cJSON *json=nullptr;
  if(xQueuePeek(outgoing,&first,0)==pdTRUE&&first.session==sid&&first.type==1){
    json=cJSON_CreateObject();
    auto messages=cJSON_AddArrayToObject(json,"messages"),item=cJSON_CreateObject();
    if(!json||!messages||!item||!cJSON_AddNumberToObject(json,"session",sid)||!cJSON_AddNumberToObject(item,"id",first.id)||
       !cJSON_AddStringToObject(item,"type","answer")||!cJSON_AddStringToObject(item,"sdp",first.text)||!cJSON_AddItemToArray(messages,item)){
      cJSON_Delete(item);cJSON_Delete(json);json=nullptr;
    }
  }
  xSemaphoreGive(signalMutex);
  char *encoded=json?cJSON_PrintUnformatted(json):nullptr;cJSON_Delete(json);return encoded;
}
static esp_err_t post(httpd_req_t *r){
  if(!auth(r,true))return response(r,"403 Forbidden","{\"message\":\"Reload to authorize video.\"}");
  auto root=body(r);auto t=cJSON_GetObjectItemCaseSensitive(root,"type");if(!cJSON_IsString(t)){cJSON_Delete(root);return response(r,"400 Bad Request","{\"message\":\"Invalid RTC request.\"}");}
  int status=400;const char *message="Invalid RTC request.";uint32_t sid=sessionId;
  uint32_t nonce=optionalId(root,"offerId");
  uint32_t address=(nonce||!strcmp(t->valuestring,"offer"))?ipv4Peer(r):0;
  const bool sameOffer=nonce&&nonce==offerNonce&&address&&address==offerAddress;
  if(!strcmp(t->valuestring,"offer")){
    if(localControl()){cJSON_Delete(root);return response(r,"423 Locked","{\"localTakeover\":true,\"message\":\"Local control. Press RECONNECT to request video.\"}");}
    auto sdp=cJSON_GetObjectItemCaseSensitive(root,"sdp");
    if(cJSON_IsString(sdp)&&strlen(sdp->valuestring)<MAX_SIGNAL-100&&strstr(sdp->valuestring,"m=video")){
      if(sameOffer&&active()){lastSeen=millis();status=202;message="Accepted.";}
      else if(sameOffer){status=409;message="RTC session has expired.";}
      else if((admit&&!admit())||isActive){status=409;message="Close the other video viewer first.";}
      else{
        do{sid=esp_random();}while(!sid||sid==sessionId.load());
        offerNonce=nonce;offerAddress=address;lastCandidateId=lastBootstrapRequest=0;
        sessionId=sid;sessionFrames=0;lastSeen=openedAt=millis();isActive=true;isConnected=false;
        portENTER_CRITICAL(&historyMux);historyCount=historyHead=0;portEXIT_CRITICAL(&historyMux);
        if(enqueue(incoming,sid,1,sdp->valuestring,address)){status=202;message="Accepted.";}else{isActive=false;offerNonce=0;status=503;message="RTC signaling queue busy.";}
        if(localControl()){stopForLocal();cJSON_Delete(root);return response(r,"423 Locked","{\"localTakeover\":true,\"message\":\"Local control. Press RECONNECT to request video.\"}");}
      }
    }
  }else if((validSession(root)||(sameOffer&&!strcmp(t->valuestring,"stop")))&&active()){
    lastSeen=millis();
    if(!strcmp(t->valuestring,"candidate")){
      auto c=cJSON_GetObjectItemCaseSensitive(root,"candidate");uint32_t id=optionalId(root,"id");
      if(cJSON_IsString(c)&&strlen(c->valuestring)<1024){
        bool accepted=(id&&id<=lastCandidateId)||enqueue(incoming,sid,2,c->valuestring);
        if(accepted&&id>lastCandidateId)lastCandidateId=id;
        status=accepted?202:503;message=accepted?"Accepted.":"RTC signaling queue busy.";
      }
    }
    else if(!strcmp(t->valuestring,"firstPicture")&&connected()){
      const uint32_t now=millis(),sent=lastKeySent.load();
      if(!keyInFlight()&&(!lastBootstrapRequest||uint32_t(now-lastBootstrapRequest)>=1200)&&(!sent||uint32_t(now-sent)>=1000)){
        lastBootstrapRequest=now;compactKey=true;needKey=true;forceKey=true;
      }
      status=202;message="Accepted.";
    }else if(!strcmp(t->valuestring,"stop")){
      // Release viewer admission immediately; only the peer task closes UDP/
      // DTLS resources. Queued offers and late callbacks cannot revive it.
      isConnected=false;isActive=false;forceKey=true;needKey=true;
      Signal stop{sid,0,3,nullptr};xQueueSendToFront(incoming,&stop,0);status=202;message="Stopped.";
    }
  }else{status=409;message="RTC session has expired.";}
  bool offerAccepted=status==202&&!strcmp(t->valuestring,"offer");cJSON_Delete(root);
  if(offerAccepted){if(char *answer=immediateAnswer(sid)){auto result=response(r,"202 Accepted",answer);free(answer);return result;}}
  char result[180];snprintf(result,sizeof(result),"{\"session\":%lu,\"message\":\"%s\"}",(unsigned long)sid,message);
  return response(r,status==202?"202 Accepted":status==409?"409 Conflict":status==503?"503 Service Unavailable":"400 Bad Request",result);
}
static esp_err_t get(httpd_req_t *r){
  if(!auth(r,false))return response(r,"403 Forbidden","{}");
  char query[112]{},value[24]{};uint32_t requested=0,after=0,frameAfter=0;bool compact=false,hasFrameCursor=false;
  if(httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK){
    if(httpd_query_key_value(query,"session",value,sizeof(value))==ESP_OK)requested=strtoul(value,nullptr,10);
    if(httpd_query_key_value(query,"after",value,sizeof(value))==ESP_OK)after=strtoul(value,nullptr,10);
    compact=requested&&httpd_query_key_value(query,"compact",value,sizeof(value))==ESP_OK&&!strcmp(value,"1");
    if(httpd_query_key_value(query,"frameAfter",value,sizeof(value))==ESP_OK){hasFrameCursor=true;frameAfter=strtoul(value,nullptr,10);}
  }
  if(requested&&requested!=sessionId)return response(r,"409 Conflict","{\"message\":\"RTC session has expired.\"}");
  if(requested&&requested==sessionId&&active())lastSeen=millis();
  auto root=cJSON_CreateObject();if(!root)return response(r,"503 Service Unavailable","{}");
  cJSON_AddNumberToObject(root,"session",sessionId);cJSON_AddBoolToObject(root,"active",active());cJSON_AddBoolToObject(root,"connected",connected());cJSON_AddBoolToObject(root,"ready",ready());cJSON_AddBoolToObject(root,"localTakeover",localControl());
  cJSON_AddNumberToObject(root,"state",state);cJSON_AddNumberToObject(root,"now",millis());
  const bool current=workerSession.load()==sessionId.load();
  cJSON_AddNumberToObject(root,"sessionSentFrames",current?sessionFrames.load():0);cJSON_AddNumberToObject(root,"error",lastError);
  if(!compact){
  cJSON_AddNumberToObject(root,"width",encodedWidth);cJSON_AddNumberToObject(root,"height",encodedHeight);cJSON_AddNumberToObject(root,"rotate",90);
  cJSON_AddNumberToObject(root,"sentFrames",sentFrames);cJSON_AddNumberToObject(root,"sendErrors",sendErrors);cJSON_AddNumberToObject(root,"skipped",skipped);
  cJSON_AddBoolToObject(root,"keyInFlight",keyInFlight());
  cJSON_AddNumberToObject(root,"pacingBitrate",pacingRate());cJSON_AddNumberToObject(root,"rtpPackets",rtpPackets);cJSON_AddNumberToObject(root,"pacedWaitUs",pacedWaitUs);cJSON_AddNumberToObject(root,"pliRequests",pliRequests);cJSON_AddNumberToObject(root,"suppressedPli",suppressedPli);cJSON_AddNumberToObject(root,"keyFrames",keyFrames);
  cJSON_AddNumberToObject(root,"rtxAttempted",rtxAttempted);cJSON_AddNumberToObject(root,"rtxSent",rtxSent);cJSON_AddNumberToObject(root,"staleRtxDropped",staleRtxDropped);
  cJSON_AddNumberToObject(root,"effectiveBitrate",effectiveBitrate);cJSON_AddNumberToObject(root,"bitrateCeiling",targetBitrate);cJSON_AddNumberToObject(root,"rembBitrate",rembBitrate);cJSON_AddNumberToObject(root,"twccBitrate",twccBitrate);cJSON_AddNumberToObject(root,"lossPermille",lossPermille);cJSON_AddNumberToObject(root,"rembReports",rembReports);cJSON_AddNumberToObject(root,"twccReports",twccReports);cJSON_AddNumberToObject(root,"feedbackAgeMs",feedbackAt?uint32_t(millis()-feedbackAt.load()):0);cJSON_AddNumberToObject(root,"rateCuts",rateCuts);cJSON_AddNumberToObject(root,"rateRises",rateRises);
  auto timing=cJSON_AddObjectToObject(root,"timing");if(!timing){cJSON_Delete(root);return response(r,"503 Service Unavailable","{}");}
  auto addTiming=[&](const char *name,Timing &t){auto o=cJSON_AddObjectToObject(timing,name);uint32_t n=t.calls;cJSON_AddNumberToObject(o,"calls",n);cJSON_AddNumberToObject(o,"totalUs",t.totalUs);cJSON_AddNumberToObject(o,"maxUs",t.maxUs);cJSON_AddNumberToObject(o,"meanUs",n?t.totalUs.load()/n:0);};
  addTiming("agent",agentTime);addTiming("udp",udpTime);addTiming("crypto",cryptoTime);addTiming("au",auTime);addTiming("loop",loopTime);cJSON_AddNumberToObject(timing,"lastAuUs",lastAuUs);cJSON_AddNumberToObject(timing,"udpErrors",udpErrors);cJSON_AddNumberToObject(timing,"lastUdpErrno",lastUdpErrno);
  }
  auto signals=cJSON_AddArrayToObject(root,"messages");if(!signals){cJSON_Delete(root);return response(r,"503 Service Unavailable","{}");}
  Signal s;bool jsonFailed=false;
  // Cursor polling retains signaling until the session ends. A lost HTTP
  // response must never consume the only SDP answer and strand startup.
  if(requested){xSemaphoreTake(signalMutex,portMAX_DELAY);unsigned n=after==outboundId?0:uxQueueMessagesWaiting(outgoing);for(unsigned i=0;i<n;i++)if(xQueueReceive(outgoing,&s,0)==pdTRUE){
    if(s.session==requested){if(s.id>after&&!jsonFailed){
      auto o=cJSON_CreateObject();
      if(!o||!cJSON_AddNumberToObject(o,"id",s.id)||!cJSON_AddStringToObject(o,"type",s.type==1?"answer":"candidate")||
         !cJSON_AddStringToObject(o,s.type==1?"sdp":"candidate",s.text?s.text:"")||!cJSON_AddItemToArray(signals,o)){
        cJSON_Delete(o);jsonFailed=true;
      }
    }xQueueSend(outgoing,&s,0);}else free(s.text);
  }xSemaphoreGive(signalMutex);}
  if(jsonFailed){cJSON_Delete(root);return response(r,"503 Service Unavailable","{}");}
  Frame copy[HISTORY];unsigned count;portENTER_CRITICAL(&historyMux);count=current?historyCount:0;for(unsigned i=0;i<count;i++)copy[i]=history[(historyHead+HISTORY-count+i)%HISTORY];portEXIT_CRITICAL(&historyMux);
  auto frames=cJSON_AddArrayToObject(root,"frames");if(!frames){cJSON_Delete(root);return response(r,"503 Service Unavailable","{}");}
  for(unsigned i=0;i<count;i++){
    if(compact&&hasFrameCursor&&int32_t(copy[i].sequence-frameAfter)<=0)continue;
    auto o=cJSON_CreateObject();
    if(!o||!cJSON_AddNumberToObject(o,"sequence",copy[i].sequence)||!cJSON_AddNumberToObject(o,"captureAt",copy[i].captureAt)||
       !cJSON_AddNumberToObject(o,"rtpTimestamp",copy[i].rtpTimestamp)||
       (!compact&&(!cJSON_AddNumberToObject(o,"sentAt",copy[i].sentAt)||!cJSON_AddNumberToObject(o,"sendUs",copy[i].sendUs)||
       !cJSON_AddNumberToObject(o,"bytes",copy[i].bytes)||!cJSON_AddBoolToObject(o,"key",copy[i].key)))||!cJSON_AddItemToArray(frames,o)){
      cJSON_Delete(o);cJSON_Delete(root);return response(r,"503 Service Unavailable","{}");
    }
  }
  if(!compact){cJSON_AddNumberToObject(root,"sentSequence",count?copy[count-1].sequence:0);cJSON_AddNumberToObject(root,"lastCaptureAt",count?copy[count-1].captureAt:0);cJSON_AddNumberToObject(root,"lastRtpTimestamp",count?copy[count-1].rtpTimestamp:0);}
  char *json=cJSON_PrintUnformatted(root);cJSON_Delete(root);if(!json)return response(r,"503 Service Unavailable","{}");auto e=response(r,"200 OK",json);free(json);return e;
}
void setAdmission(bool (*fn)()){admit=fn;}
void setLocalControlCheck(bool (*fn)()){localControlCheck=fn;}
void stopForLocal(){
  isActive=false;isConnected=false;forceKey=true;needKey=true;
  Signal stop{sessionId.load(),0,3,nullptr};
  if(incoming)xQueueSendToFront(incoming,&stop,0);
}
void setBitrate(uint32_t bitsPerSecond){targetBitrate=std::clamp<uint32_t>(bitsPerSecond,1000000,8000000);}
uint32_t encoderBitrate(uint32_t ceiling){uint32_t cap=RtcRate::bound(ceiling);targetBitrate=cap;uint32_t value=effectiveBitrate.load();while(value>cap&&!effectiveBitrate.compare_exchange_weak(value,cap)){}return std::min<uint32_t>(cap,effectiveBitrate.load());}
bool active(){return isActive&&!localControl();}
bool connected(){return active()&&isConnected;}
uint32_t currentSession(){return sessionId.load();}
bool quiescent(){return peerResource.idle()&&!isActive.load()&&slot.load()==0;}
bool ready(){return connected()&&slot==0;}
bool keyInFlight(){int state=slot.load();return (state==2||state==3)&&pendingIsKey;}
bool startupKeyPending(){return compactKey.load();}
bool forceKeyRequested(){return forceKey.exchange(false);}
bool submit(uint32_t expectedSession,const uint8_t *data,size_t length,bool key,uint32_t captureAt,uint32_t sequence,unsigned width,unsigned height){
  if(expectedSession!=sessionId||!connected()||!data||!length||length>AU_CAP){if(length>AU_CAP){++skipped;forceKey=true;needKey=true;}return false;}
  int expected=0;if(!slot.compare_exchange_strong(expected,1))return false;
  // Claim before the final admission read, just like peerResource.begin().
  // A producer paused before CAS must not start a large AU copy after OTA has
  // already observed peer-close + slot0. The veto performs no SDK/media work.
  if(expectedSession!=sessionId||!connected()||CaptureMaintenance::uploading()){slot=0;return false;}
  pending={expectedSession,captureAt,sequence,length,width,height,key};pendingIsKey=key;memcpy(accessUnit,data,length);encodedWidth=width;encodedHeight=height;
  return MediaQuiesce::publishRtcCopy(slot,[&](){return expectedSession==sessionId&&connected();});
}
bool frameFresh(uint32_t sequence){
  if(!connected())return false;bool fresh=false;portENTER_CRITICAL(&historyMux);for(unsigned i=0;i<historyCount;i++)if(history[i].sequence==sequence&&uint32_t(millis()-history[i].captureAt)<1500){fresh=true;break;}portEXIT_CRITICAL(&historyMux);return fresh;
}
void diagnostics(){if(isActive)Serial.printf("RTC active=%d connected=%d state=%lu frames=%lu errors=%lu skipped=%lu slot=%d\n",int(isActive.load()),int(isConnected.load()),(unsigned long)state.load(),(unsigned long)sentFrames.load(),(unsigned long)sendErrors.load(),(unsigned long)skipped.load(),slot.load());}
void begin(httpd_handle_t server,bool (*authorize)(httpd_req_t *,bool)){
  auth=authorize;incoming=xQueueCreate(12,sizeof(Signal));outgoing=xQueueCreate(8,sizeof(Signal));signalMutex=xSemaphoreCreateMutex();accessUnit=(uint8_t*)heap_caps_malloc(AU_CAP,MALLOC_CAP_SPIRAM);
  ESP_ERROR_CHECK(incoming&&outgoing&&signalMutex&&accessUnit?ESP_OK:ESP_ERR_NO_MEM);
  httpd_uri_t route{};route.uri="/api/rtc";route.method=HTTP_POST;route.handler=post;ESP_ERROR_CHECK(httpd_register_uri_handler(server,&route));route.method=HTTP_GET;route.handler=get;ESP_ERROR_CHECK(httpd_register_uri_handler(server,&route));
  ESP_ERROR_CHECK(xTaskCreatePinnedToCore(worker,"rtc-video",8192,nullptr,1,&rtcTask,1)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
}
}

// Instrument the actual SDK transport boundary. Pacing at lwip_sendto also
// covers cached NACK retransmissions, which bypass the RTP transformer.
extern "C" int __real_agent_send(void *,const uint8_t *,int);
extern "C" int __real_agent_send_high_priority(void *,const uint8_t *,int);
extern "C" int __real_agent_send_to_port(void *,int,const uint8_t *,int);
extern "C" void __real_dtls_srtp_encrypt_rtp_packet(void *,uint8_t *,int,int *);
extern "C" ssize_t __real_lwip_sendto(int,const void *,size_t,int,const struct sockaddr *,socklen_t);
extern "C" int __wrap_agent_send(void *peer,const uint8_t *packet,int bytes){
  if(bytes<=0)return -1;bool media=VideoRtc::mediaPacket(packet,size_t(bytes));int64_t at=esp_timer_get_time();int e=__real_agent_send(peer,packet,bytes);if(media)VideoRtc::recordAgent(uint32_t(esp_timer_get_time()-at));return e;
}
extern "C" int __wrap_agent_send_high_priority(void *peer,const uint8_t *packet,int bytes){
  if(bytes<=0)return -1;bool media=VideoRtc::mediaPacket(packet,size_t(bytes));int64_t at=esp_timer_get_time();int e=__real_agent_send_high_priority(peer,packet,bytes);if(media)VideoRtc::recordAgent(uint32_t(esp_timer_get_time()-at));return e;
}
extern "C" int __wrap_agent_send_to_port(void *peer,int port,const uint8_t *packet,int bytes){
  if(bytes<=0)return -1;bool media=VideoRtc::mediaPacket(packet,size_t(bytes));int64_t at=esp_timer_get_time();int e=__real_agent_send_to_port(peer,port,packet,bytes);if(media)VideoRtc::recordAgent(uint32_t(esp_timer_get_time()-at));return e;
}
extern "C" void __wrap_dtls_srtp_encrypt_rtp_packet(void *peer,uint8_t *packet,int capacity,int *bytes){
  bool media=bytes&&*bytes>0&&VideoRtc::mediaPacket(packet,size_t(*bytes));int64_t at=esp_timer_get_time();__real_dtls_srtp_encrypt_rtp_packet(peer,packet,capacity,bytes);if(media)VideoRtc::recordCrypto(uint32_t(esp_timer_get_time()-at));
}
extern "C" ssize_t __wrap_lwip_sendto(int fd,const void *data,size_t bytes,int flags,const struct sockaddr *address,socklen_t addressLength){
  bool media=VideoRtc::mediaPacket(data,bytes);auto kind=RtcPacket::Kind::Other;
  if(media){
    kind=VideoRtc::classifyWire(data,bytes);
    // The SDK increments its cached packet resend count before reaching this
    // boundary. A successful local discard consumes that retry without pacing
    // stale references ahead of the current picture or provoking send errors.
    if(kind==RtcPacket::Kind::StaleRtx)return ssize_t(bytes);
    if(!VideoRtc::paceWire(data,bytes)){errno=ECANCELED;return -1;}
  }
  int64_t at=esp_timer_get_time();ssize_t sent=__real_lwip_sendto(fd,data,bytes,flags,address,addressLength);int code=errno;
  if(media){VideoRtc::recordUdp(uint32_t(esp_timer_get_time()-at),sent<0,code);if(sent==ssize_t(bytes))VideoRtc::wireSent(data,bytes,kind);}
  errno=code;return sent;
}
