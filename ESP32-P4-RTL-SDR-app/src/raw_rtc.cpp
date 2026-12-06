// SPDX-License-Identifier: GPL-3.0-or-later
// Data-only, host-ICE raw spectrum transport. The browser requests an unordered
// rf-raw channel with maxRetransmits=0. Lost rows never delay newer RF samples.
#include "raw_rtc.h"
#include "raw_spectrum_packet.h"
#include "capture_maintenance.h"
#include "media_quiesce_policy.h"
#include "listen_policy.h"
#include "listen_transport_policy.h"
#include <Arduino.h>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <string>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_peer.h>
#include <esp_peer_default.h>
#include <lwip/sockets.h>
#include <lwip/inet.h>

namespace RawRtc {
// State includes native-speaker diagnostics and up to16 escaped Wi-Fi SSIDs.
// A4KiB scratch buffer silently suppresses status after a full network scan.
// PSRAM keeps this bounded reserve out of the USB/SDIO DMA heap.
constexpr size_t MAX_SIGNAL=16384,ROW_CAPACITY=8192,STATE_CAPACITY=8192;
static_assert(ROW_CAPACITY>=RawSpectrum::Header+4096+(4096-4096/16));
constexpr uint32_t HEARTBEAT_MS=12000,NEGOTIATION_MS=15000;
constexpr char CHANNEL[]="rf-raw";
struct Signal {uint32_t session,id,address;uint8_t type;char *text;};
static QueueHandle_t incoming,outgoing;
static SemaphoreHandle_t signalsMutex;
static bool (*authorize)(httpd_req_t *,bool);
static std::atomic<bool (*)()> admission{nullptr},localCheck{nullptr};
static std::atomic<PacketProvider> packetProvider{nullptr};
static std::atomic<StateProvider> stateProvider{nullptr};
static std::atomic<PacketProvider> listenProvider{nullptr};
static std::atomic<StopCallback> listenStop{nullptr};
static std::atomic<ListenValidityCheck> listenValid{nullptr};
static std::atomic<bool> admitted{false},channelOpen{false},transportOpen{false};
static MediaQuiesce::WorkerResource peerResource;
static std::atomic<uint32_t> sessionId{0},workerSession{0},lastSeen{0},openedAt{0},peerState{0};
static std::atomic<uint32_t> sessionFrames{0},sentPackets{0},sentBytes{0},sendErrors{0},skipped{0},stateMessages{0};
static std::atomic<bool> rowCodec{false};
static std::atomic<unsigned> chunkPayload{RawSpectrum::ChunkPayload};
// Payload/chunk savings count complete rows. Packing time includes any row
// subsequently dropped at SCTP admission and is measured before transmission.
static std::atomic<uint32_t> packedRows{0},literalRows{0},plainBinBytes{0},storedBinBytes{0},chunksSaved{0},lastPackUs{0},maxPackUs{0},packTimeUs{0};
static std::atomic<uint32_t> listenPackets{0},listenBytes{0},listenBlocked{0};
static std::atomic<uint32_t> listenRetryAttempts{0},listenExpired{0},listenCancelled{0},listenDropped{0},listenPendingAt{0},listenPendingGeneration{0},listenMaxPendingMs{0};
static std::atomic<bool> listenPending{false},stateRetryPending{false};
static std::atomic<uint32_t> polls{0},blockedPolls{0},blockedRows{0},blockedState{0},lastDataAgeMs{0},maxDataAgeMs{0};
static std::atomic<uint32_t> lastSequence{0},lastSendAt{0},lastSendUs{0},maxSendUs{0},lastStateAt{0};
static std::atomic<uint32_t> inboundCount{0},matchedInbound{0},pingCount{0},lastInboundAt{0},lastInboundType{0},lastInboundSize{0},lastInboundStream{0},publicChannelId{0},lastHttpSeen{0};
enum CloseReason : uint32_t {None=0,ExplicitStop=1,LocalTakeover=2,HeartbeatExpired=3,NegotiationExpired=4,Replaced=5,LoopError=6,OpenError=7,ChannelClosed=8,PeerClosed=9};
static std::atomic<uint32_t> closeReason{None},closedAt{0},closedHeartbeatAgeMs{0};
static std::atomic<int> lastError{0};
static uint32_t outboundId=0;
static uint16_t channelId=0;
static uint8_t *rowBuffer,*stateBuffer,*listenBuffer;

// A higher-priority HTTP task can publish a timestamp after the worker has
// sampled now. Such a one-tick future timestamp is not an expired lease.
static constexpr uint32_t ageSince(uint32_t now,uint32_t stamp){uint32_t elapsed=now-stamp;return int32_t(elapsed)<0?0:elapsed;}
static_assert(ageSince(100,101)==0&&ageSince(13001,1000)==12001&&ageSince(8,UINT32_MAX-7)==16,"Heartbeat age must tolerate future timestamps and normal millis wrap");
static uint32_t ageOf(const std::atomic<uint32_t> &timestamp){const uint32_t stamp=timestamp.load();return ageSince(millis(),stamp);}
static const char *reasonName(uint32_t reason){switch(reason){case ExplicitStop:return "explicit-stop";case LocalTakeover:return "local-takeover";case HeartbeatExpired:return "heartbeat-expired";case NegotiationExpired:return "negotiation-expired";case Replaced:return "replaced";case LoopError:return "sdk-loop-error";case OpenError:return "sdk-open-error";case ChannelClosed:return "channel-closed";case PeerClosed:return "peer-state-closed";default:return "inactive";}}
static void markClose(CloseReason reason){uint32_t unset=None;if(closeReason.compare_exchange_strong(unset,uint32_t(reason))){uint32_t stamp=lastSeen.load();closedAt=millis();closedHeartbeatAgeMs=ageSince(millis(),stamp);}}

static bool localControl(){auto check=localCheck.load();return CaptureMaintenance::uploading()||(check&&check());}
bool active(){return admitted.load()&&!localControl();}
bool connected(){return active()&&channelOpen.load();}
bool quiescent(){return peerResource.idle()&&!admitted.load();}
uint32_t session(){return sessionId.load();}
static bool current(void *context){uint32_t sid=uint32_t(uintptr_t(context));return sid&&sid==sessionId.load()&&sid==workerSession.load()&&active();}
static esp_err_t response(httpd_req_t *request,const char *status,const char *json){
  httpd_resp_set_status(request,status);httpd_resp_set_type(request,"application/json");httpd_resp_set_hdr(request,"Cache-Control","no-store");return httpd_resp_send(request,json,HTTPD_RESP_USE_STRLEN);
}
static esp_err_t held(httpd_req_t *request){return response(request,"423 Locked","{\"localTakeover\":true,\"message\":\"Local control. Press RECONNECT to request remote viewing.\"}");}
static char *copyText(const char *text,size_t length){
  if(length>MAX_SIGNAL)return nullptr;
  auto copy=static_cast<char *>(heap_caps_malloc(length+1,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  if(copy){memcpy(copy,text,length);copy[length]=0;}return copy;
}
static void discard(QueueHandle_t queue){Signal signal;while(xQueueReceive(queue,&signal,0)==pdTRUE)free(signal.text);}
static bool enqueue(uint32_t sid,uint8_t type,const char *text,uint32_t address=0){
  Signal signal{sid,0,address,type,nullptr};
  if(text){signal.text=copyText(text,strlen(text));if(!signal.text)return false;}
  if(xQueueSend(incoming,&signal,0)==pdTRUE)return true;free(signal.text);return false;
}
static cJSON *body(httpd_req_t *request){
  if(request->content_len<2||request->content_len>MAX_SIGNAL)return nullptr;
  auto bytes=static_cast<char *>(heap_caps_malloc(request->content_len+1,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));if(!bytes)return nullptr;
  size_t at=0;
  while(at<request->content_len){int count=httpd_req_recv(request,bytes+at,request->content_len-at);if(count<=0){free(bytes);return nullptr;}at+=count;}
  bytes[at]=0;const char *end=nullptr;auto root=cJSON_ParseWithLengthOpts(bytes,at+1,&end,true);free(bytes);
  if(!cJSON_IsObject(root)){cJSON_Delete(root);return nullptr;}return root;
}
static bool validSession(cJSON *root){auto item=cJSON_GetObjectItemCaseSensitive(root,"session");return cJSON_IsNumber(item)&&item->valuedouble>0&&item->valuedouble==double(sessionId.load());}
static std::string normalizeCandidates(const char *input,const char *address){
  std::string output;const char *position=input;
  while(*position){const char *end=strchr(position,'\n');size_t length=end?size_t(end-position)+1:strlen(position);std::string line(position,length);
    if((line.rfind("a=candidate:",0)==0||line.rfind("candidate:",0)==0)&&line.size()<1024){
      char scratch[1024];memcpy(scratch,line.data(),line.size());scratch[line.size()]=0;char *save=nullptr,*parts[8]{};
      for(unsigned i=0;i<8;++i)parts[i]=strtok_r(i?nullptr:scratch," \r\n",&save);
      if(parts[7]&&parts[4]&&!strcasecmp(parts[2],"udp")&&!strcmp(parts[6],"typ")&&!strcmp(parts[7],"host")){
        size_t size=strlen(parts[4]);if(size>6&&!strcasecmp(parts[4]+size-6,".local"))line.replace(size_t(parts[4]-scratch),size,address);
      }
    }output+=line;position+=length;
  }return output;
}
static int onMessage(esp_peer_msg_t *message,void *context){
  if(!current(context)||!message||!message->data||message->size<=0)return 0;
  if(message->type!=ESP_PEER_MSG_TYPE_SDP&&message->type!=ESP_PEER_MSG_TYPE_CANDIDATE)return 0;
  size_t size=strnlen(reinterpret_cast<char *>(message->data),size_t(message->size));auto text=copyText(reinterpret_cast<char *>(message->data),size);
  if(!text){lastError=ESP_PEER_ERR_NO_MEM;return -1;}
  xSemaphoreTake(signalsMutex,portMAX_DELAY);
  if(!current(context)){xSemaphoreGive(signalsMutex);free(text);return 0;}
  Signal signal{workerSession.load(),++outboundId,0,uint8_t(message->type==ESP_PEER_MSG_TYPE_SDP?1:2),text};
  bool accepted=xQueueSend(outgoing,&signal,0)==pdTRUE;xSemaphoreGive(signalsMutex);
  if(!accepted){free(text);lastError=ESP_PEER_ERR_OVER_LIMITED;return -1;}return 0;
}
static int onState(esp_peer_state_t next,void *context){
  if(!current(context))return 0;peerState=uint32_t(next);
  if(next==ESP_PEER_STATE_CONNECTED)transportOpen=true;
  else if(next==ESP_PEER_STATE_CONNECT_FAILED||next==ESP_PEER_STATE_DISCONNECTED||next==ESP_PEER_STATE_CLOSED||next==ESP_PEER_STATE_DATA_CHANNEL_DISCONNECTED){
    markClose(PeerClosed);channelOpen=false;transportOpen=false;admitted=false;if(next==ESP_PEER_STATE_CONNECT_FAILED)lastError=ESP_PEER_ERR_FAIL;
  }return 0;
}
static int onChannelOpen(esp_peer_data_channel_info_t *channel,void *context){
  if(!current(context)||!channel||!channel->label||strcmp(channel->label,CHANNEL))return 0;
  channelId=channel->stream_id;publicChannelId=channelId;channelOpen=true;lastSeen=millis();lastStateAt=0;
  Serial.printf("RAW RTC: channel open session=%lu stream=%u\n",(unsigned long)workerSession.load(),unsigned(channelId));return 0;
}
static int onChannelClose(esp_peer_data_channel_info_t *channel,void *context){
  if(current(context)&&channel&&channelOpen&&channel->stream_id==channelId){markClose(ChannelClosed);channelOpen=false;admitted=false;}return 0;
}
static int onData(esp_peer_data_frame_t *data,void *context){
  if(!current(context)||!data)return 0;
  ++inboundCount;lastInboundAt=millis();lastInboundType=uint32_t(data->type);lastInboundSize=std::max(data->size,0);lastInboundStream=data->stream_id;
  if(channelOpen&&data->stream_id==channelId&&data->size>0&&data->data&&(data->type==ESP_PEER_DATA_CHANNEL_STRING||data->type==ESP_PEER_DATA_CHANNEL_DATA)){
    ++matchedInbound;lastSeen=millis();
    if((data->size==4||(data->size==5&&data->data[4]==0))&&!memcmp(data->data,"ping",4))++pingCount;
  }
  return 0;
}
static void closePeer(esp_peer_handle_t &peer,uint32_t sid,CloseReason reason){
  if(auto stop=listenStop.load())stop(sid);
  if(sid==sessionId.load()){markClose(reason);channelOpen=false;transportOpen=false;admitted=false;}
  peerResource.close([&](){
    if(peer){Serial.printf("RAW RTC: closing session=%lu reason=%s heartbeatAge=%lu inbound=%lu matched=%lu pings=%lu lastType=%lu lastSize=%lu lastStream=%lu channel=%u\n",(unsigned long)sid,reasonName(sid==sessionId.load()?closeReason.load():uint32_t(reason)),(unsigned long)ageSince(millis(),lastSeen.load()),(unsigned long)inboundCount.load(),(unsigned long)matchedInbound.load(),(unsigned long)pingCount.load(),(unsigned long)lastInboundType.load(),(unsigned long)lastInboundSize.load(),(unsigned long)lastInboundStream.load(),unsigned(channelId));esp_peer_close(peer);peer=nullptr;}
    workerSession=0;
  });
}
void stopForLocal(){
  if(auto stop=listenStop.load())stop(sessionId.load());
  markClose(localControl()?LocalTakeover:ExplicitStop);admitted=false;channelOpen=false;transportOpen=false;
  if(incoming){Signal stop{sessionId.load(),0,0,3,nullptr};xQueueSendToFront(incoming,&stop,0);}
}
static void put16(uint8_t *to,uint16_t value){to[0]=uint8_t(value);to[1]=uint8_t(value>>8);}
static void put32(uint8_t *to,uint32_t value){put16(to,uint16_t(value));put16(to+2,uint16_t(value>>16));}
static void worker(void *){
  esp_peer_handle_t peer=nullptr;uint32_t owned=0,cursor=UINT32_MAX,listenCursor=UINT32_MAX,polledAt=0;char address[INET_ADDRSTRLEN]{};
  ListenTransport::Pending pending;
  auto publishPending=[&](){
    listenPendingAt=pending.loadedAt;listenPendingGeneration=pending.generation;listenPending=pending.present();
    if(pending.present())listenMaxPendingMs=std::max(listenMaxPendingMs.load(),ListenTransport::age(millis(),pending.loadedAt));
  };
  auto checkPending=[&](){
    if(!pending.present()){
      if(pending.carryFlags){auto valid=listenValid.load();if(!peer||!connected()||owned!=sessionId.load()||!valid||!valid(pending.carrySession,pending.carryGeneration))pending.cancel();}
      return ListenTransport::Action::Empty;
    }
    auto valid=listenValid.load();const bool current=peer&&connected()&&owned==sessionId.load()&&valid&&valid(pending.session,pending.generation);
    const uint32_t now=millis();if(pending.session==sessionId.load())listenMaxPendingMs=std::max(listenMaxPendingMs.load(),ListenTransport::age(now,pending.loadedAt));
    const auto action=pending.action(now,sessionId.load(),current);
    if(action==ListenTransport::Action::Cancelled){if(pending.session==sessionId.load())++listenCancelled;pending.cancel();}
    else if(action==ListenTransport::Action::Expired){++listenExpired;++listenDropped;pending.lost();}
    publishPending();return action;
  };
  esp_peer_default_cfg_t extra{};
  for(;;){
    if(admitted&&localControl())stopForLocal();
    Signal signal;
    // All offers and explicit stops enter this queue. With no peer, there
    // are no SCTP timers, heartbeats or I/Q retries to service.
    if(xQueueReceive(incoming,&signal,peer?0:portMAX_DELAY)==pdTRUE){
      if(signal.session!=sessionId.load()||(signal.type!=3&&!active())){free(signal.text);continue;}
      if(signal.type==1){
        closePeer(peer,owned,Replaced);pending.cancel();publishPending();owned=signal.session;workerSession=owned;cursor=listenCursor=UINT32_MAX;polledAt=0;channelOpen=false;transportOpen=false;
        if(!peerResource.begin([](){return CaptureMaintenance::uploading()||!active();})){workerSession=0;free(signal.text);continue;}
        in_addr remote{signal.address};inet_ntop(AF_INET,&remote,address,sizeof(address));
        extra={};extra.agent_recv_timeout=1;extra.max_candidates=4;extra.keep_role=true;extra.alive_binding_retries=3;
        extra.data_ch_cfg.cache_timeout=80;extra.data_ch_cfg.send_cache_size=32768;extra.data_ch_cfg.recv_cache_size=8192;
        esp_peer_cfg_t config{};config.role=ESP_PEER_ROLE_CONTROLLED;config.ice_trans_policy=ESP_PEER_ICE_TRANS_POLICY_ALL;
        config.audio_dir=ESP_PEER_MEDIA_DIR_NONE;config.video_dir=ESP_PEER_MEDIA_DIR_NONE;config.no_auto_reconnect=true;
        config.enable_data_channel=true;config.manual_ch_create=true;config.extra_cfg=&extra;config.extra_size=sizeof(extra);config.ctx=reinterpret_cast<void *>(uintptr_t(owned));
        config.on_msg=onMessage;config.on_state=onState;config.on_channel_open=onChannelOpen;config.on_channel_close=onChannelClose;config.on_data=onData;
        int error=esp_peer_open(&config,esp_peer_get_default_impl(),&peer);
        if(!error)error=esp_peer_new_connection(peer);
        if(!error){auto normalized=normalizeCandidates(signal.text,address);esp_peer_msg_t offer{ESP_PEER_MSG_TYPE_SDP,reinterpret_cast<uint8_t *>(normalized.data()),int(normalized.size()+1)};error=esp_peer_send_msg(peer,&offer);}
        if(error){lastError=error;++sendErrors;closePeer(peer,owned,OpenError);}
      }else if(signal.type==2&&peer&&owned==signal.session){
        auto normalized=normalizeCandidates(signal.text,address);esp_peer_msg_t candidate{ESP_PEER_MSG_TYPE_CANDIDATE,reinterpret_cast<uint8_t *>(normalized.data()),int(normalized.size()+1)};
        int error=esp_peer_send_msg(peer,&candidate);if(error)lastError=error;
      }else if(signal.type==3&&owned==signal.session)closePeer(peer,owned,ExplicitStop);
      free(signal.text);
    }
    if(peer){
      if(owned!=sessionId.load())closePeer(peer,owned,Replaced);
      else if(!active())closePeer(peer,owned,localControl()?LocalTakeover:ExplicitStop);
      else if(ageOf(lastSeen)>HEARTBEAT_MS)closePeer(peer,owned,HeartbeatExpired);
      else if(!channelOpen&&ageOf(openedAt)>NEGOTIATION_MS)closePeer(peer,owned,NegotiationExpired);
    }
    checkPending();
    if(peer&&owned==sessionId.load()&&active()){
      ++polls;int error=esp_peer_main_loop(peer);
      if(error==ESP_PEER_ERR_WOULD_BLOCK)++blockedPolls;
      else if(error){lastError=error;++sendErrors;closePeer(peer,owned,LoopError);}
      if(peer&&connected()&&owned==sessionId.load()){
        bool spectrumBlocked=error==ESP_PEER_ERR_WOULD_BLOCK;
        const uint32_t now=millis();auto copyState=stateProvider.load();
        if(copyState&&(!lastStateAt||ageSince(now,lastStateAt.load())>=(stateRetryPending?ListenTransport::StateRetryMs:ListenTransport::StateIntervalMs))){
          size_t size=copyState(stateBuffer,STATE_CAPACITY);
          bool retryState=false;
          if(size&&size<STATE_CAPACITY&&active()&&owned==sessionId.load()){
            esp_peer_data_frame_t frame{ESP_PEER_DATA_CHANNEL_STRING,channelId,stateBuffer,int(size)};
            int error=esp_peer_send_data(peer,&frame);
            if(error==ESP_PEER_ERR_WOULD_BLOCK){++blockedState;spectrumBlocked=true;retryState=true;}
            else if(error){lastError=error;++sendErrors;}
            else if(active()&&owned==sessionId.load())++stateMessages;
          }if(active()&&owned==sessionId.load()){stateRetryPending=retryState;lastStateAt=millis();}
        }
        auto copyPacket=packetProvider.load();
        if(copyPacket&&connected()&&uint32_t(millis()-polledAt)>=8){
          polledAt=millis();uint8_t *source=rowBuffer+RawSpectrum::ChunkHeader;
          size_t size=copyPacket(source,ROW_CAPACITY,cursor);
          if(size>ROW_CAPACITY){++skipped;lastError=ESP_PEER_ERR_OVER_LIMITED;size=0;}
          if(size){
            const uint32_t rowStarted=millis();const int64_t sendAt=esp_timer_get_time();
            const bool packed=rowCodec.load();auto row=RawSpectrum::prepare(source,ROW_CAPACITY,size,packed);
            if(packed&&owned==sessionId.load()){uint32_t us=uint32_t(esp_timer_get_time()-sendAt);lastPackUs=us;packTimeUs+=us;maxPackUs=std::max(maxPackUs.load(),us);}
            const size_t payload=chunkPayload.load();const unsigned count=RawSpectrum::chunks(row.size,payload);bool complete=count>0;
            uint32_t captureAt=0;if(complete)memcpy(&captureAt,row.data+52,sizeof(captureAt));
            for(unsigned index=0;index<count;++index){
              if(!connected()||owned!=sessionId.load()||uint32_t(millis()-rowStarted)>100){complete=false;break;}
              size_t length;uint8_t *chunk=RawSpectrum::chunk(row,cursor,index,length,payload);
              esp_peer_data_frame_t frame{ESP_PEER_DATA_CHANNEL_DATA,channelId,chunk,int(length)};
              int error=esp_peer_send_data(peer,&frame);
              if(error){if(error==ESP_PEER_ERR_WOULD_BLOCK){++blockedRows;spectrumBlocked=true;}else{lastError=error;++sendErrors;}complete=false;break;}
              if(active()&&owned==sessionId.load()){++sentPackets;sentBytes+=length;}
              if(index+1<count)vTaskDelay(1);
            }
            uint32_t duration=uint32_t(esp_timer_get_time()-sendAt);lastSendUs=duration;maxSendUs=std::max(maxSendUs.load(),duration);
            if(complete&&connected()&&owned==sessionId.load()){
              ++sessionFrames;lastSequence=cursor;lastSendAt=millis();
              plainBinBytes+=row.rawSize-RawSpectrum::Header;storedBinBytes+=row.size-RawSpectrum::Header;
              if(row.size<row.rawSize)++packedRows;else ++literalRows;
              chunksSaved+=RawSpectrum::chunks(row.rawSize)-count;
              uint32_t age=ageSince(millis(),captureAt);lastDataAgeMs=age;maxDataAgeMs=std::max(maxDataAgeMs.load(),age);
            }else ++skipped;
          }
        }
        // Spectrum always runs first. A row's paced chunks can occupy more
        // than one 7ms I/Q period, so drain a bounded 21ms audio slice rather
        // than imposing a one-packet/loop throughput ceiling. One fresh packet
        // may survive SDK backpressure for60ms; there is no additional queue.
        auto copyListen=listenProvider.load();
        if(copyListen&&!spectrumBlocked&&connected()&&owned==sessionId.load()){
          bool pumped=false;
          for(unsigned packet=0;packet<ListenTransport::MaxBatch&&connected()&&owned==sessionId.load();++packet){
            if(!pending.present()){
              const size_t size=copyListen(listenBuffer,ListenPolicy::Packet,listenCursor);
              if(size<ListenPolicy::Header||size>ListenPolicy::Packet||!connected()||owned!=sessionId.load())break;
              uint32_t generation=0,flags=0;memcpy(&generation,listenBuffer+8,4);memcpy(&flags,listenBuffer+28,4);
              pending.load(size,owned,generation,flags,millis());put32(listenBuffer+28,pending.flags);publishPending();
            }
            if(checkPending()!=ListenTransport::Action::Send)continue;
            // Service incoming SCTP acknowledgements after the paced row.
            // One drain per batch avoids another blocking receive per 7ms
            // audio message while keeping expired TSNs from gating fresh IQ.
            if(!pumped){
              pumped=true;
              ++polls;const int polled=esp_peer_main_loop(peer);
              if(polled==ESP_PEER_ERR_WOULD_BLOCK){++blockedPolls;break;}
              if(polled){lastError=polled;++sendErrors;closePeer(peer,owned,LoopError);break;}
            }
            if(checkPending()!=ListenTransport::Action::Send)continue;
            if(pending.attempt())++listenRetryAttempts;
            esp_peer_data_frame_t frame{ESP_PEER_DATA_CHANNEL_DATA,channelId,listenBuffer,int(pending.bytes)};
            const int error=esp_peer_send_data(peer,&frame);
            if(!active()||owned!=sessionId.load()){pending.cancel();publishPending();break;}
            if(error==ESP_PEER_ERR_WOULD_BLOCK){++listenBlocked;break;}
            else if(error){pending.lost();publishPending();++listenDropped;lastError=error;++sendErrors;break;}
            else{if(active()&&owned==sessionId.load()){++listenPackets;listenBytes+=pending.bytes;}pending.accepted();publishPending();}
          }
        }
      }
    }checkPending();if(peer)vTaskDelay(1);
  }
}
static esp_err_t post(httpd_req_t *request){
  if(!authorize(request,true))return response(request,"403 Forbidden","{\"message\":\"Reload to authorize remote viewing.\"}");
  auto root=body(request);auto type=cJSON_GetObjectItemCaseSensitive(root,"type");
  if(!cJSON_IsString(type)){cJSON_Delete(root);return response(request,"400 Bad Request","{\"message\":\"Invalid raw RTC request.\"}");}
  int status=400;const char *message="Invalid raw RTC request.";uint32_t sid=sessionId.load();
  if(!strcmp(type->valuestring,"offer")){
    if(localControl()){cJSON_Delete(root);return held(request);}
    auto sdp=cJSON_GetObjectItemCaseSensitive(root,"sdp");
    if(cJSON_IsString(sdp)&&strlen(sdp->valuestring)<MAX_SIGNAL-100&&strstr(sdp->valuestring,"m=application")&&!strstr(sdp->valuestring,"m=audio")&&!strstr(sdp->valuestring,"m=video")){
      auto admit=admission.load();
      if((admit&&!admit())||active()){status=409;message="Close the other RTC/video viewer first.";}
      else{
        sockaddr_in remote{};socklen_t length=sizeof(remote);getpeername(httpd_req_to_sockfd(request),reinterpret_cast<sockaddr *>(&remote),&length);
        do{sid=esp_random();}while(!sid||sid==sessionId.load());
        auto codec=cJSON_GetObjectItemCaseSensitive(root,"rowCodec");rowCodec=cJSON_IsNumber(codec)&&codec->valuedouble==1.0;
        auto chunk=cJSON_GetObjectItemCaseSensitive(root,"chunkPayload");
        chunkPayload=RawSpectrum::selectPayload(rowCodec.load(),cJSON_IsNumber(chunk)?chunk->valuedouble:0);
        packedRows=literalRows=plainBinBytes=storedBinBytes=chunksSaved=lastPackUs=maxPackUs=packTimeUs=0;
        sessionId=sid;lastSeen=openedAt=millis();channelOpen=false;transportOpen=false;admitted=true;peerState=ESP_PEER_STATE_NEW_CONNECTION;
        sessionFrames=sentPackets=sentBytes=sendErrors=skipped=stateMessages=0;lastSequence=lastSendAt=lastSendUs=maxSendUs=lastStateAt=0;lastError=0;
        listenPackets=listenBytes=listenBlocked=0;
        listenRetryAttempts=listenExpired=listenCancelled=listenDropped=listenPendingAt=listenPendingGeneration=listenMaxPendingMs=0;listenPending=false;stateRetryPending=false;
        polls=blockedPolls=blockedRows=blockedState=lastDataAgeMs=maxDataAgeMs=0;
        inboundCount=matchedInbound=pingCount=lastInboundAt=lastInboundType=lastInboundSize=lastInboundStream=publicChannelId=0;lastHttpSeen=millis();closeReason=None;closedAt=closedHeartbeatAgeMs=0;
        xSemaphoreTake(signalsMutex,portMAX_DELAY);discard(outgoing);outboundId=0;xSemaphoreGive(signalsMutex);
        if(enqueue(sid,1,sdp->valuestring,remote.sin_addr.s_addr)){status=202;message="Accepted.";}else{admitted=false;status=503;message="Raw RTC signaling is busy.";}
        if(localControl()){stopForLocal();cJSON_Delete(root);return held(request);}
      }
    }
  }else if(validSession(root)&&!strcmp(type->valuestring,"stop")){
    stopForLocal();status=202;message="Stopped.";
  }else if(localControl()){cJSON_Delete(root);return held(request);}
  else if(validSession(root)&&active()){
    lastSeen=millis();lastHttpSeen=millis();
    if(!strcmp(type->valuestring,"candidate")){auto candidate=cJSON_GetObjectItemCaseSensitive(root,"candidate");if(cJSON_IsString(candidate)&&strlen(candidate->valuestring)<1024){status=enqueue(sid,2,candidate->valuestring)?202:503;message=status==202?"Accepted.":"Raw RTC signaling is busy.";}}
  }else{status=409;message="Raw RTC session has expired.";}
  cJSON_Delete(root);char json[192];snprintf(json,sizeof(json),"{\"session\":%lu,\"rowCodec\":%d,\"chunkPayload\":%u,\"message\":\"%s\"}",(unsigned long)sid,rowCodec.load()?1:0,chunkPayload.load(),message);
  return response(request,status==202?"202 Accepted":status==409?"409 Conflict":status==503?"503 Service Unavailable":"400 Bad Request",json);
}
static esp_err_t get(httpd_req_t *request){
  if(!authorize(request,false))return response(request,"403 Forbidden","{}");
  char query[96]{},value[24]{};uint32_t requested=0,after=0;
  if(httpd_req_get_url_query_str(request,query,sizeof(query))==ESP_OK){if(httpd_query_key_value(query,"session",value,sizeof(value))==ESP_OK)requested=strtoul(value,nullptr,10);if(httpd_query_key_value(query,"after",value,sizeof(value))==ESP_OK)after=strtoul(value,nullptr,10);}
  if(requested&&requested!=sessionId.load())return response(request,"409 Conflict","{\"message\":\"Raw RTC session has expired.\"}");
  if(requested&&active()){lastSeen=millis();lastHttpSeen=millis();}
  auto root=cJSON_CreateObject();if(!root)return response(request,"503 Service Unavailable","{}");
  bool ok=true;
  #define NUMBER(key,val) ok=bool(cJSON_AddNumberToObject(root,key,double(val)))&&ok
  #define BOOLEAN(key,val) ok=bool(cJSON_AddBoolToObject(root,key,bool(val)))&&ok
  NUMBER("session",sessionId.load());BOOLEAN("active",active());BOOLEAN("connected",connected());BOOLEAN("ready",connected());BOOLEAN("transportConnected",transportOpen.load());BOOLEAN("localTakeover",localControl());
  NUMBER("state",peerState.load());NUMBER("now",millis());NUMBER("sessionSentFrames",sessionFrames.load());NUMBER("sentPackets",sentPackets.load());NUMBER("sentBytes",sentBytes.load());NUMBER("sendErrors",sendErrors.load());NUMBER("skipped",skipped.load());NUMBER("stateMessages",stateMessages.load());NUMBER("lastSequence",lastSequence.load());NUMBER("lastSendAt",lastSendAt.load());NUMBER("sendUs",lastSendUs.load());NUMBER("maxSendUs",maxSendUs.load());NUMBER("error",lastError.load());
  NUMBER("polls",polls.load());NUMBER("blockedPolls",blockedPolls.load());NUMBER("blockedRows",blockedRows.load());NUMBER("blockedState",blockedState.load());NUMBER("lastDataAgeMs",lastDataAgeMs.load());NUMBER("maxDataAgeMs",maxDataAgeMs.load());
  NUMBER("rowCodec",rowCodec.load()?1:0);NUMBER("chunkPayload",chunkPayload.load());NUMBER("packedRows",packedRows.load());NUMBER("literalRows",literalRows.load());NUMBER("plainBinBytes",plainBinBytes.load());NUMBER("storedBinBytes",storedBinBytes.load());NUMBER("chunksSaved",chunksSaved.load());NUMBER("lastPackUs",lastPackUs.load());NUMBER("maxPackUs",maxPackUs.load());NUMBER("packTimeUs",packTimeUs.load());
  NUMBER("listenPackets",listenPackets.load());NUMBER("listenBytes",listenBytes.load());NUMBER("listenBlocked",listenBlocked.load());
  NUMBER("listenRetryAttempts",listenRetryAttempts.load());NUMBER("listenExpired",listenExpired.load());NUMBER("listenCancelled",listenCancelled.load());NUMBER("listenDropped",listenDropped.load());BOOLEAN("listenPending",listenPending.load());NUMBER("listenPendingAgeMs",listenPending?ageOf(listenPendingAt):0);NUMBER("listenPendingGeneration",listenPendingGeneration.load());NUMBER("listenMaxPendingMs",listenMaxPendingMs.load());BOOLEAN("stateRetryPending",stateRetryPending.load());
  NUMBER("closeReasonCode",closeReason.load());NUMBER("closedAt",closedAt.load());NUMBER("closedHeartbeatAgeMs",closedHeartbeatAgeMs.load());NUMBER("lastSeen",lastSeen.load());NUMBER("heartbeatAgeMs",ageSince(millis(),lastSeen.load()));NUMBER("lastHttpSeen",lastHttpSeen.load());NUMBER("inboundCount",inboundCount.load());NUMBER("matchedInbound",matchedInbound.load());NUMBER("pingCount",pingCount.load());NUMBER("lastInboundAt",lastInboundAt.load());NUMBER("lastInboundType",lastInboundType.load());NUMBER("lastInboundSize",lastInboundSize.load());NUMBER("lastInboundStream",lastInboundStream.load());NUMBER("channelId",publicChannelId.load());
  ok=bool(cJSON_AddStringToObject(root,"closeReason",reasonName(closeReason.load())))&&ok;
  #undef NUMBER
  #undef BOOLEAN
  auto messages=cJSON_AddArrayToObject(root,"messages");if(!messages)ok=false;
  uint32_t cursor=0;
  if(requested&&ok){
    xSemaphoreTake(signalsMutex,portMAX_DELAY);Signal signal;unsigned count=uxQueueMessagesWaiting(outgoing);
    for(unsigned i=0;i<count;++i)if(xQueueReceive(outgoing,&signal,0)==pdTRUE){
      if(signal.session==requested){
        cursor=std::max(cursor,signal.id);
        if(signal.id>after&&ok){
          auto item=cJSON_CreateObject();
          if(!item||!cJSON_AddNumberToObject(item,"id",signal.id)||!cJSON_AddStringToObject(item,"type",signal.type==1?"answer":"candidate")||!cJSON_AddStringToObject(item,signal.type==1?"sdp":"candidate",signal.text?signal.text:"")||!cJSON_AddItemToArray(messages,item)){cJSON_Delete(item);ok=false;}
        }xQueueSend(outgoing,&signal,0);
      }else free(signal.text);
    }xSemaphoreGive(signalsMutex);
  }
  if(!cJSON_AddNumberToObject(root,"cursor",cursor))ok=false;
  char *json=ok?cJSON_PrintUnformatted(root):nullptr;cJSON_Delete(root);if(!json)return response(request,"503 Service Unavailable","{}");auto error=response(request,"200 OK",json);free(json);return error;
}
void setAdmission(bool (*callback)()){admission=callback;}
void setLocalControlCheck(bool (*callback)()){localCheck=callback;}
void setPacketProvider(PacketProvider callback){packetProvider=callback;}
void setStateProvider(StateProvider callback){stateProvider=callback;}
void setListenProvider(PacketProvider callback,StopCallback stop){listenProvider=callback;listenStop=stop;}
void setListenValidityCheck(ListenValidityCheck callback){listenValid=callback;}
void begin(httpd_handle_t server,bool (*auth)(httpd_req_t *,bool)){
  authorize=auth;incoming=xQueueCreate(12,sizeof(Signal));outgoing=xQueueCreate(8,sizeof(Signal));signalsMutex=xSemaphoreCreateMutex();
  rowBuffer=static_cast<uint8_t *>(heap_caps_malloc(RawSpectrum::ChunkHeader+ROW_CAPACITY,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));stateBuffer=static_cast<uint8_t *>(heap_caps_malloc(STATE_CAPACITY,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  listenBuffer=static_cast<uint8_t *>(heap_caps_malloc(ListenPolicy::Packet,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  ESP_ERROR_CHECK(incoming&&outgoing&&signalsMutex&&rowBuffer&&stateBuffer&&listenBuffer?ESP_OK:ESP_ERR_NO_MEM);
  httpd_uri_t route{};route.uri="/api/raw-rtc";route.method=HTTP_POST;route.handler=post;ESP_ERROR_CHECK(httpd_register_uri_handler(server,&route));route.method=HTTP_GET;route.handler=get;ESP_ERROR_CHECK(httpd_register_uri_handler(server,&route));
  ESP_ERROR_CHECK(xTaskCreatePinnedToCore(worker,"rtc-raw",8192,nullptr,1,nullptr,1)==pdPASS?ESP_OK:ESP_ERR_NO_MEM);
}
}
