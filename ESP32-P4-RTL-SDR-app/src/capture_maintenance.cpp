// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture_maintenance.h"
#include "capture_maintenance_policy.h"
#include "receiver.h"
#include <Arduino.h>
#include <esp_random.h>
namespace CaptureMaintenance {
static portMUX_TYPE mutex=portMUX_INITIALIZER_UNLOCKED;
static CaptureMaintenancePolicy::State state;
static bool manual=false;
// Asynchronous owners can assert a hold immediately. Only the main-loop sync
// releases it after observing the latest manual and maintenance reasons.
static void assertHold(){if(manual||state.active())Receiver::setCapturePaused(true);}
void localMenu(bool open){portENTER_CRITICAL(&mutex);state.reason(state.Local,open);assertHold();portEXIT_CRITICAL(&mutex);}
void ota(bool active){portENTER_CRITICAL(&mutex);state.reason(state.Upload,active);assertHold();portEXIT_CRITICAL(&mutex);}
bool active(){portENTER_CRITICAL(&mutex);const bool result=state.active();portEXIT_CRITICAL(&mutex);return result;}
bool settingsOpen(){portENTER_CRITICAL(&mutex);const bool result=state.settingsOpen();portEXIT_CRITICAL(&mutex);return result;}
bool uploading(){portENTER_CRITICAL(&mutex);const bool result=state.reasons&state.Upload;portEXIT_CRITICAL(&mutex);return result;}
void tick(uint32_t now){portENTER_CRITICAL(&mutex);state.tick(now);assertHold();portEXIT_CRITICAL(&mutex);}
void syncCapturePaused(bool paused){portENTER_CRITICAL(&mutex);manual=paused;Receiver::setCapturePaused(manual||state.active());portEXIT_CRITICAL(&mutex);}
uint32_t menuLease(uint32_t id,bool open,uint32_t now){
  uint32_t candidate=0;if(open&&!id){do{candidate=esp_random();}while(!candidate);}
  portENTER_CRITICAL(&mutex);const uint32_t result=state.menuLease(id,open,now,candidate);assertHold();portEXIT_CRITICAL(&mutex);return result;
}
bool selfTest(){return CaptureMaintenancePolicy::selfTest();}
}
