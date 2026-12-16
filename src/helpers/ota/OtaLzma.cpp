#include "OtaLzma.h"
// Built for ESP32 (which links lzma/LzmaDec.c, see platformio.ini) and the host tests. nRF52 builds every
// helpers/ota/*.cpp but applies in the bootloader and does not link the decoder.
#if defined(ESP32_PLATFORM) || !defined(ARDUINO)
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "lzma/LzmaDec.h"
}

namespace mesh {
namespace ota {

static void* lz_alloc(ISzAllocPtr, size_t size) { return malloc(size); }
static void  lz_free(ISzAllocPtr, void* p) { free(p); }
static const ISzAlloc g_lz_alloc = { lz_alloc, lz_free };

OtaLzmaReader::OtaLzmaReader()
  : _dec(nullptr), _src(nullptr), _ctx(nullptr), _src_len(0), _src_pos(0), _unpacked(0), _produced(0),
    _in_pos(0), _in_len(0), _open(false) {}

OtaLzmaReader::~OtaLzmaReader() { end(); }

bool OtaLzmaReader::begin(SourceFn src, void* ctx, uint32_t src_len) {
  end();
  _src = src; _ctx = ctx; _src_len = src_len; _src_pos = 0; _produced = 0; _in_pos = _in_len = 0;
  if (!src || src_len < OTA_LZMA_HEADER_LEN) return false;
  uint8_t hdr[OTA_LZMA_HEADER_LEN];
  if (!_src(_ctx, 0, hdr, OTA_LZMA_HEADER_LEN)) return false;
  _src_pos = OTA_LZMA_HEADER_LEN;

  CLzmaProps props;
  if (LzmaProps_Decode(&props, hdr, LZMA_PROPS_SIZE) != SZ_OK) return false;
  if (props.dicSize > OTA_LZMA_MAX_DICT) return false;            // refuse a heap-exhausting header
  // uncompressed size: uint64 LE; "unknown" (all 0xFF) is not allowed — detools needs the exact size
  uint64_t sz = 0;
  for (int i = 7; i >= 0; i--) sz = (sz << 8) | hdr[LZMA_PROPS_SIZE + i];
  if (sz == 0 || sz > 0xFFFFFFFFull) return false;
  _unpacked = (uint32_t)sz;

  CLzmaDec* d = (CLzmaDec*)malloc(sizeof(CLzmaDec));
  if (!d) return false;
  LzmaDec_CONSTRUCT(d);
  if (LzmaDec_Allocate(d, hdr, LZMA_PROPS_SIZE, &g_lz_alloc) != SZ_OK) { free(d); return false; }
  LzmaDec_Init(d);
  _dec = d; _open = true;
  return true;
}

bool OtaLzmaReader::refill() {
  if (_src_pos >= _src_len) return false;
  uint32_t n = _src_len - _src_pos;
  if (n > sizeof(_in)) n = sizeof(_in);
  if (!_src(_ctx, _src_pos, _in, n)) return false;
  _src_pos += n; _in_pos = 0; _in_len = n;
  return true;
}

bool OtaLzmaReader::read(uint8_t* out, uint32_t n) {
  if (!_open || n > _unpacked - _produced) return false;
  CLzmaDec* d = (CLzmaDec*)_dec;
  while (n > 0) {
    if (_in_pos == _in_len && _src_pos < _src_len && !refill()) return false;
    SizeT out_len = n, in_len = _in_len - _in_pos;
    ELzmaStatus status;
    // FINISH_ANY: the size comes from the header; an optional end marker after the last byte is never read
    // (the reconstructed image is verified against the signed image_hash anyway)
    if (LzmaDec_DecodeToBuf(d, out, &out_len, _in + _in_pos, &in_len, LZMA_FINISH_ANY, &status) != SZ_OK) return false;
    _in_pos += (uint32_t)in_len; out += out_len; n -= (uint32_t)out_len; _produced += (uint32_t)out_len;
    if (out_len == 0 && in_len == 0) {
      // No progress. The only recoverable cause is an empty input buffer with more source left (the loop
      // head refills it); anything else — truncated source, the stream ended early, a decoder state that
      // consumes nothing — must fail here, or this loop would spin forever inside `ota install`.
      (void)status;
      if (!(_in_pos == _in_len && _src_pos < _src_len)) return false;
    }
  }
  return true;
}

void OtaLzmaReader::end() {
  if (_dec) { LzmaDec_Free((CLzmaDec*)_dec, &g_lz_alloc); free(_dec); _dec = nullptr; }
  _open = false;
}

} // namespace ota
} // namespace mesh

#endif  // ESP32_PLATFORM || !ARDUINO
