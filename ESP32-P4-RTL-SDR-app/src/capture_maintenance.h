// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
// Each UI owns its own pause reason. Closing one menu cannot resume capture
// while another menu or a firmware write still needs it stopped.
namespace CaptureMaintenance {
void localMenu(bool open);
void ota(bool active);
void tick(uint32_t now);
// Main-loop publisher for the manual pause plus all maintenance owners. Keep
// the policy snapshot and receiver request in one transaction.
void syncCapturePaused(bool manualPaused);
bool active();
bool settingsOpen();
bool uploading();
// A browser renews its lease while the dialog is open. A crashed/closed tab
// releases capture after 15 seconds even if its final request never arrives.
uint32_t menuLease(uint32_t session,bool open,uint32_t now);
bool selfTest();
}
