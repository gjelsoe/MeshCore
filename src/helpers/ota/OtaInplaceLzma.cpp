#include "OtaInplaceLzma.h"
#include "OtaFlashLayout_nrf52.h"   // mota_inplace_memory_size (detools header varint)
#include "lzma/ota_lzma.h"          // the bootloader's own decoder (byte-identical copy)
#include <stdlib.h>

namespace mesh {
namespace ota {

bool mota_inplace_lzma_check(const uint8_t* payload, uint32_t len, InplaceLzmaInfo& out, const char** why) {
  out = InplaceLzmaInfo();
  ota_lzma_t* d = (ota_lzma_t*)malloc(sizeof(ota_lzma_t));
  if (!d) { *why = "no memory to check the LZMA stream"; return false; }
  d->src = payload; d->end = payload + len;
  bool ok = false;
  if (ota_lzma_begin(d) != 0) {
    *why = "LZMA header not supported by the bootloader";
  } else {
    uint8_t buf[256];
    uint32_t got = 0;
    for (;;) {
      int32_t n = ota_lzma_read(d, buf, sizeof(buf));
      if (n < 0) { *why = "LZMA stream is broken"; break; }
      if (got == 0) out.memory_size = mota_inplace_memory_size(buf, (uint32_t)n);   // patch header first
      got += (uint32_t)n;
      if ((uint32_t)n < sizeof(buf)) break;                    // end of the stream
    }
    if (got == d->unpacked && got > 0 && !d->err) {
      out.patch_len = got;
      ok = out.memory_size != 0;
      if (!ok) *why = "not a detools in-place patch inside the LZMA stream";
    } else if (got != d->unpacked) {
      *why = "LZMA stream shorter than its header says";
    }
  }
  free(d);
  return ok;
}

} // namespace ota
} // namespace mesh
