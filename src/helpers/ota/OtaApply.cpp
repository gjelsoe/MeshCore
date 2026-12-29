#include "OtaApply.h"
#include "OtaFormat.h"
#include "MotaContainer.h"
#include "Identity.h"
#include <string.h>

#if defined(ESP32_PLATFORM)
  #include <SHA256.h>            // rweather streaming SHA-256 (for hashing the slot in chunks)
  #include "esp_ota_ops.h"
  #include "esp_partition.h"
  #include "esp_system.h"
  extern "C" {
    #include "detools/detools.h" // vendored detools 0.53.0 embeddable decoder (CRLE-only build)
    #include "OtaLzma.h"          // LZMA wrapper around the detools patch (CODEC_DETOOLS_SEQUENTIAL_LZMA)
  }
  #include "OtaStoreFlashEsp32.h"   // flash-staged container (delta patch / full image in the slot)
  #include "OtaSelf.h"              // SelfFwInfo / ota_self_firmware (running-image base_hash gate)
#elif defined(NRF52_PLATFORM)
  #include "OtaVerify.h"
  #include "OtaSelf.h"
  #include "OtaFlashLayout_nrf52.h"
  #include "OtaBlInfo.h"            // read the bootloader capability marker before arming an apply
  #include "OtaInplaceLzma.h"       // codec 4: decode the LZMA stream once before approving
  #include "OtaBlImage.h"           // codec 5: checks on a new bootloader image before approving it
  #include "flash/flash_nrf5x.h"  // Adafruit core internal-flash driver (has its own extern "C")
  #include "nrf.h"
  #include "nrf_soc.h"
  #include "nrf_sdm.h"
#endif

namespace mesh {
namespace ota {

#if defined(ESP32_PLATFORM)

// --- detools callback context -----------------------------------------------------------------
// The delta base is the running OTA slot; the reconstructed image is streamed into the inactive slot
// via esp_ota_write (sequential, append-only -- matches detools' sequential output ordering) and
// hashed on the fly so we can check it against the signed manifest image_hash before arming.
struct DetoolsCtx {
  const esp_partition_t* base;    // delta base (running image), read at absolute `from_pos`
  long           from_pos;        // absolute byte offset into `base`
  OtaStoreFlashEsp32* store;      // staged container; patch = payload region [patch_base, +patch_len)
  uint32_t       patch_base;      // container offset where the payload (patch) begins
  uint32_t       patch_len;
  uint32_t       patch_pos;
  OtaLzmaReader* lz = nullptr;    // codec 3: the payload is LZMA-wrapped; detools reads the unwrapped patch
  esp_ota_handle_t out;           // inactive slot write handle
  SHA256*        sha;             // running hash of the reconstructed output
  uint32_t       out_pos;         // #bytes written to the output slot
  bool           io_ok;
};

static int dt_from_read(void* arg, uint8_t* buf, size_t size) {
  DetoolsCtx* c = (DetoolsCtx*)arg;
  if (c->from_pos < 0 || (uint32_t)(c->from_pos) + size > c->base->size) return -DETOOLS_IO_FAILED;
  if (esp_partition_read(c->base, (size_t)c->from_pos, buf, size) != ESP_OK) { c->io_ok = false; return -DETOOLS_IO_FAILED; }
  c->from_pos += (long)size;
  return DETOOLS_OK;
}
static int dt_from_seek(void* arg, int offset) {          // detools uses relative seeks
  DetoolsCtx* c = (DetoolsCtx*)arg;
  c->from_pos += offset;
  if (c->from_pos < 0 || (uint32_t)c->from_pos > c->base->size) return -DETOOLS_IO_FAILED;
  return DETOOLS_OK;
}
// Raw access to the staged payload bytes (the compressed stream for codec 3).
static bool dt_payload_read(void* arg, uint32_t off, uint8_t* buf, uint32_t n) {
  DetoolsCtx* c = (DetoolsCtx*)arg;
  if (off + n > c->patch_len) return false;
  if (!c->store->read(c->patch_base + off, buf, n)) { c->io_ok = false; return false; }
  return true;
}
static int dt_patch_read(void* arg, uint8_t* buf, size_t size) {
  DetoolsCtx* c = (DetoolsCtx*)arg;
  if (c->lz) return c->lz->read(buf, (uint32_t)size) ? DETOOLS_OK : -DETOOLS_IO_FAILED;
  if (c->patch_pos + size > c->patch_len) return -DETOOLS_IO_FAILED;
  if (!c->store->read(c->patch_base + c->patch_pos, buf, size)) { c->io_ok = false; return -DETOOLS_IO_FAILED; }
  c->patch_pos += (uint32_t)size;
  return DETOOLS_OK;
}
static int dt_to_write(void* arg, const uint8_t* buf, size_t size) {
  DetoolsCtx* c = (DetoolsCtx*)arg;
  if (esp_ota_write(c->out, buf, size) != ESP_OK) { c->io_ok = false; return -DETOOLS_IO_FAILED; }
  c->sha->update(buf, size);
  c->out_pos += (uint32_t)size;
  return DETOOLS_OK;
}

// Apply the `.mota` staged in the inactive slot by OtaStoreFlashEsp32 (no contiguous RAM copy).
//   FULL: the payload was streamed straight to slot offset 0 during the fetch -> hash the slot image
//         and compare to the signed image_hash, then arm. No decode, no copy.
//   DELTA (sequential): base = the running slot; the patch is read from the staged payload region (the
//         slot's bottom); the reconstructed image is written to the inactive slot via esp_ota_write and
//         hashed vs image_hash. esp_ota_begin only erases [0, image_size], which the fetch-time fit
//         check kept below the bottom-staged container, so the patch survives while we decode over it.
// The result is verified (signature/trust up front, image_hash after) and the slot armed; the caller
// reboots once the confirmation reply has gone out.
bool ota_apply_detools_mota(OtaStoreFlashEsp32& store, const SignerAllowlist& allow, ApplyState& st, char* msg) {
  st = ApplyState();
  const esp_partition_t* slot = store.partition();
  if (!slot || store.staged_size() < 16) { strcpy(msg, "no staged update"); return false; }
  st.slot_addr = slot->address; st.slot_size = slot->size;

  // read + parse the manifest out of the staged container (header = MAGIC(4) + total(4))
  uint8_t hdr[8];
  if (!store.read(0, hdr, 8) || memcmp(hdr, MOTA_MAGIC, 4) != 0) { strcpy(msg, "bad container"); return false; }
  uint8_t mfbuf[256];
  uint32_t mflen = store.meta_bytes() > 8 ? store.meta_bytes() - 8 : 0;   // manifest+leaves; cap to mfbuf
  if (mflen > sizeof(mfbuf)) mflen = sizeof(mfbuf);
  MotaManifest m;
  if (mflen < MOTA_MFL || !store.read(8, mfbuf, mflen) || !mota_parse_manifest(mfbuf, mflen, m)) {
    strcpy(msg, "manifest parse failed"); return false; }
  st.image_size = m.image_size; memcpy(st.image_hash, m.image_hash, 32); st.manifest_ok = true;
  if (m.image_size == 0 || m.image_size > slot->size) { strcpy(msg, "image > slot"); return false; }

  // signature / trust BEFORE arming an untrusted image (image_hash below is the target-firmware gate)
  if (m.is_signed()) {
    mesh::Identity signer(m.signer_pubkey);
    st.sig_ok = signer.verify(m.signature, m.manifest_start, (int)m.signed_len);
    st.trusted = st.sig_ok && allow.contains(m.signer_pubkey);
    if (!st.sig_ok)  { strcpy(msg, "bad signature"); return false; }
    if (!st.trusted) { strcpy(msg, "untrusted signer (pubkey not in allowlist)"); return false; }
  }

  // ---- FULL: payload already in slot[0]; verify hash + arm ----
  if (m.is_full()) {
    SHA256 sha; uint8_t buf[512];
    for (uint32_t off = 0; off < m.image_size; ) {
      uint32_t n = m.image_size - off; if (n > sizeof(buf)) n = sizeof(buf);
      if (esp_partition_read(slot, off, buf, n) != ESP_OK) { strcpy(msg, "slot read failed"); return false; }
      sha.update(buf, n); off += n;
    }
    uint8_t hh[32]; sha.finalize(hh, 32);
    st.slot_ok = (memcmp(hh, m.image_hash, 32) == 0);
    if (!st.slot_ok) { strcpy(msg, "image_hash MISMATCH (slot)"); return false; }
    if (esp_ota_set_boot_partition(slot) != ESP_OK) { strcpy(msg, "set_boot failed"); return false; }
    sprintf(msg, "verified%s full image %u B in slot — armed, rebooting to apply",
            m.is_signed() ? " (trusted)" : " (unsigned)", (unsigned)m.image_size);
    return true;
  }

  // ---- DELTA ----
  if (m.codec_id != CODEC_DETOOLS_SEQUENTIAL && m.codec_id != CODEC_DETOOLS_SEQUENTIAL_LZMA) {
    strcpy(msg, "unknown delta codec"); return false; }

  // delta must be built for the running firmware (cheap early gate; image_hash is the definitive check)
  if (m.base_hash) {
    SelfFwInfo fi;
    if (!ota_self_firmware(fi) || !fi.valid) { strcpy(msg, "cannot read running firmware (no EndF)"); return false; }
    if (memcmp(m.base_hash, fi.body_hash, 8) != 0) { strcpy(msg, "delta not built for the running firmware (base mismatch)"); return false; }
  }

  const esp_partition_t* base = esp_ota_get_running_partition();
  if (!base) { strcpy(msg, "no running partition"); return false; }
  esp_ota_handle_t h;
  if (esp_ota_begin(slot, m.image_size, &h) != ESP_OK) { strcpy(msg, "ota_begin failed"); return false; }

  SHA256 sha;
  DetoolsCtx ctx;
  ctx.base = base; ctx.from_pos = 0;
  ctx.store = &store; ctx.patch_base = store.meta_bytes(); ctx.patch_len = m.payload_size; ctx.patch_pos = 0;
  ctx.out = h; ctx.sha = &sha; ctx.out_pos = 0; ctx.io_ok = true;

  OtaLzmaReader lz;   // codec 3: unwrap the LZMA stream on the fly (~9 KB heap with the 4 KB dictionary)
  size_t patch_size = m.payload_size;
  if (m.codec_id == CODEC_DETOOLS_SEQUENTIAL_LZMA) {
    if (!lz.begin(dt_payload_read, &ctx, m.payload_size)) { esp_ota_abort(h); strcpy(msg, "LZMA header bad / dict too large / no memory"); return false; }
    ctx.lz = &lz; patch_size = lz.unpacked_size();
  }
  int r = detools_apply_patch_callbacks(dt_from_read, dt_from_seek, dt_patch_read,
                                        patch_size, dt_to_write, &ctx);
  if (r < 0 || !ctx.io_ok) { esp_ota_abort(h); sprintf(msg, "detools err %d @%u/%u",
                             ctx.io_ok ? r : -DETOOLS_IO_FAILED, (unsigned)ctx.out_pos, (unsigned)m.image_size); return false; }
  if ((uint32_t)r != m.image_size || ctx.out_pos != m.image_size) {
    esp_ota_abort(h); sprintf(msg, "size mismatch %u!=%u", (unsigned)ctx.out_pos, (unsigned)m.image_size); return false; }
  uint8_t hh[32]; sha.finalize(hh, 32);
  st.slot_ok = (memcmp(hh, m.image_hash, 32) == 0);
  if (!st.slot_ok) { esp_ota_abort(h); strcpy(msg, "image_hash MISMATCH after decode"); return false; }
  if (esp_ota_end(h) != ESP_OK) { strcpy(msg, "ota_end failed"); return false; }
  if (esp_ota_set_boot_partition(slot) != ESP_OK) { strcpy(msg, "set_boot failed"); return false; }
  sprintf(msg, "verified%s; decoded %u B, image hash OK — armed, rebooting to apply",
          m.is_signed() ? " (signer trusted)" : " (unsigned)", (unsigned)m.image_size);
  return true;
}

void ota_reboot_to_apply() { esp_restart(); }  // boots the slot armed by ota_apply_detools_mota; no return

#elif defined(NRF52_PLATFORM)  // single-slot: verify + mark APPROVED + hand off to the bootloader


// Default for every build: ExtraFS (companion) or unknown, so stage below 0xD3000. Repeater and sensor
// main.cpp override this (they keep 0xD4000..0xED000 free), see mota_nrf52_stage_top().
__attribute__((weak)) bool mota_nrf52_role_keeps_extrafs_free() { return false; }

void ota_reboot_to_apply() {                   // public: set the apply magic + reset (does not return)
  // tell the bootloader which layout the container was staged in (low 0x6A / high 0x6B, OtaFlashLayout_nrf52.h)
  const uint8_t magic = mota_nrf52_stage_top() == MOTA_NRF52_STAGE_TOP_HIGH ? GPREGRET_OTA_APPLY_HIGH
                                                                              : GPREGRET_OTA_APPLY;
  uint8_t sd_en = 0;
  sd_softdevice_is_enabled(&sd_en);
  if (sd_en) {                                 // POWER is SD-restricted while the SoftDevice runs
    sd_power_gpregret_clr(0, 0xFFFFFFFF);
    sd_power_gpregret_set(0, magic);
  } else {
    NRF_POWER->GPREGRET = magic;
  }
  NVIC_SystemReset();                          // does not return
}

uint8_t ota_bootloader_last_rc() {             // bootloader's last in-place-apply code, stashed in GPREGRET2
  uint32_t v = 0;
  uint8_t en = 0; sd_softdevice_is_enabled(&en);
  if (en) sd_power_gpregret_get(1, &v); else v = NRF_POWER->GPREGRET2;
  return (uint8_t)v;
}

// Mark the staged manifest APPROVED in flash (buf is the memory-mapped staging region, so m.approval is a
// real flash address). NOR-clear over the erased 0xFFFFFFFF -> "APRV".
static bool approve_staged(const MotaManifest& m, char* msg) {
  uint32_t approval_addr = (uint32_t)(uintptr_t)m.approval;
  if (flash_nrf5x_write(approval_addr, APPROVAL_YES, 4) < 0) { strcpy(msg, "approval write failed"); return false; }
  flash_nrf5x_flush();
  if (memcmp((const void*)(uintptr_t)approval_addr, APPROVAL_YES, 4) != 0) { strcpy(msg, "approval not set"); return false; }
  return true;
}

// Codec 5: a new bootloader. The bootloader checks the image again and has the MBR copy it (ota_delta.c);
// the app is not touched. Stricter than an app update: repeater/sensor builds only, and signed by a trusted key.
static bool apply_bootloader_nrf52(const uint8_t* buf, uint32_t len, const MotaManifest& m,
                                   const SignerAllowlist& allow, ApplyState& st, char* msg, bool allow_older) {
  if (!mota_nrf52_role_keeps_extrafs_free()) { strcpy(msg, "bootloader updates over OTA: repeater and sensor only"); return false; }
  VerifyResult vr = ota_verify(buf, len, allow);
  st.sig_ok = vr.sig_ok; st.trusted = vr.trusted;
  if (!vr.root_ok || !vr.payload_ok || !vr.image_ok) { strcpy(msg, "payload hash mismatch (incomplete or corrupt .mota)"); return false; }
  if (!vr.is_signed) { strcpy(msg, "a bootloader update must be signed"); return false; }
  if (!vr.sig_ok)    { strcpy(msg, "bad signature"); return false; }
  if (!vr.trusted)   { strcpy(msg, "untrusted signer (pubkey not in allowlist)"); return false; }
  OtaBlCaps img;
  const BlImageVerdict v = ota_bl_image_check(m, ota_bootloader_caps(), (const uint8_t*)(uintptr_t)MOTA_NRF52_BL_START, &img, allow_older);
  if (v != BLI_OK) { snprintf(msg, OTA_APPLY_MSG_MAX, "refused: %s", ota_bl_verdict_text(v)); return false; }
  st.slot_ok = true;
  if (!approve_staged(m, msg)) return false;
  char ver[OTA_BL_VERSION_STR];
  snprintf(msg, OTA_APPLY_MSG_MAX, "bootloader %s for %s verified (signer trusted); rebooting — it replaces itself, then this fw starts again",
           ota_bl_version_str(img, ver), img.board);
  return true;
}

bool ota_apply_mota_nrf52(const uint8_t* buf, uint32_t len, const SignerAllowlist& allow,
                          ApplyState& st, char* msg, bool allow_older_bl) {
  st = ApplyState();
  MotaManifest m;
  if (!mota_parse(buf, len, m)) { strcpy(msg, "parse failed"); return false; }
  if (m.codec_id == CODEC_BOOTLOADER) {
    st.image_size = m.image_size;
    memcpy(st.image_hash, m.image_hash, 32);
    st.manifest_ok = true;
    return apply_bootloader_nrf52(buf, len, m, allow, st, msg, allow_older_bl);
  }
  if (m.is_full() || (m.codec_id != CODEC_DETOOLS_INPLACE && m.codec_id != CODEC_DETOOLS_INPLACE_LZMA)) {
    strcpy(msg, "not an in-place delta"); return false; }
  st.image_size = m.image_size;
  memcpy(st.image_hash, m.image_hash, 32);
  st.manifest_ok = true;

  // 0) THIS device's bootloader must be able to apply this .mota — otherwise staging + approving + rebooting
  //    just bounces back unchanged (a legacy/stock/older-OTAFIX bootloader). Refuse here, before any reboot.
  {
    OtaBlCaps bl = ota_bootloader_caps();
    if (!bl.present) { strcpy(msg, "this bootloader has no OTA-apply support — update the bootloader first"); return false; }
    if (bl.apply_abi < m.format_ver || !(bl.codec_mask & (1u << m.codec_id))) {
      snprintf(msg, OTA_APPLY_MSG_MAX, "bootloader too old to apply this update (bl abi=%u codecs=0x%x; need fmt>=%u codec=%u) — update the bootloader",
               bl.apply_abi, bl.codec_mask, m.format_ver, m.codec_id);
      return false;
    }
  }

  // Gated verification, in order, returning the FIRST failing reason (the bootloader re-checks integrity
  // again before booting, so authenticity is gated here and re-validated there):
  VerifyResult vr = ota_verify(buf, len, allow);
  st.sig_ok = vr.sig_ok; st.trusted = vr.trusted;

  // 1) downloaded payload: the fetched blocks must match the manifest's merkle root (intact + complete)
  if (!vr.root_ok || !vr.payload_ok || !vr.image_ok) { strcpy(msg, "payload hash mismatch (incomplete or corrupt .mota)"); return false; }

  // 2) target firmware: the delta must be built against THIS running image (base_hash == our EndF body
  //    hash). The resulting image_hash is re-checked by the bootloader after the in-place decode -- a
  //    single-slot device cannot produce the target image to hash it before applying.
  SelfFwInfo fi;
  if (!ota_self_firmware(fi) || !fi.valid) { strcpy(msg, "cannot read running firmware (no EndF)"); return false; }
  if (!m.base_hash || memcmp(m.base_hash, fi.body_hash, 8) != 0) { strcpy(msg, "not built for the running firmware (base mismatch)"); return false; }

  // 2b) room: the bootloader rebuilds the image in [app base, app base + the patch's workspace) and reads the
  //     patch from the staged container, so the container must start at/above the workspace end. A larger
  //     delta is staged lower; the bootloader would refuse it (blrc BC), so say why here instead.
  {
    const uint32_t base = mota_nrf52_app_base();
    uint32_t mem = 0;
    if (m.codec_id == CODEC_DETOOLS_INPLACE_LZMA) {
      // decode the whole stream once, as the bootloader will: it can only fail there after its commit point
      InplaceLzmaInfo li; const char* why = "";
      if (!mota_inplace_lzma_check(m.payload, m.payload_size, li, &why)) { snprintf(msg, OTA_APPLY_MSG_MAX, "%s", why); return false; }
      mem = li.memory_size;
    } else {
      mem = mota_inplace_memory_size(m.payload, m.payload_size);
    }
    const uint32_t at = (uint32_t)(uintptr_t)buf;
    if (!base || !mem || at < base || at - base < mem) {
      const uint32_t top = mota_nrf52_stage_top();
      const uint32_t room = (base && mem && top > base + mem) ? top - base - mem : 0;
      int n = snprintf(msg, OTA_APPLY_MSG_MAX, "update too large to install here: %u B, room for %u B above the apply workspace",
                       (unsigned)len, (unsigned)room);
      if (base && mem && top != MOTA_NRF52_STAGE_TOP_HIGH && MOTA_NRF52_STAGE_TOP_HIGH - base > mem)
        snprintf(msg + n, OTA_APPLY_MSG_MAX - n, " (repeater/sensor with a newer bootloader: %u B)",
                 (unsigned)(MOTA_NRF52_STAGE_TOP_HIGH - base - mem));
      return false;
    }
  }
  st.slot_ok = true;

  // 3) signature (only if the .mota is signed): valid Ed25519 AND signer in this device's allowlist
  if (vr.is_signed) {
    if (!vr.sig_ok)  { strcpy(msg, "bad signature"); return false; }
    if (!vr.trusted) { strcpy(msg, "untrusted signer (pubkey not in allowlist)"); return false; }
  }

  if (!approve_staged(m, msg)) return false;

  // Approved. Do NOT reset here — return so the caller can deliver `msg` to the operator first; the
  // deferred ota_reboot_to_apply() (after the reply is sent) does the actual handoff to the bootloader.
  sprintf(msg, "verified%s; applying — rebooting into bootloader once this reply is sent",
          vr.is_signed ? " (signer trusted)" : " (unsigned)");
  return true;
}

#else  // native / other platforms

void ota_reboot_to_apply() {}
uint8_t ota_bootloader_last_rc() { return 0; }

#endif

} // namespace ota
} // namespace mesh
