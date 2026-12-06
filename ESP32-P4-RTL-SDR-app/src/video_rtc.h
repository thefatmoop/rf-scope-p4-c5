// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <esp_http_server.h>

namespace VideoRtc {
void begin(httpd_handle_t server,bool (*authorize)(httpd_req_t *,bool));
void setAdmission(bool (*admit)());
void setLocalControlCheck(bool (*localControl)());
// Release viewer admission immediately; the RTC worker closes its own peer.
void stopForLocal();
bool quiescent(); // True only after peer close and pending AU copy/send have returned.
void setBitrate(uint32_t bitsPerSecond);
uint32_t encoderBitrate(uint32_t ceiling);
bool active();
bool connected();
uint32_t currentSession();
bool ready();
bool keyInFlight();
bool startupKeyPending();
bool forceKeyRequested();
bool submit(uint32_t expectedSession,const uint8_t *data,size_t length,bool key,uint32_t captureAt,uint32_t sequence,unsigned width,unsigned height);
bool frameFresh(uint32_t sequence);
void diagnostics();
}
