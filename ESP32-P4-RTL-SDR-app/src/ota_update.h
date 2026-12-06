// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <esp_http_server.h>
#include <cstdint>

// App-only A/B OTA. No endpoint can write a bootloader, partition table, NVS,
// filesystem or the running application. Firmware remains unselected until its
// entire byte stream, ESP image and project/board compatibility are validated.
namespace OtaUpdate {
constexpr uint32_t Protocol=1,ChunkBytes=16384,IdleTimeoutMs=120000;
constexpr uint32_t BootDeadlineMs=120000,HealthStableMs=10000,RecoveryApAfterMs=45000;
struct Hooks {
  // Called on the HTTP task before any erase/write. Set a maintenance lease,
  // stop audio and wait (bounded) for Receiver::capturePauseApplied().
  bool (*enterMaintenance)()=nullptr;
  void (*leaveMaintenance)()=nullptr;
  // Pending-update recovery only: temporarily start the existing setup AP,
  // preserving saved client credentials. Must be nonblocking/idempotent.
  void (*requestRecoveryAP)()=nullptr;
};
struct Health {
  bool display=false,controls=false,receiverService=false,httpService=false;
  bool networkReachable=false; // Connected client or working setup AP.
};
// Call FIRST in setup, before lengthy LCD/receiver/network initialization.
// A separate esp_timer restarts an unconfirmed app after the boot deadline,
// even if the application UI/main loop later stops calling tick().
void earlyBoot();
// Registers GET/POST /api/ota and PUT /api/ota/chunk (three handlers).
// Pass the existing same-origin/token checker; writes AND status need token.
bool begin(httpd_handle_t server,bool (*authorize)(httpd_req_t*,bool),const Hooks&hooks);
void tick(const Health&health);
bool maintenance();
bool pendingVerification();
const char *releaseTag();
}
