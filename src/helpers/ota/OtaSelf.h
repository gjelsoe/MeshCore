#pragma once

#include "FirmwareInfo.h"

// Device-side accessor for the running firmware's own image (to read its EndF trailer).
// Per-platform: ESP32 memory-maps the running app partition; other platforms TBD (nRF52 uses the
// bootloader-apply path, so its app-region wiring lands with that work). Not compiled on the native
// host — the portable scan logic in FirmwareInfo.{h,cpp} is what gets unit-tested there.

namespace mesh {
namespace ota {

// Locate this firmware's EndF trailer in its own flash image. Returns false if unsupported on this
// platform or no valid EndF is present (e.g. firmware built without the EndF build hook).
bool ota_self_firmware(SelfFwInfo& out);

// Read `len` bytes of the running firmware image at offset `off` (ESP32: running partition via
// esp_partition_read; nRF52: memory-mapped app region). false on unsupported platforms.
bool ota_self_read(uint32_t off, uint8_t* buf, uint32_t len);

// Compute (once) + cache our running firmware's manifest + merkle leaves in `c`, then serve it from
// flash as a full `.mota` (payload read on demand per block; only metadata held in RAM). Returns false
// if no EndF / image too big / OOM. Device platforms only.
struct OtaContext;
bool ota_serve_self(OtaContext& c, uint32_t fw_version);   // target = this node's own (c.manager.target())

// ESP32: find the delta that produced the running firmware in the tail of the running slot, verify it
// (TailMotaSource) and keep serving it, so neighbours still on the old base fetch it from this node.
// Sets c.tail_why on failure. Other platforms: false.
bool ota_open_tail(OtaContext& c);

// nRF52: the update the bootloader refused on the last attempt. The container is still staged, the
// bootloader cleared its approval (APRV -> 00000000, it does that on a refusal and at its commit point), and
// we still run the firmware it was built from, so it was NOT applied. Its mid goes into `mid_out`; the caller
// blocks it from automatic installs (autofetch / autoinstall / nudge), so a refused update is never retried
// in a reboot loop. Works from flash alone, so it still holds after later reboots. Other platforms: false.
bool ota_failed_install(OtaContext& c, uint8_t mid_out[4]);

} // namespace ota
} // namespace mesh
