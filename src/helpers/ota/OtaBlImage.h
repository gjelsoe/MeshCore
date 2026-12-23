#pragma once

#include <stdint.h>
#include <string.h>
#include "MotaContainer.h"
#include "Multihash.h"
#include "OtaBlInfo.h"
#include "OtaFormat.h"

// Bootloader images over OTA (codec 5, nRF52): the app's checks before it approves one. They mirror the
// OTAFIX bootloader's own checks (bl_image_check in ota_delta.c), so an image the bootloader would refuse is
// refused here, with a reason, instead of after a reboot. Pure functions: unit-tested on the host.

namespace mesh {
namespace ota {

// Target id of a bootloader image for `board` (the bootloader's BOARD, e.g. "heltec_t096"): sha2-256:4 of
// "bl:" + board, as a LE uint32 — like a firmware target, but never equal to one, so autofetch (own target
// only) never picks up a bootloader.
inline uint32_t ota_bl_target_id(const char* board) {
  uint8_t buf[3 + OTA_BL_BOARD_LEN], h[4];
  size_t n = strnlen(board, OTA_BL_BOARD_LEN);
  memcpy(buf, "bl:", 3); memcpy(buf + 3, board, n);
  mh4(h, buf, 3 + n);
  return (uint32_t)h[0] | ((uint32_t)h[1] << 8) | ((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 24);
}

enum BlImageVerdict : uint8_t {
  BLI_OK = 0,
  BLI_NOT_BL,          // not a full codec-5 .mota of the right size
  BLI_BAD_IMAGE,       // pad not zero, or no valid vector table (stack in RAM, reset handler in the region)
  BLI_NO_MARKER,       // the new bootloader has no (extended) marker: it could not take OTA updates
  BLI_OTHER_BOARD,     // built for another board or SoftDevice
  BLI_NOT_OTA,         // would not apply format 3 in-place deltas with a journal, or take another bootloader
  BLI_RUNNING_OLD,     // the running bootloader does not install bootloader images / has no board name
  BLI_SAME,            // identical to the running bootloader
  BLI_OLDER,           // a lower version than the running one (`ota install force` installs it anyway)
};

inline const char* ota_bl_verdict_text(BlImageVerdict v) {
  switch (v) {
    case BLI_OK:          return "ok";
    case BLI_NOT_BL:      return "not a bootloader image";
    case BLI_BAD_IMAGE:   return "bootloader image is damaged (pad / vector table)";
    case BLI_NO_MARKER:   return "new bootloader has no OTA marker (could not take OTA updates)";
    case BLI_OTHER_BOARD: return "bootloader is for another board or SoftDevice";
    case BLI_NOT_OTA:     return "new bootloader could not apply OTA deltas";
    case BLI_RUNNING_OLD: return "this bootloader cannot install bootloader images";
    case BLI_SAME:        return "already running this bootloader";
    case BLI_OLDER:       return "older than this bootloader (`ota install force`)";
  }
  return "?";
}

// `m` is a parsed .mota (image hash checked separately: mota_check_image_hash_full). `running` is the marker
// of the bootloader on this device, `running_img` its region (MOTA_BL_IMAGE_SIZE bytes) or null. allow_older
// skips only the version check (the bootloader itself has none); a version of 0 is unknown and never "older".
inline BlImageVerdict ota_bl_image_check(const MotaManifest& m, const OtaBlCaps& running, const uint8_t* running_img,
                                         OtaBlCaps* image_caps = nullptr, bool allow_older = false) {
  if (m.codec_id != CODEC_BOOTLOADER || !m.is_full() || !m.payload || m.image_size != MOTA_BL_IMAGE_SIZE
      || m.payload_size != MOTA_BL_IMAGE_PAD + MOTA_BL_IMAGE_SIZE) return BLI_NOT_BL;
  if (!running.present || !(running.codec_mask & (1u << CODEC_BOOTLOADER)) || !(running.features & MOTA_BL_FEAT_EXT))
    return BLI_RUNNING_OLD;
  for (uint32_t i = 0; i < MOTA_BL_IMAGE_PAD; i++) if (m.payload[i]) return BLI_BAD_IMAGE;
  const uint8_t* img = m.payload + MOTA_BL_IMAGE_PAD;
  const uint32_t sp  = (uint32_t)img[0] | ((uint32_t)img[1] << 8) | ((uint32_t)img[2] << 16) | ((uint32_t)img[3] << 24);
  const uint32_t rst = (uint32_t)img[4] | ((uint32_t)img[5] << 8) | ((uint32_t)img[6] << 16) | ((uint32_t)img[7] << 24);
  if (sp <= 0x20000000u || sp > 0x20040000u || !(rst & 1u)
      || (rst & ~1u) < 0xF4000u || (rst & ~1u) >= 0xF4000u + MOTA_BL_IMAGE_SIZE) return BLI_BAD_IMAGE;
  const OtaBlCaps c = ota_bl_caps_parse(img, MOTA_BL_IMAGE_SIZE);
  if (image_caps) *image_caps = c;
  if (!c.present || !(c.features & MOTA_BL_FEAT_EXT)) return BLI_NO_MARKER;
  if (strncmp(c.board, running.board, OTA_BL_BOARD_LEN) != 0 || c.sd_version != running.sd_version) return BLI_OTHER_BOARD;
  if (c.apply_abi < MOTA_FORMAT_VER || !(c.codec_mask & (1u << CODEC_DETOOLS_INPLACE))
      || !(c.codec_mask & (1u << CODEC_BOOTLOADER)) || !(c.features & MOTA_BL_FEAT_JOURNAL)) return BLI_NOT_OTA;
  if (running_img && memcmp(img, running_img, MOTA_BL_IMAGE_SIZE) == 0) return BLI_SAME;
  if (!allow_older && c.bl_version && running.bl_version && c.bl_version < running.bl_version) return BLI_OLDER;
  return BLI_OK;
}

} // namespace ota
} // namespace mesh
