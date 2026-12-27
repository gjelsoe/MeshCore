#pragma once

#include <stdint.h>
#include <string.h>
#include "MotaContainer.h"
#include "FirmwareInfo.h"

// Autofetch fit decision (pure, unit-tested): would it make sense for THIS node to download `m` on its own?
// Operator paths (`ota get`, `ota update`, a nudge) do not go through this — they are deliberate.
//
//   FIT_WRONG_BASE         a delta built from other firmware than the one we run: it can never apply
//   FIT_SAME_IMAGE         exactly the image we already run
//   FIT_OLDER              a lower version than ours
//   FIT_SAME_VERSION_FULL  a FULL image of our own version. That is almost always just a neighbour's running
//                          firmware (every node offers its own image): with `autofetch any`, two nodes on the
//                          same version but different builds would each download the other's ~1 MB image.
//                          A same-version DELTA with our base is a deliberate rebuild for us and still fits.
//   FIT_NO_FULL            a FULL image on a node that cannot install one (nRF52: a single slot, in-place deltas)

namespace mesh {
namespace ota {

enum FitVerdict : uint8_t { FIT_OK = 0, FIT_WRONG_BASE, FIT_SAME_IMAGE, FIT_OLDER, FIT_SAME_VERSION_FULL, FIT_NO_FULL };

// One or two words for `ota ls` ("[skipped: older]").
inline const char* ota_fit_short(uint8_t v) {
  switch (v) {
    case FIT_WRONG_BASE:        return "other base";
    case FIT_SAME_IMAGE:        return "same fw";
    case FIT_OLDER:             return "older";
    case FIT_SAME_VERSION_FULL: return "same version";
    case FIT_NO_FULL:           return "full image";
    case 0xFE:                  return "other one ready";   // OTA_UNFIT_STAGED_BETTER (OtaManager.h)
    default:                    return "no fit";
  }
}

// self_root4: first 4 bytes of our own image's merkle root (its manifest id), or nullptr if not known yet.
// full_ok: this platform can install a FULL image.
inline FitVerdict ota_fit_verdict(const MotaManifest& m, const SelfFwInfo& self, const uint8_t* self_root4,
                                  bool full_ok = true) {
  if (!full_ok && m.codec_id == CODEC_FULL) return FIT_NO_FULL;
  if (!self.valid) return FIT_OK;                                    // unknown self: no basis to refuse
  if (m.codec_id == CODEC_BOOTLOADER) return FIT_OK;                 // not the app: its version and root don't compare
  if (!m.is_full() && memcmp(self.body_hash, m.base_hash, 8) != 0) return FIT_WRONG_BASE;
  if (self_root4 && memcmp(self_root4, m.merkle_root, 4) == 0) return FIT_SAME_IMAGE;
  if (m.fw_version && self.fw_version) {                             // 0 = no version info (dev build)
    if (m.fw_version < self.fw_version) return FIT_OLDER;
    if (m.is_full() && m.fw_version == self.fw_version) return FIT_SAME_VERSION_FULL;
  }
  return FIT_OK;
}

} // namespace ota
} // namespace mesh
