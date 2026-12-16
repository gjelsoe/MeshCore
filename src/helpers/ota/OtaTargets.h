#pragma once
#include <stdint.h>
#include <string.h>
#include "Utils.h"   // mesh::Utils::sha256

// target_id = sha2-256:4 of the PlatformIO env name (LE uint32); 4 bytes on the air, never the name.
// The firmware no longer carries an id -> name table for every OTA env (that cost ~16 KB of flash in every
// build and had to be regenerated whenever an env was added). A build knows only its OWN env name
// (MOTA_ENV_NAME, defined by tools/mota/pio_endf.py); any other id is shown as hex, and
// `tools/mota/gen_targets.py <id>` names it on the host.

namespace mesh { namespace ota {

// target_id -> env name if it is this build's own env, else nullptr.
inline const char* ota_target_env_name(uint32_t target_id) {
#ifdef MOTA_ENV_NAME
  static uint32_t own = 0;
  if (own == 0) {
    uint8_t h[4];
    mesh::Utils::sha256(h, sizeof h, (const uint8_t*)MOTA_ENV_NAME, (int)strlen(MOTA_ENV_NAME));
    own = (uint32_t)h[0] | ((uint32_t)h[1] << 8) | ((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 24);
  }
  if (target_id != 0 && target_id == own) return MOTA_ENV_NAME;
#else
  (void)target_id;
#endif
  return nullptr;
}

} } // namespace mesh::ota
