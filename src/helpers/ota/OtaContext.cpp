#include "OtaContext.h"
#include "OtaFit.h"
#include "Identity.h"   // Ed25519 verify for the nudge manifest gate
#include "Utils.h"
#include <stdio.h>
#include <string.h>

namespace mesh {
namespace ota {

// Trust only: signed, signer in our allowlist, signature verifies. `ota host` keeps a mota for OTHER nodes,
// so unlike the nudge gate below it must not require a delta to be built for this node's firmware.
bool OtaContext::ota_trust_gate(void* ctx, const uint8_t* mf, uint16_t mfl) {
  OtaContext* c = (OtaContext*)ctx;
  MotaManifest m;
  if (!c || !mota_parse_manifest(mf, mfl, m) || !m.is_signed()) return false;
  if (!c->allow.contains(m.signer_pubkey)) {
    snprintf(c->last_refusal, sizeof c->last_refusal, "signer not in `ota key`");
    return false;
  }
  mesh::Identity signer(m.signer_pubkey);
  if (!signer.verify(m.signature, m.manifest_start, (int)m.signed_len)) {
    snprintf(c->last_refusal, sizeof c->last_refusal, "signature does not verify");
    return false;
  }
  return true;
}

bool OtaContext::ota_manifest_gate(void* ctx, const uint8_t* mf, uint16_t mfl) {
  OtaContext* c = (OtaContext*)ctx;
  MotaManifest m;
  if (!c || !mota_parse_manifest(mf, mfl, m) || !m.is_signed()) return false;
  if (!c->allow.contains(m.signer_pubkey)) {                        // cheap check first
    snprintf(c->last_refusal, sizeof c->last_refusal, "signer not in `ota key`");
    return false;
  }
  // A delta only applies to the exact firmware it was built from: refuse it here, before a single block is
  // fetched, instead of after the whole transfer (seen on hardware: 35 min download, then "base mismatch").
  if (!m.is_full()) {
    SelfFwInfo fi;
    if (!ota_self_firmware(fi) || !fi.valid || memcmp(fi.body_hash, m.base_hash, 8) != 0) {
      char want[9], have[9];
      mesh::Utils::toHex(want, m.base_hash, 4);
      if (fi.valid) mesh::Utils::toHex(have, fi.body_hash, 4); else strcpy(have, "?");
      snprintf(c->last_refusal, sizeof c->last_refusal, "delta is for fw %s, this fw is %s", want, have);
      return false;
    }
  }
  mesh::Identity signer(m.signer_pubkey);
  if (!signer.verify(m.signature, m.manifest_start, (int)m.signed_len)) {
    snprintf(c->last_refusal, sizeof c->last_refusal, "signature does not verify");
    return false;
  }
  return true;
}

// Install-intent base check (see OtaManager::set_base_check): a delta only applies to the exact firmware it
// was built from. Full images always pass.
bool OtaContext::ota_base_check(void* ctx, const uint8_t* mf, uint16_t mfl) {
  OtaContext* c = (OtaContext*)ctx;
  MotaManifest m;
  if (!c || !mota_parse_manifest(mf, mfl, m)) return false;
  if (m.is_full()) return true;
  SelfFwInfo fi;
  if (!ota_self_firmware(fi) || !fi.valid) return true;            // unknown self: let apply decide
  if (memcmp(fi.body_hash, m.base_hash, 8) == 0) return true;
  char want[9], have[9];
  mesh::Utils::toHex(want, m.base_hash, 4); mesh::Utils::toHex(have, fi.body_hash, 4);
  snprintf(c->last_refusal, sizeof c->last_refusal, "delta is for fw %s, this fw is %s", want, have);
  return false;
}

// Autofetch fit check (see OtaManager::set_fit_check): would installing this image make sense on this node?
// The decision itself is ota_fit_verdict() (OtaFit.h, unit-tested); this adds the running firmware + the reason.
bool OtaContext::ota_fit_check(void* ctx, const uint8_t* mf, uint16_t mfl) {
  OtaContext* c = (OtaContext*)ctx;
  MotaManifest m;
  if (!c || !mota_parse_manifest(mf, mfl, m)) return false;
  SelfFwInfo fi;
  if (!ota_self_firmware(fi)) fi = SelfFwInfo();
  // our own image's manifest id: from the self-serve manifest (also kept with `serve delta`), else the self entry
#if OTA_SELF_IMAGE
  const uint8_t* self_root = c->self_ready ? c->serve_self_manifest + MOTA_OFF_ROOT : nullptr;
#else
  const uint8_t* self_root = nullptr;     // only tells our own FULL image apart, and nRF52 takes no full images
#endif
  for (uint8_t i = 0; !self_root && i < c->manager.servedCount(); i++) {
    const OtaManager::ServeEntry* e = c->manager.servedEntry(i);
    if (e && e->is_self) self_root = e->mid;
  }
  char have[9]; mesh::Utils::toHex(have, fi.body_hash, 4);
#if defined(NRF52_PLATFORM)
  const bool full_ok = false;
#else
  const bool full_ok = true;
#endif
  const FitVerdict verdict = ota_fit_verdict(m, fi, self_root, full_ok);
  c->manager.note_fit_reason(verdict);                             // `ota ls`: [skipped: ...]
  switch (verdict) {
    case FIT_OK: return true;
    case FIT_WRONG_BASE: {
      char want[9]; mesh::Utils::toHex(want, m.base_hash, 4);
      snprintf(c->last_refusal, sizeof c->last_refusal, "skipped: delta is for fw %s, this fw is %s", want, have);
      break;
    }
    case FIT_SAME_IMAGE:
      snprintf(c->last_refusal, sizeof c->last_refusal, "skipped: already running this image"); break;
    case FIT_OLDER:
      snprintf(c->last_refusal, sizeof c->last_refusal, "skipped: older version than this fw %s", have); break;
    case FIT_SAME_VERSION_FULL:
      snprintf(c->last_refusal, sizeof c->last_refusal, "skipped: full image of our own version (`ota get` to force)"); break;
    case FIT_NO_FULL:
      snprintf(c->last_refusal, sizeof c->last_refusal, "skipped: this node cannot install a full image"); break;
  }
  return false;
}

OtaContext& ota_ctx() {
  static OtaContext ctx;
  return ctx;
}

} // namespace ota
} // namespace mesh
