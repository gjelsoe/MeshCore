#pragma once

#include <stdint.h>
#include <stdio.h>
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

// Marker: magic[8] "MOTABLDR" + apply_abi(2) + codec_mask(2) + features(1) + reserved(3), and with
// MOTA_BL_FEAT_EXT: sd_version(2) + release(2) + bl_version(4) + board[24] (48 bytes in all).
static const uint8_t OTA_BL_MAGIC[8] = { 'M','O','T','A','B','L','D','R' };
static const uint32_t OTA_BL_MARKER_LEN = 16, OTA_BL_MARKER_EXT_LEN = 48, OTA_BL_BOARD_LEN = 24;

struct OtaBlCaps {
  bool     present = false;
  uint16_t apply_abi = 0;    // max .mota format_ver the bootloader can apply
  uint16_t codec_mask = 0;   // bit i set => can apply codec_id i (in-place delta = bit 2)
  uint8_t  features = 0;     // MOTA_BL_FEAT_* (byte 12; 0 in bootloaders that predate it, and in foreign markers)
  // The marker was found but byte 12 is not ours: another OTAFIX fork (mikecarper's feature/ota-delta-apply)
  // uses the same magic with byte 12 = storage flags and GPREGRET 0x6B = "install a bootloader". We know a
  // marker is ours by codec bit 4 (in-place + LZMA), which every bootloader with these features sets and that
  // fork never does. A foreign marker gets features 0: low staging, 0x6A, codec 2 only.
  bool     foreign = false;
  // only with MOTA_BL_FEAT_EXT (else 0 / ""):
  uint16_t sd_version = 0;   // SoftDevice the bootloader is built for, e.g. 0x0611 = S140 6.1.1
  uint32_t bl_version = 0;   // (major << 16) | (minor << 8) | patch
  uint16_t release = 0;      // OTAFIX "-motaX.Y.Z": (X << 8) | (Y << 4) | Z; 0 = unknown (all before mota3.2.4)
  char     board[OTA_BL_BOARD_LEN + 1] = {0};   // its BOARD (make BOARD=...), e.g. "heltec_t096"
};
// Power-safe apply: the bootloader journals progress (MOTA_NRF52_JOURNAL) and resumes an interrupted apply.
static const uint8_t MOTA_BL_FEAT_JOURNAL = 0x01;
// High staging: the bootloader accepts GPREGRET_OTA_APPLY_HIGH (container below 0xEC000, journal at 0xEC000).
static const uint8_t MOTA_BL_FEAT_HIGH_STAGE = 0x02;
// The marker carries sd_version / bl_version / board (a bootloader image is checked against them, codec 5).
static const uint8_t MOTA_BL_FEAT_EXT = 0x04;

// Find the marker in a bootloader image (`len` bytes) and parse it. Returns {present=false} if there is none.
inline OtaBlCaps ota_bl_caps_parse(const uint8_t* img, uint32_t len) {
  OtaBlCaps c;
  for (uint32_t i = 0; i + OTA_BL_MARKER_LEN <= len; i++) {
    const uint8_t* p = img + i;
    if (p[0] != OTA_BL_MAGIC[0] || memcmp(p, OTA_BL_MAGIC, 8) != 0) continue;
    c.present    = true;
    c.apply_abi  = (uint16_t)(p[8]  | ((uint16_t)p[9]  << 8));
    c.codec_mask = (uint16_t)(p[10] | ((uint16_t)p[11] << 8));
    c.features   = p[12];
    if (!(c.codec_mask & (1u << 4))) {          // not our byte 12 (see `foreign`)
      c.foreign  = c.features != 0;
      c.features = 0;
    }
    if ((c.features & MOTA_BL_FEAT_EXT) && i + OTA_BL_MARKER_EXT_LEN <= len) {
      c.sd_version = (uint16_t)(p[16] | ((uint16_t)p[17] << 8));
      c.release    = (uint16_t)(p[18] | ((uint16_t)p[19] << 8));
      c.bl_version = (uint32_t)p[20] | ((uint32_t)p[21] << 8) | ((uint32_t)p[22] << 16) | ((uint32_t)p[23] << 24);
      memcpy(c.board, p + 24, OTA_BL_BOARD_LEN); c.board[OTA_BL_BOARD_LEN] = 0;
    } else {
      c.features &= (uint8_t)~MOTA_BL_FEAT_EXT;   // cut off at the end of the image: treat as an older marker
    }
    break;
  }
  return c;
}

// "0.9.2", or "0.9.2-mota3.2.4" when the marker has a release. `out` needs OTA_BL_VERSION_STR bytes.
static const size_t OTA_BL_VERSION_STR = 32;
inline const char* ota_bl_version_str(const OtaBlCaps& c, char* out) {
  int n = snprintf(out, OTA_BL_VERSION_STR, "%u.%u.%u", (unsigned)(c.bl_version >> 16) & 0xFF,
                   (unsigned)(c.bl_version >> 8) & 0xFF, (unsigned)c.bl_version & 0xFF);
  if (c.release) snprintf(out + n, OTA_BL_VERSION_STR - n, "-mota%u.%u.%u", (unsigned)c.release >> 8,
                          ((unsigned)c.release >> 4) & 0xF, (unsigned)c.release & 0xF);
  return out;
}

// True if bootloader `a` is older than `b`: the version first, then the release (several releases share one
// version). A 0 (unknown) is never older or newer.
inline bool ota_bl_older(const OtaBlCaps& a, const OtaBlCaps& b) {
  if (!a.bl_version || !b.bl_version) return false;
  if (a.bl_version != b.bl_version) return a.bl_version < b.bl_version;
  return a.release && b.release && a.release < b.release;
}

// Scan the bootloader flash region for the marker. Returns {present=false} if not found / non-nRF52.
inline OtaBlCaps ota_bootloader_caps() {
#if defined(NRF52_PLATFORM)
  return ota_bl_caps_parse((const uint8_t*)(uintptr_t)MOTA_NRF52_BL_START, MOTA_NRF52_BL_END - MOTA_NRF52_BL_START);
#else
  return OtaBlCaps();
#endif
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
