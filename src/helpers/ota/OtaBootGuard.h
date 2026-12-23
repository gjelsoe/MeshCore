#pragma once

// ESP32 application-level rollback ("boot guard") for OTA updates.
//
// The Arduino-ESP32 prebuilt bootloader has CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE off, so the bootloader
// only falls back when an image fails its own integrity check. An image that passes image_hash but then
// crash-loops, or boots fine with a dead radio, would otherwise stay installed. The guard closes that gap
// in the app, with no bootloader change:
//
//   1. arm()      — just before rebooting into a freshly armed slot, persist (NVS) the slot we are leaving,
//                   the slot we are going to, and the manifest id of the update; boot counter = 0.
//   2. on_boot()  — first thing at startup: if a trial is pending, count this boot. If the new image has
//                   already used OTA_BOOTGUARD_MAX_BOOTS boots without being confirmed, switch the boot
//                   partition back to the previous slot and restart.
//   3. loop()     — the trial is confirmed once the image has run OTA_BOOTGUARD_CONFIRM_MS AND (unless
//                   disabled) has received at least one LoRa packet. If no packet arrives within
//                   OTA_BOOTGUARD_RX_DEADLINE_MS the radio is assumed broken and the guard rolls back.
//
// A rolled-back update's manifest id is remembered so auto-fetch / auto-install do not pick the same image
// again (a manual `ota pull` still can). The previous slot is never erased by the A/B apply path (the
// inactive slot is the only one written), so it is always a bootable fallback.
//
// On non-ESP32 platforms every function is a no-op (nRF52 apply runs in the bootloader).

#include <stdint.h>
#include <stddef.h>

#ifndef OTA_BOOTGUARD_MAX_BOOTS
#define OTA_BOOTGUARD_MAX_BOOTS     3            // boots the new image gets before it must be confirmed
#endif
#ifndef OTA_BOOTGUARD_CONFIRM_MS
#define OTA_BOOTGUARD_CONFIRM_MS    600000UL     // 10 min uptime before a trial can be confirmed
#endif
#ifndef OTA_BOOTGUARD_RX_DEADLINE_MS
#define OTA_BOOTGUARD_RX_DEADLINE_MS 7200000UL   // 2 h without any received packet -> roll back (0 = off)
#endif

namespace mesh {
namespace ota {

enum BootGuardResult : uint8_t {
  BG_NONE = 0,          // no update has been trialled
  BG_CONFIRMED = 1,     // new image confirmed automatically
  BG_RB_CRASHLOOP = 2,  // rolled back: too many unconfirmed boots (crash / watchdog / brown-out loop)
  BG_RB_NO_RX = 3,      // rolled back: no packet received within the RX deadline (radio dead?)
  BG_RB_BOOTLOADER = 4, // bootloader itself refused the new image and booted the old one
  BG_CONFIRMED_MANUAL = 5,  // confirmed by `ota boot ok`
  BG_RB_MANUAL = 6,     // rolled back by `ota boot rollback`
  BG_RB_FAILED = 7,     // rollback wanted but the previous slot could not be selected
};

// Persist a pending trial for the slot that is now armed as boot partition. `mid` (4 bytes) identifies the
// update for the reject list; may be nullptr. Safe to call on any platform.
void bootguard_arm(const uint8_t* mid);

// Call once, early in startup (before the radio is relied on). May restart the device (rollback).
void bootguard_on_boot();

// Call periodically with uptime and the number of LoRa packets received since boot. May restart (rollback).
void bootguard_loop(uint32_t uptime_ms, uint32_t rx_count);

bool bootguard_pending();                         // a trial is running (new image not confirmed yet)
bool bootguard_confirm();                         // manual confirm; false if nothing pending
bool bootguard_rollback();                        // manual rollback to the previous slot (restarts on success)
bool bootguard_rejected(const uint8_t* mid);      // true if `mid` was rolled back before (skip for auto)
bool bootguard_forget();                          // forget the rolled-back update (`ota boot clear`); false if none
const uint8_t* bootguard_rejected_mid();          // last rejected manifest id, or nullptr
void bootguard_status(char* out, size_t n);       // one-line plain-language state for the CLI

} // namespace ota
} // namespace mesh
