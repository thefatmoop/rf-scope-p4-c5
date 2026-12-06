// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <esp_http_server.h>

namespace RawRtc {
// Provider copies one complete RFSv3 LIVE|HISTORY row. Its worker-owned cursor
// starts at UINT32_MAX; return zero for an unchanged/unavailable latest row.
using PacketProvider=size_t (*)(uint8_t *destination,size_t capacity,uint32_t &lastSequence);
using StateProvider=size_t (*)(uint8_t *destination,size_t capacity);
using StopCallback=void (*)(uint32_t session);
using ListenValidityCheck=bool (*)(uint32_t session,uint32_t generation);
void begin(httpd_handle_t server,bool (*authorize)(httpd_req_t *,bool));
void setAdmission(bool (*admit)());
void setLocalControlCheck(bool (*localControl)());
void setPacketProvider(PacketProvider provider);
void setStateProvider(StateProvider provider);
void setListenProvider(PacketProvider provider,StopCallback stop);
// Rechecks radio/generation/lease validity without destructively dequeuing IQ.
// A missing validator disables optional audio delivery, preserving spectrum.
void setListenValidityCheck(ListenValidityCheck check);
uint32_t session(); // Current raw peer, also binds optional I/Q authorization.
bool active(); // Includes negotiation and a paused viewer.
bool connected(); // The rf-raw unordered DataChannel is open.
void stopForLocal(); // Immediate admission release; worker owns peer teardown.
bool quiescent(); // Actual worker-owned peer has finished closing, not just admission off.
}
