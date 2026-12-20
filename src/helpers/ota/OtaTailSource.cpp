#include "OtaTailSource.h"
#include "MotaContainer.h"
#include "MerkleTree.h"
#include "OtaByteIO.h"
#include <SHA256.h>
#include <string.h>
#include <stdlib.h>

namespace mesh {
namespace ota {

static const uint32_t TAIL_MAX_BLOCKS = 512;   // what a node can serve (OtaManager proof-gen scratch)

bool TailMotaSource::open(ReadFn rd, void* ctx, uint32_t slot_size, uint32_t image_len, const char** why,
                          uint32_t sector, bool allow_inplace) {
  _ok = false; _rd = rd; _ctx = ctx;
  const char* dummy; if (!why) why = &dummy;
  *why = "no previous delta in the running slot";
  if (!rd || sector == 0 || image_len == 0 || slot_size < image_len + 13) return false;

  // 1. find the container: bottom-aligned (start == align_down(slot_size - total, sector)), above the image
  uint32_t start = 0, total = 0; bool found = false;
  uint32_t lowest = (image_len + sector - 1) / sector * sector;
  for (uint32_t s = (slot_size - 13) / sector * sector; s >= lowest && s + 13 <= slot_size; s -= sector) {
    uint8_t hdr[8];
    if (!rd(ctx, s, hdr, 8)) return false;
    if (memcmp(hdr, MOTA_MAGIC, 4) == 0) {
      uint32_t t = rd_u32le(hdr + 4);
      if (t >= 13 && (uint64_t)s + t <= slot_size && (slot_size - t) / sector * sector == s) {
        start = s; total = t; found = true; break;
      }
    }
    if (s < sector) break;
  }
  if (!found) return false;

  // 2. manifest: a sequential delta for exactly the image we run
  uint8_t mf[MOTA_MFL];
  MotaManifest m;
  if (!rd(ctx, start + 8, mf, MOTA_MFL) || !mota_parse_manifest(mf, MOTA_MFL, m)) { *why = "bad manifest"; return false; }
  bool seq = m.codec_id == CODEC_DETOOLS_SEQUENTIAL || m.codec_id == CODEC_DETOOLS_SEQUENTIAL_LZMA;
  bool inpl = allow_inplace && (m.codec_id == CODEC_DETOOLS_INPLACE || m.codec_id == CODEC_DETOOLS_INPLACE_LZMA);
  if (m.is_full() || (!seq && !inpl)) {
    *why = allow_inplace ? "not a delta" : "not a sequential delta"; return false;
  }
  if (m.image_size != image_len) { *why = "not the delta of the running firmware"; return false; }
  uint32_t bs = m.block_size();
  if (bs == 0 || bs > 4096 || m.payload_size == 0) { *why = "bad block size"; return false; }
  uint32_t bc = (m.payload_size + bs - 1) / bs;
  uint32_t leaves_off = 8 + MOTA_MFL, payload_off = leaves_off + bc * OTA_HASH_LEN;
  if ((uint64_t)payload_off + m.payload_size + 5 != total) { *why = "bad geometry"; return false; }
  if (bc > TAIL_MAX_BLOCKS) { *why = "too large to serve"; return false; }

  // 3. leaves -> merkle root; every block -> its leaf; payload -> payload_hash
  uint8_t* leaves = (uint8_t*)malloc(bc * OTA_HASH_LEN);
  uint8_t* blk = (uint8_t*)malloc(bs);
  bool ok = leaves && blk && rd(ctx, start + leaves_off, leaves, bc * OTA_HASH_LEN);
  if (ok) {
    uint8_t root[OTA_HASH_LEN]; merkle_root(root, leaves, bc);
    ok = memcmp(root, m.merkle_root, OTA_HASH_LEN) == 0;
    if (!ok) *why = "leaves do not match the root";
  }
  if (ok) {
    SHA256 sha;
    for (uint32_t i = 0; i < bc && ok; i++) {
      uint32_t off = i * bs, n = (off + bs <= m.payload_size) ? bs : m.payload_size - off;
      ok = rd(ctx, start + payload_off + off, blk, n);
      if (!ok) break;
      uint8_t leaf[OTA_HASH_LEN]; merkle_leaf(leaf, blk, n);
      if (memcmp(leaf, leaves + i * OTA_HASH_LEN, OTA_HASH_LEN) != 0) { ok = false; *why = "a block does not match its leaf"; }
      sha.update(blk, n);
    }
    if (ok) {
      uint8_t got[32]; sha.finalize(got, 32);
      uint8_t want[32]; memcpy(want, mf + MOTA_OFF_PAYLOAD_HASH, 32);
      if (memcmp(got, want, 32) != 0) { ok = false; *why = "payload hash mismatch"; }
    }
  }
  // 4. the running image hashes to image_hash: this delta produced the firmware we run
  if (ok) {
    SHA256 sha; uint8_t buf[256];
    for (uint32_t off = 0; off < image_len && ok; ) {
      uint32_t n = image_len - off; if (n > sizeof(buf)) n = sizeof(buf);
      ok = rd(ctx, off, buf, n);
      if (ok) { sha.update(buf, n); off += n; }
    }
    if (ok) {
      uint8_t got[32]; sha.finalize(got, 32);
      if (memcmp(got, m.image_hash, 32) != 0) { ok = false; *why = "not the delta of the running firmware"; }
    }
  }
  free(leaves); free(blk);
  if (!ok) return false;

  memcpy(_d.mid, m.merkle_root, 4);
  _d.target_id = m.target_id; _d.fw_version = m.fw_version; _d.codec_id = m.codec_id; _d.flags = m.flags;
  _d.total_size = total; _d.leaves_off = leaves_off; _d.block_count = bc;
  _d.payload_off = payload_off; _d.payload_size = m.payload_size;
  _start = start; _ok = true; *why = nullptr;
  return true;
}

} // namespace ota
} // namespace mesh
