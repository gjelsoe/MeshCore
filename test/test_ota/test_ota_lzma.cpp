// LZMA wrapper (codec CODEC_DETOOLS_SEQUENTIAL_LZMA): unwrap with OtaLzmaReader, apply with detools, compare.
#include <gtest/gtest.h>
#include <string.h>
#include <vector>
#include "helpers/ota/OtaLzma.h"
#include "lzma_vectors.h"
extern "C" {
#include "helpers/ota/detools/detools.h"
}
using namespace mesh::ota;

namespace {
struct Src { const uint8_t* p; uint32_t len; uint32_t max_chunk = 0xFFFFFFFF; int reads = 0; };
bool src_read(void* ctx, uint32_t off, uint8_t* buf, uint32_t n) {
  Src* s = (Src*)ctx; s->reads++;
  if (off + n > s->len || n > s->max_chunk) return false;
  memcpy(buf, s->p + off, n); return true;
}
// detools callbacks: from = LZV_OLD in RAM, patch = the LZMA reader, to = a vector
struct Apply { OtaLzmaReader* lz; size_t from_pos = 0; std::vector<uint8_t> out; };
int a_from_read(void* a, uint8_t* buf, size_t n) { Apply* x = (Apply*)a; if (x->from_pos + n > sizeof(LZV_OLD)) return -1; memcpy(buf, LZV_OLD + x->from_pos, n); x->from_pos += n; return 0; }
int a_from_seek(void* a, int off) { Apply* x = (Apply*)a; x->from_pos += off; return 0; }
int a_patch_read(void* a, uint8_t* buf, size_t n) { return ((Apply*)a)->lz->read(buf, (uint32_t)n) ? 0 : -1; }
int a_to_write(void* a, const uint8_t* buf, size_t n) { Apply* x = (Apply*)a; x->out.insert(x->out.end(), buf, buf + n); return 0; }
}

TEST(OtaLzma, UnwrapsToTheExactDetoolsPatchInOddChunks) {
  Src s{LZV_WRAPPED, sizeof(LZV_WRAPPED)};
  OtaLzmaReader r;
  ASSERT_TRUE(r.begin(src_read, &s, s.len));
  ASSERT_EQ(r.unpacked_size(), sizeof(LZV_PATCH));
  std::vector<uint8_t> got(sizeof(LZV_PATCH));
  uint32_t done = 0, step = 1;
  while (done < got.size()) {                               // 1,2,3,...-byte reads (detools asks for tiny ones)
    uint32_t n = std::min<uint32_t>(step++, (uint32_t)got.size() - done);
    ASSERT_TRUE(r.read(got.data() + done, n)) << "at " << done;
    done += n;
  }
  EXPECT_TRUE(r.finished());
  EXPECT_EQ(0, memcmp(got.data(), LZV_PATCH, sizeof(LZV_PATCH)));
  uint8_t extra;
  EXPECT_FALSE(r.read(&extra, 1));                          // nothing past the declared size
}

TEST(OtaLzma, FullChainThroughDetoolsRebuildsTheNewImage) {
  Src s{LZV_WRAPPED, sizeof(LZV_WRAPPED)};
  OtaLzmaReader r;
  ASSERT_TRUE(r.begin(src_read, &s, s.len));
  Apply a; a.lz = &r;
  int rc = detools_apply_patch_callbacks(a_from_read, a_from_seek, a_patch_read, r.unpacked_size(), a_to_write, &a);
  ASSERT_EQ(rc, (int)sizeof(LZV_NEW));
  ASSERT_EQ(a.out.size(), sizeof(LZV_NEW));
  EXPECT_EQ(0, memcmp(a.out.data(), LZV_NEW, sizeof(LZV_NEW)));
}

TEST(OtaLzma, RefusesCorruptTruncatedAndOversizedStreams) {
  {   // a dictionary above OTA_LZMA_MAX_DICT is refused before any allocation
    Src s{LZV_BIGDICT, sizeof(LZV_BIGDICT)};
    OtaLzmaReader r; EXPECT_FALSE(r.begin(src_read, &s, s.len));
  }
  {   // truncated: decoding must fail, never hang or over-read
    Src s{LZV_WRAPPED, sizeof(LZV_WRAPPED) - 20};
    OtaLzmaReader r; ASSERT_TRUE(r.begin(src_read, &s, s.len));
    std::vector<uint8_t> got(r.unpacked_size());
    EXPECT_FALSE(r.read(got.data(), (uint32_t)got.size()));
  }
  {   // a flipped byte in the body: either a decode error or different output (detools + image_hash catch it)
    std::vector<uint8_t> bad(LZV_WRAPPED, LZV_WRAPPED + sizeof(LZV_WRAPPED));
    bad[bad.size() / 2] ^= 0x40;
    Src s{bad.data(), (uint32_t)bad.size()};
    OtaLzmaReader r; ASSERT_TRUE(r.begin(src_read, &s, s.len));
    std::vector<uint8_t> got(r.unpacked_size());
    bool ok = r.read(got.data(), (uint32_t)got.size());
    EXPECT_TRUE(!ok || memcmp(got.data(), LZV_PATCH, got.size()) != 0);
  }
  {   // header too short / zero size
    uint8_t h[13] = {0x5d, 0, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    Src s{h, sizeof(h)}; OtaLzmaReader r; EXPECT_FALSE(r.begin(src_read, &s, s.len));
    Src s2{h, 5}; OtaLzmaReader r2; EXPECT_FALSE(r2.begin(src_read, &s2, s2.len));
  }
}
