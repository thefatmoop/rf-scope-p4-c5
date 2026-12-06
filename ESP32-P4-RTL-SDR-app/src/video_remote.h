// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <esp_http_server.h>
namespace VideoRemote {
struct Tap {int x,y;uint32_t at;};
enum class LcdMode { Mirror,Notice,Standby };
void begin(httpd_handle_t server,bool (*authorize)(httpd_req_t *,bool));
void capture(const uint16_t *portraitPixels);
bool active();
bool hasViewer();
LcdMode lcdMode();
bool localControl();
void takeLocalControl();
void resumeLocalControl(); // Explicit authenticated remote reconnect only.
// Exclusive firmware maintenance. Call pollMaintenance() only on HTTP owner;
// it retires socket/output state synchronously, without waiting on callbacks
// queued to that same HTTP task. quiescent includes actual encoder/RTC return.
void pollMaintenance();
bool quiescent();
bool maintenanceSelfTest();
// Main-loop framebuffer transitions: stop new capture claims and wait until
// hardware has released its input before replacing/freeing any pixel storage.
bool beginDisplayChange();
void finishDisplayChange();
void reportDisplayState(bool remote,bool blank,bool failed=false);
bool displayRemote();
bool displayBlank();
bool claimRender(const uint16_t *pixels);
void poll(); // HTTP task only; all socket state stays on this task.
bool needsHttpPump();
void closed(int fd);
bool nextTap(Tap &tap);
void diagnostics();
}
