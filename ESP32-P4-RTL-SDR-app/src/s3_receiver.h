// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "receiver.h"
#include <usb/usb_host.h>
namespace S3Receiver {
void begin(usb_host_client_handle_t client);
void gone(usb_device_handle_t device);
void tick(const RxConfig &config);
bool suspend();
// Receiver-task only: retain the device/interface but stop its radio stream
// and retire bulk transfers. tick() restarts them on the next normal use.
bool pauseCapture();
void diagnostics();
}
