#pragma once

#include <stdint.h>
#include <string.h>

// Read the bootloader's OTA capability marker so the app can decide, BEFORE staging+approving+rebooting,
// whether THIS device's bootloader can actually apply a `.mota`. Without this the app would reboot into a
// bootloader that silently can't apply (stock Adafruit, or an OLDER OTAFIX predating a `.mota` format
// change) and the device would just come back up unchanged.
//
// Mirror of Adafruit_nRF52_Bootloader_OTAFIX/src/ota_bl_info.h — keep byte-identical.
// nRF52 only (the bootloader flash is memory-mapped + readable by the app); a no-op elsewhere.

#if defined(NRF52_PLATFORM)
  #include "OtaFlashLayout_nrf52.h"
#endif

namespace mesh {
namespace ota {

// 16-byte marker: magic[8] "MOTABLDR" + apply_abi(2) + codec_mask(2) + reserved(4).
static const uint8_t OTA_BL_MAGIC[8] = { 'M','O','T','A','B','L','D','R' };

struct OtaBlCaps {
  bool     present = false;
  uint16_t apply_abi = 0;    // max .mota format_ver the bootloader can apply
  uint16_t codec_mask = 0;   // bit i set => can apply codec_id i (in-place delta = bit 2)
  uint8_t  features = 0;     // MOTA_BL_FEAT_* (byte 12; 0 in bootloaders that predate it)
};
// Power-safe apply: the bootloader journals progress (MOTA_NRF52_JOURNAL) and resumes an interrupted apply.
static const uint8_t MOTA_BL_FEAT_JOURNAL = 0x01;
// High staging: the bootloader accepts GPREGRET_OTA_APPLY_HIGH (container below 0xEC000, journal at 0xEC000).
static const uint8_t MOTA_BL_FEAT_HIGH_STAGE = 0x02;

// Scan the bootloader flash region for the marker. Returns {present=false} if not found / non-nRF52.
inline OtaBlCaps ota_bootloader_caps() {
  OtaBlCaps c;
#if defined(NRF52_PLATFORM)
  const uint8_t* lo = (const uint8_t*)(uintptr_t)MOTA_NRF52_BL_START;
  const uint8_t* hi = (const uint8_t*)(uintptr_t)MOTA_NRF52_BL_END;
  for (const uint8_t* p = lo; p + 16 <= hi; p++) {
    if (p[0] != OTA_BL_MAGIC[0] || memcmp(p, OTA_BL_MAGIC, 8) != 0) continue;
    c.present    = true;
    c.apply_abi  = (uint16_t)(p[8]  | ((uint16_t)p[9]  << 8));
    c.codec_mask = (uint16_t)(p[10] | ((uint16_t)p[11] << 8));
    c.features   = p[12];
    break;
  }
#endif
  return c;
}

#if defined(NRF52_PLATFORM)
// Set by the role (repeater/sensor main.cpp) when this firmware keeps 0xD4000..0xED000 free, i.e. creates no
// ExtraFS there. Weak default (OtaApply.cpp): false, so every other build keeps the low layout.
bool mota_nrf52_role_keeps_extrafs_free();
extern "C" uint32_t __flash_arduino_end[];   // nrf52_common.ld: ORIGIN(FLASH) + LENGTH(FLASH) of this build

// Where this device stages a `.mota` (its container ends at/below this): MOTA_NRF52_STAGE_TOP, or
// MOTA_NRF52_STAGE_TOP_HIGH on a repeater/sensor build whose bootloader supports it. Decided once per boot,
// so the store, the prev-delta source and the apply request always agree.
inline uint32_t mota_nrf52_stage_top() {
  static uint32_t top = 0;
  if (!top) {
    const OtaBlCaps bl = ota_bootloader_caps();
    top = mota_nrf52_high_stage_ok(mota_nrf52_role_keeps_extrafs_free(), (uint32_t)(uintptr_t)__flash_arduino_end,
                                   bl.present && (bl.features & MOTA_BL_FEAT_HIGH_STAGE))
            ? MOTA_NRF52_STAGE_TOP_HIGH : MOTA_NRF52_STAGE_TOP;
  }
  return top;
}
#endif // NRF52_PLATFORM

// True if this device's bootloader can apply a .mota of the given format_ver + codec_id.
inline bool ota_bootloader_can_apply(uint8_t format_ver, uint8_t codec_id) {
  OtaBlCaps c = ota_bootloader_caps();
  return c.present && c.apply_abi >= format_ver && (c.codec_mask & (1u << codec_id)) != 0;
}

} // namespace ota
} // namespace mesh
