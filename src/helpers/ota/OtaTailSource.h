#pragma once

#include <stdint.h>
#include "OtaFormat.h"
#include "OtaSource.h"

// The delta that produced the RUNNING firmware, still lying in the tail of the running slot.
//
// ESP32 A/B: a sequential delta (codec 1 / 3) is staged bottom-aligned in the inactive slot and decoded into
// [0, image_size) of that same slot (esp_ota_begin erases only that range), which then becomes the running
// slot — and nothing writes the running slot afterwards. So after an update the small delta is still there.
// Serving it read-only lets neighbours that still run the old base fetch the delta from this node (instead of
// the origin), and it costs no flash or RAM beyond the usual source view.
//
// open() finds the container and accepts it only if it is EXACTLY the update this node runs: a sequential
// delta whose image_size and image_hash (sha2-256:32 of BODY‖EndF) equal the running image, whose leaves
// reproduce the merkle root, whose every block matches its leaf, and whose payload hashes to payload_hash.
// Portable (a read callback over the slot), so it is unit-tested natively.
//
// nRF52 (single slot, in-place delta): the `.mota` is staged bottom-aligned below the bootloader journal, above the
// bootloader's apply workspace, and the bootloader only clears its approval after applying — so the container
// usually survives the update too. There the "slot" is [APP_BASE, STAGE_TOP) and open() is called with
// allow_inplace. The same checks apply, ending with "the running image hashes to image_hash", so a container that
// was damaged, or that is a different update than the one now running, is never served.
// The local approval marker is never passed on: read() serves those 4 bytes as "not approved" (0xFF).

namespace mesh {
namespace ota {

class TailMotaSource : public MotaSource {
public:
  typedef bool (*ReadFn)(void* ctx, uint32_t off, uint8_t* buf, uint32_t len);
  // slot_size: size of the running slot; image_len: the running image (BODY‖EndF, from its EndF trailer).
  // sector: the staging alignment (ESP32 flash sector). Returns false and a reason when there is nothing to serve.
  bool open(ReadFn rd, void* ctx, uint32_t slot_size, uint32_t image_len, const char** why,
            uint32_t sector = 4096, bool allow_inplace = false);
  bool active() const { return _ok; }
  void close() { _ok = false; }     // nRF52: the staging area is about to be reused by a new download
  const uint8_t* mid() const { return _d.mid; }
  const MotaDesc& desc() const { return _d; }

  uint8_t count() override { return _ok ? 1 : 0; }
  bool describe(uint8_t idx, MotaDesc& out) override {
    if (!_ok || idx != 0) return false;
    out = _d; return true;
  }
  bool read(uint8_t idx, uint32_t off, uint8_t* buf, uint32_t len) override {
    if (!_ok || idx != 0 || (uint64_t)off + len > _d.total_size) return false;
    if (!_rd(_ctx, _start + off, buf, len)) return false;
    const uint32_t a0 = 8 + MOTA_OFF_APPROVAL, a1 = a0 + 4;      // our own approval state is not for others
    for (uint32_t i = (off > a0 ? off : a0); i < a1 && i < off + len; i++) buf[i - off] = 0xFF;
    return true;
  }

private:
  bool      _ok = false;
  ReadFn    _rd = nullptr;
  void*     _ctx = nullptr;
  uint32_t  _start = 0;      // container offset within the slot
  MotaDesc  _d;
};

} // namespace ota
} // namespace mesh
