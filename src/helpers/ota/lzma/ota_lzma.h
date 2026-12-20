// Minimal streaming LZMA decoder for in-place `.mota` deltas wrapped in "LZMA alone" (codec 4,
// CODEC_INPLACE_LZMA). Fixed to the MeshCore packager's settings: lc=0, lp=0, pb=0, dictionary <= 4 KB, real
// unpacked size in the header. RAM: ~8.6 KB (state), no heap. Input: a memory-mapped byte range (flash).
// SINGLE SOURCE OF TRUTH — keep byte-identical with the other copy (bootloader src/, MeshCore src/helpers/ota/lzma/).
#ifndef OTA_LZMA_H_
#define OTA_LZMA_H_
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define OTA_LZMA_DICT_MAX 4096u
#define OTA_LZMA_NPROBS   (0x300 + 12 * 6 + 4 * 64 + 16 + 115 + 514 * 2)

typedef struct {
  const volatile uint8_t* src; const volatile uint8_t* end;   // compressed input still to read
  uint32_t range, code, unpacked, total, pos, pending, rep0, rep1, rep2, rep3;
  unsigned state; int err;
  uint16_t probs[OTA_LZMA_NPROBS];
  uint8_t  dict[OTA_LZMA_DICT_MAX];
} ota_lzma_t;

// Read the 13-byte header and start the range decoder. Set `src`/`end` first. 0 = ok, < 0 = not usable.
int ota_lzma_begin(ota_lzma_t* d);
// Decode up to `n` bytes into `out` (fewer only at the end of the stream). Returns the count, or < 0 on error.
int32_t ota_lzma_read(ota_lzma_t* d, uint8_t* out, uint32_t n);

#ifdef __cplusplus
}
#endif
#endif // OTA_LZMA_H_
