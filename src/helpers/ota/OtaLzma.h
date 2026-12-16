#pragma once
// Streaming reader for the LZMA wrapper around a detools patch (codec CODEC_DETOOLS_SEQUENTIAL_LZMA).
//
// On the air the payload is an "LZMA alone" stream (13-byte header: props(5) = lc/lp/pb + dict size,
// then the uncompressed size as uint64 LE) whose content is the ordinary detools CRLE patch. The node
// unwraps it while applying, so the detools apply path, its checks and the image_hash gate are unchanged.
// Decoder: LzmaDec from the 7-Zip/LZMA SDK (public domain, src/helpers/ota/lzma/).
//
// RAM: probabilities (~5 KB for lc=0 lp=0) + the dictionary declared in the header. The packagers use a
// 4 KB dictionary; a header asking for more than OTA_LZMA_MAX_DICT is refused (a hostile or corrupt header
// must not be able to exhaust the heap).
#include <stdint.h>
#include <stddef.h>

#ifndef OTA_LZMA_MAX_DICT
#define OTA_LZMA_MAX_DICT (64u * 1024u)
#endif

namespace mesh {
namespace ota {

static const uint8_t OTA_LZMA_HEADER_LEN = 13;

class OtaLzmaReader {
public:
  // Pulls `n` compressed bytes starting at compressed offset `off`; false = I/O error.
  typedef bool (*SourceFn)(void* ctx, uint32_t off, uint8_t* buf, uint32_t n);

  OtaLzmaReader();
  ~OtaLzmaReader();
  // Parse the header and allocate the decoder. `src_len` = total compressed bytes (header included).
  // Returns false on a bad header, an unsupported/too large dictionary, or out of memory.
  bool begin(SourceFn src, void* ctx, uint32_t src_len);
  // Size of the wrapped (uncompressed) stream, from the header. Valid after begin().
  uint32_t unpacked_size() const { return _unpacked; }
  // Decode exactly `n` bytes into `out`. False on corrupt data, early end, or a source error.
  bool read(uint8_t* out, uint32_t n);
  // True once every unpacked byte has been produced and the stream ended cleanly.
  bool finished() const { return _produced == _unpacked; }
  void end();

private:
  bool refill();
  void*    _dec;              // CLzmaDec (kept opaque so the C header stays out of every includer)
  SourceFn _src;
  void*    _ctx;
  uint32_t _src_len, _src_pos;
  uint32_t _unpacked, _produced;
  uint8_t  _in[256];
  uint32_t _in_pos, _in_len;
  bool     _open;
};

} // namespace ota
} // namespace mesh
