// SPDX-License-Identifier: GPL-3.0-or-later
#include "ota_update.h"
#include "ota_policy.h"
#include <Arduino.h>
#include <Preferences.h>
#include <cJSON.h>
#include <esp_ota_ops.h>
#include <esp_app_desc.h>
#include <esp_app_format.h>
#include <esp_image_format.h>
#include <esp_chip_info.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <mbedtls/sha256.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cctype>

#if !CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
#error "OTA requires a rollback-enabled bootloader and application SDK"
#endif

// Arduino otherwise confirms a pending image before setup/our health checks.
extern "C" bool verifyRollbackLater(void) { return true; }

namespace OtaUpdate {
namespace {
// Deliberately referenced by status/validation so the linker retains it. This
// compatibility stamp is not a signature: same-origin + session token protect
// the local update UI; firmware authenticity still depends on its publisher.
constexpr char ReleaseTag[]="RF_SCOPE_WAVESHARE_P4_LCD5_OTA_PROTOCOL_1";
enum class Phase {Idle,Armed,Receiving,Validating,Ready,Rebooting,Cancelled,Error};
struct Journal { uint32_t magic,protocol,address,size;char sha256[65]; };
constexpr uint32_t JournalMagic=0x52464f54;
constexpr uint64_t PreparationDeadlineUs=20000000;
const esp_partition_t *running=nullptr,*target=nullptr;
SemaphoreHandle_t mutex=nullptr;
bool (*authorizeRequest)(httpd_req_t*,bool)=nullptr;
Hooks callbacks;
Phase phase=Phase::Idle;
std::atomic<bool> held{false},pending{false};
std::atomic<bool> preparing{false},preparationExpired{false},preparationGuardHealthy{false};
std::atomic<bool> progressGuardHealthy{false};
OtaPolicy::ProgressLease progressLease;
bool layoutSafe=false,baselineHealthy=false,recovered=false,apRequested=false;
uint32_t total=0,committed=0,lastActivity=0,bootAt=0;
std::atomic<uint32_t> healthyAt{0};
std::atomic<uint32_t> lastHealthBits{0},lastHealthAt{0},healthResets{0},lastResetBits{0};
uint32_t confirmAttemptAt=0,confirmAttempts=0;
esp_err_t confirmResult=ESP_OK;
uint8_t *buffer=nullptr;
esp_ota_handle_t writer=0;
esp_timer_handle_t deadlineTimer=nullptr,rebootTimer=nullptr,prepareTimer=nullptr,progressTimer=nullptr;
const char *maintenanceFailure="Receiver could not enter maintenance. Retry shortly.";
char session[33]{},expectedHash[65]{},message[192]="Select an RF Scope application .bin.";
esp_app_desc_t candidate{};

const char *phaseName(){switch(phase){case Phase::Idle:return "idle";case Phase::Armed:return "armed";case Phase::Receiving:return "receiving";case Phase::Validating:return "validating";case Phase::Ready:return "ready";case Phase::Rebooting:return "rebooting";case Phase::Cancelled:return "cancelled";default:return "error";}}
bool active(){return phase==Phase::Armed||phase==Phase::Receiving||phase==Phase::Validating||phase==Phase::Ready;}
void say(const char *s){strlcpy(message,s,sizeof(message));}
void digestHex(const uint8_t *data,size_t size,char out[65]){uint8_t sum[32];mbedtls_sha256(data,size,sum,0);for(unsigned i=0;i<32;++i)sprintf(out+2*i,"%02x",sum[i]);out[64]=0;}
void stopProgressGuard(){
  progressLease.stop();
  if(progressTimer){const auto error=esp_timer_stop(progressTimer);if(error!=ESP_OK&&error!=ESP_ERR_INVALID_STATE)progressGuardHealthy.store(false);}
}
void noteProgress(){lastActivity=millis();progressLease.feed(lastActivity);}
bool armProgressGuard(){
  if(!progressTimer||!progressGuardHealthy.load())return false;
  noteProgress();
  if(esp_timer_start_periodic(progressTimer,1000000)!=ESP_OK){progressLease.stop();progressGuardHealthy.store(false);return false;}
  return true;
}
void progressTimeout(void*){
  // This never takes the OTA mutex, frees the HTTP owner's buffers/handle or
  // resumes capture. It can recover even if that owner is blocked in flash or
  // lwIP. Before explicit commit the verified baseline remains selected.
  const uint32_t observed=progressLease.snapshot();
  if(progressLease.claimExpired(observed,millis(),IdleTimeoutMs)){progressGuardHealthy.store(false);esp_restart();}
}
void release(){stopProgressGuard();if(writer){esp_ota_abort(writer);writer=0;}if(buffer){heap_caps_free(buffer);buffer=nullptr;}if(held.exchange(false)&&callbacks.leaveMaintenance)callbacks.leaveMaintenance();}
void preparationTimeout(void*){
  // This callback does not need the OTA mutex or the HTTP/lwIP task. No image
  // erase/write or boot-selection change can precede successful preparation.
  if(preparing.exchange(false)){preparationExpired.store(true);preparationGuardHealthy.store(false);esp_restart();}
}
bool enterMaintenance(){
  maintenanceFailure="Receiver could not enter maintenance. Retry shortly.";
  if(!baselineHealthy||pending.load()){maintenanceFailure="Current firmware must pass boot health before maintenance.";return false;}
  if(!prepareTimer||!preparationGuardHealthy.load()){maintenanceFailure="Update recovery timer unavailable. Restart the device before updating.";return false;}
  if(!callbacks.enterMaintenance)return false;
  preparationExpired.store(false);preparing.store(true);
  if(esp_timer_start_once(prepareTimer,PreparationDeadlineUs)!=ESP_OK){preparing.store(false);preparationGuardHealthy.store(false);maintenanceFailure="Cannot arm update recovery timer. No update was started.";return false;}
  // The callback can block inside media/socket shutdown before reaching its
  // own bounded polling loop. The independent timer still restarts the known
  // valid baseline even while this task holds the update mutex indefinitely.
  const bool accepted=callbacks.enterMaintenance();
  const bool inTime=preparing.exchange(false);
  const esp_err_t stopped=esp_timer_stop(prepareTimer);
  if(!inTime||preparationExpired.load()||stopped!=ESP_OK){
    preparationGuardHealthy.store(false);
    if(callbacks.leaveMaintenance)callbacks.leaveMaintenance();
    maintenanceFailure="Update preparation deadline or recovery timer failed. Current firmware retained.";return false;
  }
  if(!accepted){if(callbacks.leaveMaintenance)callbacks.leaveMaintenance();return false;}
  held.store(true);return true;
}
void fail(const char *s){say(s);phase=Phase::Error;release();}
void clearJournal(){Preferences prefs;if(prefs.begin("rfota",false)){prefs.remove("pending");prefs.end();}}
bool saveJournal(){Journal j{};j.magic=JournalMagic;j.protocol=Protocol;j.address=target->address;j.size=total;strlcpy(j.sha256,expectedHash,sizeof(j.sha256));Preferences p;if(!p.begin("rfota",false))return false;bool ok=p.putBytes("pending",&j,sizeof(j))==sizeof(j);p.end();return ok;}
void restart(void*){esp_restart();}
esp_err_t json(httpd_req_t*r,int code,const char *error=nullptr){
  httpd_resp_set_type(r,"application/json");httpd_resp_set_hdr(r,"Cache-Control","no-store");
  if(code!=200){char status[40];snprintf(status,sizeof(status),"%d %s",code,code==409?"Conflict":code==422?"Unprocessable Content":code==503?"Service Unavailable":code==401?"Unauthorized":"Bad Request");httpd_resp_set_status(r,status);}
  cJSON *o=cJSON_CreateObject();if(!o)return ESP_ERR_NO_MEM;
  cJSON_AddNumberToObject(o,"protocol",Protocol);cJSON_AddBoolToObject(o,"available",layoutSafe&&baselineHealthy&&!pending.load()&&preparationGuardHealthy.load()&&progressGuardHealthy.load());
  cJSON_AddBoolToObject(o,"preparing",preparing.load());cJSON_AddBoolToObject(o,"preparationGuardReady",preparationGuardHealthy.load());
  cJSON_AddBoolToObject(o,"progressGuardReady",progressGuardHealthy.load());
  cJSON_AddBoolToObject(o,"layoutSafe",layoutSafe);cJSON_AddBoolToObject(o,"pendingVerify",pending.load());cJSON_AddBoolToObject(o,"recovered",recovered);
  const uint32_t bits=lastHealthBits.load(),stableAt=healthyAt.load(),now=millis();
  const uint32_t stableMs=stableAt?uint32_t(now-stableAt):0;
  char waiting[192];const char *displayMessage=message;
  if(!baselineHealthy&&phase==Phase::Idle){
    if(confirmAttempts&&confirmResult!=ESP_OK)snprintf(waiting,sizeof(waiting),"Boot health passed; confirming recovery slot failed: %s (0x%x). Retrying safely.",esp_err_to_name(confirmResult),unsigned(confirmResult));
    else if(bits==31)snprintf(waiting,sizeof(waiting),"Checking boot health: %lu / %lu seconds.",static_cast<unsigned long>(stableMs/1000),static_cast<unsigned long>(HealthStableMs/1000));
    else snprintf(waiting,sizeof(waiting),"Waiting for healthy:%s%s%s%s%s.",bits&1?"":" display",bits&2?"":" controls",bits&4?"":" receiver",bits&8?"":" web server",bits&16?"":" network");
    displayMessage=waiting;
  }
  if(!preparationGuardHealthy.load())displayMessage="Update recovery timer unavailable. Restart the device before updating.";
  if(!progressGuardHealthy.load())displayMessage="Update progress timer unavailable. Restart the device before updating.";
  cJSON_AddStringToObject(o,"phase",phaseName());cJSON_AddStringToObject(o,"message",error?error:displayMessage);cJSON_AddStringToObject(o,"session",session);
  cJSON_AddNumberToObject(o,"size",total);cJSON_AddNumberToObject(o,"offset",committed);cJSON_AddNumberToObject(o,"chunkSize",ChunkBytes);cJSON_AddStringToObject(o,"sha256",expectedHash);
  cJSON_AddStringToObject(o,"releaseTag",ReleaseTag);const esp_app_desc_t*a=esp_app_get_description();cJSON_AddStringToObject(o,"currentVersion",a->version);cJSON_AddStringToObject(o,"project",a->project_name);cJSON_AddStringToObject(o,"idf",a->idf_ver);
  char build[40],elfHash[65];snprintf(build,sizeof(build),"%.16s %.16s",a->date,a->time);
  // esp_app_get_elf_sha256() returns the panic-cache abbreviation (configured
  // to nine characters). OTA identity needs the descriptor's complete digest.
  for(unsigned i=0;i<32;++i)sprintf(elfHash+2*i,"%02x",a->app_elf_sha256[i]);elfHash[64]=0;
  cJSON_AddStringToObject(o,"currentBuild",build);cJSON_AddStringToObject(o,"currentElfSHA256",elfHash);
  snprintf(build,sizeof(build),"%.16s %.16s",candidate.date,candidate.time);for(unsigned i=0;i<32;++i)sprintf(elfHash+2*i,"%02x",candidate.app_elf_sha256[i]);elfHash[64]=0;
  cJSON_AddStringToObject(o,"targetBuild",candidate.magic_word?build:"");cJSON_AddStringToObject(o,"targetElfSHA256",candidate.magic_word?elfHash:"");
  cJSON_AddStringToObject(o,"currentSlot",running?running->label:"");cJSON_AddNumberToObject(o,"maxSize",target?target->size:0);cJSON_AddStringToObject(o,"targetVersion",candidate.version);
  cJSON_AddBoolToObject(o,"canRollback",!pending.load()&&!active()&&phase!=Phase::Rebooting&&esp_ota_check_rollback_is_possible());
  cJSON_AddNumberToObject(o,"healthMs",stableMs);
  cJSON *health=cJSON_AddObjectToObject(o,"health");
  if(health){
    cJSON_AddNumberToObject(health,"bits",bits);cJSON_AddBoolToObject(health,"display",bits&1);cJSON_AddBoolToObject(health,"controls",bits&2);cJSON_AddBoolToObject(health,"receiverService",bits&4);cJSON_AddBoolToObject(health,"httpService",bits&8);cJSON_AddBoolToObject(health,"networkReachable",bits&16);
    cJSON_AddNumberToObject(health,"stableForMs",stableMs);cJSON_AddNumberToObject(health,"requiredMs",HealthStableMs);cJSON_AddNumberToObject(health,"sampleAgeMs",lastHealthAt.load()?uint32_t(now-lastHealthAt.load()):now);
    cJSON_AddNumberToObject(health,"resets",healthResets.load());cJSON_AddNumberToObject(health,"lastResetBits",lastResetBits.load());cJSON_AddNumberToObject(health,"confirmationAttempts",confirmAttempts);cJSON_AddBoolToObject(health,"confirmed",baselineHealthy);
    cJSON_AddStringToObject(health,"confirmationResult",confirmAttempts?esp_err_to_name(confirmResult):"not attempted");cJSON_AddNumberToObject(health,"confirmationCode",confirmResult);
  }
  char *body=cJSON_PrintUnformatted(o);cJSON_Delete(o);if(!body)return ESP_ERR_NO_MEM;esp_err_t result=httpd_resp_sendstr(r,body);cJSON_free(body);return result;
}
bool auth(httpd_req_t*r){return authorizeRequest&&authorizeRequest(r,true);}
bool header(httpd_req_t*r,const char *key,char*out,size_t cap){size_t n=httpd_req_get_hdr_value_len(r,key);return n&&n<cap&&httpd_req_get_hdr_value_str(r,key,out,cap)==ESP_OK;}
bool readBody(httpd_req_t*r,uint8_t*dst,size_t count){size_t at=0;unsigned timeouts=0;while(at<count){int n=httpd_req_recv(r,reinterpret_cast<char*>(dst+at),count-at);if(n==HTTPD_SOCK_ERR_TIMEOUT&&timeouts++<2)continue;if(n<=0)return false;at+=n;}return true;}
struct Lock {bool ok;Lock():ok(mutex&&xSemaphoreTake(mutex,pdMS_TO_TICKS(50))==pdTRUE){}~Lock(){if(ok)xSemaphoreGive(mutex);}};
bool verifyHeader(const uint8_t *data,size_t size){
  if(size<sizeof(esp_image_header_t)+sizeof(esp_image_segment_header_t)+sizeof(esp_app_desc_t))return false;
  const auto*h=reinterpret_cast<const esp_image_header_t*>(data);const auto*d=reinterpret_cast<const esp_app_desc_t*>(data+sizeof(*h)+sizeof(esp_image_segment_header_t));
  esp_chip_info_t chip{};esp_chip_info(&chip);
  if(h->magic!=ESP_IMAGE_HEADER_MAGIC||!h->segment_count||h->segment_count>16||h->chip_id!=ESP_CHIP_ID_ESP32P4||!h->hash_appended||d->magic_word!=ESP_APP_DESC_MAGIC_WORD)return false;
  if(chip.revision<h->min_chip_rev_full||(h->max_chip_rev_full&&h->max_chip_rev_full!=65535&&chip.revision>h->max_chip_rev_full))return false;
  if(strncmp(d->project_name,esp_app_get_description()->project_name,sizeof(d->project_name)))return false;
  // Reject malformed non-terminated descriptions before reporting to JSON.
  if(!memchr(d->project_name,0,sizeof(d->project_name))||!memchr(d->version,0,sizeof(d->version)))return false;
  candidate=*d;return true;
}
bool validateFlash(){
  mbedtls_sha256_context hash;mbedtls_sha256_init(&hash);mbedtls_sha256_starts(&hash,0);
  bool stamp=false;size_t carry=0;uint8_t scan[sizeof(ReleaseTag)+1]{};
  for(uint32_t off=0;off<total;){size_t n=std::min<uint32_t>(ChunkBytes,total-off);if(esp_partition_read(target,off,buffer,n)!=ESP_OK){mbedtls_sha256_free(&hash);return false;}mbedtls_sha256_update(&hash,buffer,n);
    // Small rolling match spans flash-read boundaries without an extra block.
    for(size_t i=0;i<n;++i){scan[carry++]=buffer[i];if(carry==sizeof(ReleaseTag)-1){if(!memcmp(scan,ReleaseTag,carry))stamp=true;memmove(scan,scan+1,--carry);}}
    off+=n;delay(1);
  }
  uint8_t sum[32];char hex[65];mbedtls_sha256_finish(&hash,sum);mbedtls_sha256_free(&hash);for(unsigned i=0;i<32;++i)sprintf(hex+2*i,"%02x",sum[i]);hex[64]=0;
  if(!stamp||strcasecmp(hex,expectedHash))return false;
  esp_image_metadata_t metadata{};esp_partition_pos_t pos{target->address,target->size};
  return esp_image_verify(ESP_IMAGE_VERIFY_SILENT,&pos,&metadata)==ESP_OK&&metadata.image_len==total;
}
esp_err_t statusHandler(httpd_req_t*r){if(!auth(r))return ESP_FAIL;Lock lock;if(!lock.ok)return json(r,503,"Update service busy; retry.");return json(r,200);}
esp_err_t chunkHandler(httpd_req_t*r){
  if(!auth(r))return ESP_FAIL;Lock lock;if(!lock.ok)return json(r,503,"Update service busy; retry.");
  char token[40],offsetText[16],sha[70];if(!header(r,"X-OTA-Session",token,sizeof(token))||strcmp(token,session)||!header(r,"X-OTA-Offset",offsetText,sizeof(offsetText))||!header(r,"X-OTA-SHA256",sha,sizeof(sha))||!OtaPolicy::hex256(sha))return json(r,409,"Upload session or chunk headers do not match.");
  char *end=nullptr;unsigned long off=strtoul(offsetText,&end,10);if(!*offsetText||*end||off>UINT32_MAX)return json(r,422,"Invalid offset.");
  if(phase!=Phase::Armed&&phase!=Phase::Receiving)return json(r,409,"No receiving update. Refresh update status.");
  auto admission=OtaPolicy::classify(total,committed,off,r->content_len,ChunkBytes);
  if(admission==OtaPolicy::Chunk::Invalid)return json(r,422,"Invalid chunk size/alignment.");if(admission==OtaPolicy::Chunk::OutOfOrder)return json(r,409,"Out-of-order chunk; use returned offset.");
  if(!readBody(r,buffer,r->content_len))return ESP_FAIL; // A partial body is never written.
  char actual[65];digestHex(buffer,r->content_len,actual);if(strcasecmp(actual,sha))return json(r,422,"Chunk checksum mismatch; resend this chunk.");
  if(admission==OtaPolicy::Chunk::Duplicate){
    uint8_t check[256];for(size_t i=0;i<r->content_len;i+=sizeof(check)){size_t n=std::min<size_t>(sizeof(check),r->content_len-i);if(esp_partition_read(target,off+i,check,n)!=ESP_OK||memcmp(check,buffer+i,n))return json(r,409,"Repeated chunk differs from committed flash.");}
    noteProgress();return json(r,200);
  }
  if(!writer){if(!verifyHeader(buffer,r->content_len)){fail("Wrong board/project or invalid application image. Running firmware retained.");return json(r,422);}
    if(esp_ota_begin(target,total,&writer)!=ESP_OK){fail("Cannot prepare inactive slot. Running firmware retained.");return json(r,503);}}
  if(esp_ota_write(writer,buffer,r->content_len)!=ESP_OK){fail("Inactive-slot write failed. Running firmware retained; retry the upload.");return json(r,503);}
  committed+=r->content_len;noteProgress();phase=Phase::Receiving;return json(r,200);
}
esp_err_t actionHandler(httpd_req_t*r){
  if(!auth(r))return ESP_FAIL;Lock lock;if(!lock.ok)return json(r,503,"Update service busy; retry.");
  if(!r->content_len||r->content_len>512)return json(r,422,"Invalid update request.");char raw[513];if(!readBody(r,reinterpret_cast<uint8_t*>(raw),r->content_len))return ESP_FAIL;raw[r->content_len]=0;
  cJSON *body=cJSON_Parse(raw);if(!body)return json(r,422,"Invalid JSON.");const cJSON*a=cJSON_GetObjectItemCaseSensitive(body,"action");const char *action=cJSON_IsString(a)?a->valuestring:"";
  if(!strcmp(action,"finish")||!strcmp(action,"reboot")){
    const cJSON *owner=cJSON_GetObjectItemCaseSensitive(body,"session");
    if(!session[0]||!cJSON_IsString(owner)||strcmp(owner->valuestring,session)){cJSON_Delete(body);return json(r,409,"Upload session changed. Refresh status before committing.");}
  }
  esp_err_t result=ESP_OK;
  if(!strcmp(action,"start")){
    const cJSON*s=cJSON_GetObjectItemCaseSensitive(body,"size"),*h=cJSON_GetObjectItemCaseSensitive(body,"sha256");
    if(!preparationGuardHealthy.load()){result=json(r,503,"Update recovery timer unavailable. No update was started.");}
    else if(!progressGuardHealthy.load()){result=json(r,503,"Update progress timer unavailable. No update was started.");}
    else if(!layoutSafe||!baselineHealthy||pending.load()){result=json(r,409,"Firmware is still proving boot health or A/B recovery is unavailable.");}
    else if(!cJSON_IsNumber(s)||s->valuedouble<sizeof(esp_image_header_t)+sizeof(esp_image_segment_header_t)+sizeof(esp_app_desc_t)||s->valuedouble>target->size||s->valuedouble!=uint32_t(s->valuedouble)||!cJSON_IsString(h)||!OtaPolicy::hex256(h->valuestring)){result=json(r,422,"Select an application .bin within the inactive-slot size.");}
    else if(phase==Phase::Rebooting){result=json(r,409,"Restart is already scheduled.");}
    else if(active()){
      if(total==uint32_t(s->valuedouble)&&!strcasecmp(expectedHash,h->valuestring)){noteProgress();result=json(r,200);}else result=json(r,409,"Another image is staged. Cancel it first.");
    }else{
      buffer=static_cast<uint8_t*>(heap_caps_malloc(ChunkBytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
      if(!buffer){result=json(r,503,"Not enough upload memory.");}
      else if(!enterMaintenance()){heap_caps_free(buffer);buffer=nullptr;result=json(r,503,maintenanceFailure);}
      else if(!armProgressGuard()){fail("Cannot arm update progress recovery. Current firmware retained.");result=json(r,503);}
      else {held.store(true);total=uint32_t(s->valuedouble);committed=0;candidate={};strlcpy(expectedHash,h->valuestring,sizeof(expectedHash));for(unsigned i=0;i<4;++i)sprintf(session+8*i,"%08lx",static_cast<unsigned long>(esp_random()));phase=Phase::Armed;say("Uploading to inactive slot; current firmware is protected.");result=json(r,200);}
    }
  }else if(!strcmp(action,"cancel")){
    if(phase==Phase::Rebooting)result=json(r,409,"Restart is already scheduled.");else{release();phase=Phase::Cancelled;say("Update cancelled. Current firmware retained.");result=json(r,200);}
  }else if(!strcmp(action,"finish")){
    if(phase==Phase::Ready){noteProgress();result=json(r,200);}
    else if(phase!=Phase::Receiving||committed!=total||!writer)result=json(r,409,"Upload incomplete; resume at the returned offset.");
    else {phase=Phase::Validating;esp_ota_handle_t finishing=writer;writer=0;
      if(esp_ota_end(finishing)!=ESP_OK||!validateFlash()){fail("Application validation failed (checksum, SHA, length or board compatibility). Current firmware retained.");result=json(r,422);}
      else {phase=Phase::Ready;noteProgress();say("Image verified. Ready to restart into protected trial boot.");result=json(r,200);}}
  }else if(!strcmp(action,"reboot")){
    if(phase==Phase::Rebooting)result=json(r,200);
    else if(phase!=Phase::Ready)result=json(r,409,"No fully validated firmware is ready.");
    else {
      esp_ota_img_states_t state=ESP_OTA_IMG_UNDEFINED;esp_ota_get_state_partition(running,&state);esp_image_metadata_t info{};esp_partition_pos_t pos{running->address,running->size};
      if(state!=ESP_OTA_IMG_VALID||esp_ota_get_boot_partition()!=running||esp_image_verify(ESP_IMAGE_VERIFY_SILENT,&pos,&info)!=ESP_OK){fail("Current firmware is not a verified fallback. Update was not selected.");result=json(r,409);}
      else if(!saveJournal()){fail("Cannot persist recovery record. Update was not selected.");result=json(r,503);}
      else if(esp_ota_set_boot_partition(target)!=ESP_OK){clearJournal();fail("Cannot select the validated image. Current firmware retained.");result=json(r,503);}
      else if(!esp_ota_check_rollback_is_possible()){
        // The SDK writes the alternate OTA-data sector; the old valid entry is
        // expected to remain. Fail closed if that invariant is not observable.
        esp_ota_set_boot_partition(running);esp_ota_mark_app_valid_cancel_rollback();clearJournal();fail("Fallback verification failed; restored current boot selection.");result=json(r,503);
      }else{phase=Phase::Rebooting;say("Restarting. Trial firmware must pass boot health checks.");result=json(r,200);if(esp_timer_start_once(rebootTimer,1000000)==ESP_OK)stopProgressGuard();}
    }
  }else if(!strcmp(action,"rollback")){
    if(active()||phase==Phase::Rebooting||pending.load()||!esp_ota_check_rollback_is_possible())result=json(r,409,"A previous valid release is not available.");
    else if(!enterMaintenance())result=json(r,503,maintenanceFailure);
    else if(!armProgressGuard()){fail("Cannot arm recovery progress timer. Current firmware retained.");result=json(r,503);}
    else {held.store(true);if(esp_ota_mark_app_invalid_rollback()!=ESP_OK){release();result=json(r,503,"Could not select previous firmware.");}else{phase=Phase::Rebooting;say("Returning to previous valid firmware.");result=json(r,200);if(esp_timer_start_once(rebootTimer,1000000)==ESP_OK)stopProgressGuard();}}
  }else result=json(r,422,"Unknown update action.");
  cJSON_Delete(body);return result;
}
}
const char *releaseTag(){return ReleaseTag;}
bool maintenance(){return held.load()||preparing.load();}
bool pendingVerification(){return pending.load();}
void earlyBoot(){
  bootAt=millis();running=esp_ota_get_running_partition();target=esp_ota_get_next_update_partition(nullptr);
  const esp_partition_t *a=esp_partition_find_first(ESP_PARTITION_TYPE_APP,ESP_PARTITION_SUBTYPE_APP_OTA_0,nullptr),*b=esp_partition_find_first(ESP_PARTITION_TYPE_APP,ESP_PARTITION_SUBTYPE_APP_OTA_1,nullptr),*data=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_DATA_OTA,nullptr);
  layoutSafe=a&&b&&data&&a->address==0x10000&&b->address==0x610000&&a->size==0x600000&&b->size==0x600000&&data->address==0xe000&&data->size==0x2000&&running&&target&&running!=target;
  esp_ota_img_states_t state=ESP_OTA_IMG_UNDEFINED;if(running)esp_ota_get_state_partition(running,&state);pending.store(state==ESP_OTA_IMG_PENDING_VERIFY);
  esp_timer_create_args_t restartArgs{};restartArgs.callback=restart;restartArgs.name="ota_restart";esp_timer_create(&restartArgs,&rebootTimer);
  esp_timer_create_args_t prepareArgs{};prepareArgs.callback=preparationTimeout;prepareArgs.name="ota_prepare_deadline";
  if(esp_timer_create(&prepareArgs,&prepareTimer)!=ESP_OK)prepareTimer=nullptr;
  preparationGuardHealthy.store(prepareTimer!=nullptr);
  esp_timer_create_args_t progressArgs{};progressArgs.callback=progressTimeout;progressArgs.name="ota_progress_deadline";
  if(esp_timer_create(&progressArgs,&progressTimer)!=ESP_OK)progressTimer=nullptr;
  progressGuardHealthy.store(progressTimer!=nullptr);
  if(pending.load()){esp_timer_create_args_t args{};args.callback=restart;args.name="ota_trial_deadline";if(esp_timer_create(&args,&deadlineTimer)==ESP_OK)esp_timer_start_once(deadlineTimer,uint64_t(BootDeadlineMs)*1000);else esp_restart();say("Trial firmware: checking display, controls and network health.");}
  Preferences p;if(p.begin("rfota",true)){Journal j{};if(p.getBytes("pending",&j,sizeof(j))==sizeof(j)&&j.magic==JournalMagic&&j.protocol==Protocol&&running&&j.address!=running->address){recovered=true;say("Recovered previous firmware after an unsuccessful update.");}p.end();}
  mutex=xSemaphoreCreateMutex();
}
bool begin(httpd_handle_t server,bool(*authorize)(httpd_req_t*,bool),const Hooks&hooks){
  callbacks=hooks;authorizeRequest=authorize;if(!mutex||!server||!rebootTimer)return false;
  httpd_uri_t get{};get.uri="/api/ota";get.method=HTTP_GET;get.handler=statusHandler;
  httpd_uri_t post=get;post.method=HTTP_POST;post.handler=actionHandler;
  httpd_uri_t put{};put.uri="/api/ota/chunk";put.method=HTTP_PUT;put.handler=chunkHandler;
  return httpd_register_uri_handler(server,&get)==ESP_OK&&httpd_register_uri_handler(server,&post)==ESP_OK&&httpd_register_uri_handler(server,&put)==ESP_OK;
}
void tick(const Health&h){
  const uint32_t now=millis();
  if(pending.load()&&!h.networkReachable&&!apRequested&&OtaPolicy::elapsed(now,bootAt,RecoveryApAfterMs)&&callbacks.requestRecoveryAP){apRequested=true;callbacks.requestRecoveryAP();}
  // Main-loop observation proves controls and receiver-service remain alive.
  // Network may intentionally be disabled; root reports its viable local/AP
  // recovery path through networkReachable rather than requiring Internet.
  bool healthy=h.display&&h.controls&&h.receiverService&&h.httpService&&h.networkReachable;
  const uint32_t bits=(h.display?1:0)|(h.controls?2:0)|(h.receiverService?4:0)|(h.httpService?8:0)|(h.networkReachable?16:0);
  lastHealthBits.store(bits);lastHealthAt.store(now);
  if(!healthy){if(healthyAt.load()){healthResets.fetch_add(1);lastResetBits.store(bits);}healthyAt=0;}else if(!healthyAt)healthyAt=now?now:1;
  if(!mutex||xSemaphoreTake(mutex,0)!=pdTRUE)return;
  const uint32_t lockedNow=millis(); // HTTP may have just published newer activity.
  if(healthyAt.load()&&OtaPolicy::elapsed(now,healthyAt.load(),HealthStableMs)&&!baselineHealthy&&(!confirmAttempts||OtaPolicy::elapsed(now,confirmAttemptAt,2000))){
    // Also normalizes legacy OTA state UNDEFINED into a known-good fallback.
    confirmAttemptAt=now;const esp_err_t previousResult=confirmResult;confirmResult=esp_ota_mark_app_valid_cancel_rollback();++confirmAttempts;
    if(confirmResult==ESP_OK){baselineHealthy=true;pending.store(false);if(deadlineTimer)esp_timer_stop(deadlineTimer);clearJournal();if(!recovered)say("Firmware healthy. Ready for an application update.");Serial.println("OTA HEALTH: recovery slot confirmed VALID");}
    else if(confirmAttempts==1||confirmResult!=previousResult)Serial.printf("OTA HEALTH: all services healthy but mark-valid failed: %s (0x%x), attempt=%lu\n",esp_err_to_name(confirmResult),unsigned(confirmResult),static_cast<unsigned long>(confirmAttempts));
  }
  if(active()&&OtaPolicy::elapsed(lockedNow,lastActivity,IdleTimeoutMs)){release();phase=Phase::Cancelled;say("Upload expired. Current firmware retained; select the file to retry.");}xSemaphoreGive(mutex);
}
}
