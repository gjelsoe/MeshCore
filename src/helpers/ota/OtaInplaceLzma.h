#pragma once

#include <stdint.h>

// Codec 4 (CODEC_DETOOLS_INPLACE_LZMA): an nRF52 in-place detools patch wrapped in "LZMA alone", unpacked by the
// bootloader while it applies. The bootloader can only find out that a stream is broken AFTER its commit point
// (-> DFU), so the app decodes the whole payload once before it approves: header settings the bootloader's
// decoder accepts, a clean end at the stated size, and the patch's apply workspace (its memory_size).

namespace mesh {
namespace ota {

struct InplaceLzmaInfo {
  uint32_t patch_len = 0;     // decoded detools patch length
  uint32_t memory_size = 0;   // the patch's --inplace-memory (apply workspace from the app base)
};

// Decode `payload` completely (needs ~8.6 KB of heap for a moment). Returns false if the bootloader could not
// decode it; `why` then names the reason.
bool mota_inplace_lzma_check(const uint8_t* payload, uint32_t len, InplaceLzmaInfo& out, const char** why);

} // namespace ota
} // namespace mesh
