#pragma once

#include <stdio.h>          // snprintf (hw_id mismatch message)
#include <string.h>         // strncmp/strncpy (hw_id)
#include "OtaManager.h"
#include "OtaStore.h"
#include "SignerAllowlist.h"
#include "OtaApply.h"
#include "OtaFormat.h"
#include "OtaSelf.h"          // ota_self_firmware() — prefer self-describing EndF identity at begin()
#include "OtaBlImage.h"       // ota_bl_target_id()
#include "OtaBlInfo.h"        // bootloader OTA-apply capability marker (nRF52); cached after first read
#include "OtaTailSource.h"    // the delta that produced the running fw (ESP32: still in the running slot)
#include "OtaRegion.h"        // `ota config region`: flood scope of the OTA packets this node sends
#include "OtaAirtime.h"       // `ota config airtime`: OTA share of the node's TX duty budget
#include "OtaFastLane.h"      // `ota config fastlane`: move an operator transfer to a faster side channel
#if (defined(NRF52_PLATFORM) || defined(ESP32_PLATFORM)) && !defined(OTA_FLASH_STORE)
  #error "ENABLE_OTA needs -D OTA_FLASH_STORE=1 on this platform"
#endif
#if defined(NRF52_PLATFORM) && defined(OTA_FLASH_STORE)
  #include "OtaStoreFlashNrf52.h"
#elif defined(ESP32_PLATFORM) && defined(OTA_FLASH_STORE)
  #include "OtaStoreFlashEsp32.h"
#endif
#if defined(OTA_FOLDER_SERIAL)
  #include "MotaSourceSerial.h"   // relay an external folder served by a host daemon over the USB serial
  #if defined(OTA_FOLDER_PULL)
    #include "FolderMotaStore.h"  // ... and the way back: capture a .mota onto that folder
  #endif
  #ifndef OTA_FOLDER_SERIAL_STREAM
    #define OTA_FOLDER_SERIAL_STREAM Serial      // default: the same USB console the CLI uses (no extra HW)
  #endif
  #ifndef OTA_FOLDER_SERIAL_BAUD
    #define OTA_FOLDER_SERIAL_BAUD 115200
  #endif
  // The console Serial is already begun by the example; a DEDICATED UART (override the stream) needs init,
  // so define OTA_FOLDER_SERIAL_BEGIN to have attach_folder() call .begin(baud) on it.
#endif

// Per-device OTA singleton shared by the CLI (OtaCli) and the mesh adapter (the example's MyMesh).
// Holds the session engine, a staging store (fetch), and the signer allowlist.
// nRF52 stages into FLASH (OtaStoreFlashNrf52): a delta can be 100 KB+, too big to hold in RAM, and the
// COMPLETE container must persist so the bootloader can apply it after reboot. A flash page-erase halts
// the CPU (~85 ms) and starves the LoRa RX, so the store COALESCES writes to the 4 KB page (the erase
// unit) and commits each page once, off the per-packet path (see OtaManager.h) — RAM stays O(one page).
// (v1 has no mid-transfer resume; an interrupted fetch simply restarts.) ESP32 stages in the inactive slot;
// the RAM store is only for the tests and for platforms without an install path.

namespace mesh {
namespace ota {

#if defined(OTA_FOLDER_PULL)
class FolderMotaStore;   // pull destination over the seeder link (full type only where instantiated/used)
#endif

#ifndef OTA_FETCH_BUF_SIZE
#define OTA_FETCH_BUF_SIZE 16384
#endif

struct OtaContext {
  OtaManager manager;
#if defined(NRF52_PLATFORM) && defined(OTA_FLASH_STORE)
  OtaStoreFlashNrf52 fetch_store;            // persistent flash staging (survives reboot; large deltas)
#elif defined(ESP32_PLATFORM) && defined(OTA_FLASH_STORE)
  OtaStoreFlashEsp32 fetch_store;            // stages in the inactive A/B slot (delta + full, RX-safe)
#else
  OtaStoreRam<OTA_FETCH_BUF_SIZE> fetch_store;
#endif
  SignerAllowlist allow;
  bool     serving = false;      // ota_serve_self() succeeded
#if OTA_SELF_IMAGE
  // flash-backed self-serve: cached merkle leaves (heap, freed on re-serve) + assembled manifest of our
  // own running firmware. The payload is read from flash per block; only the metadata is held in RAM.
  // serve_self_proof is the proof-gen working buffer (>= block_count*4) — sized to OUR image's block
  // count (the manager's fixed 4 KB scratch only covers <=1024 blocks; a >1 MB image needs more).
  uint8_t* serve_self_leaves = nullptr;
  uint8_t* serve_self_proof  = nullptr;
  uint8_t  serve_self_manifest[MOTA_MFL];   // fixed-layout full+unsigned manifest-minus-leaves (MOTA_MFL = 233 B)
  bool     self_ready = false;              // serve_self_manifest describes the running fw (also with `serve delta`)
#endif
  ApplyState apply_st;           // pending apply (P6)

  // OTA policy (persisted via NodePrefs; autofetch lives in the manager). Conservative defaults: a fresh
  // node discovers + announces but never fetches/installs without operator intent.
  static const uint8_t AUTOINSTALL_OFF = 0, AUTOINSTALL_TRUSTED = 1;
  uint8_t  autoinstall = AUTOINSTALL_OFF;   // 1 = auto-apply a COMPLETE fetch IF signed + allowlisted
  bool     config_dirty = false;            // CLI set a policy/key -> CommonCLI persists + clears
  // `ota host <mid>`: the hosted mota's id, persisted so a reboot re-serves it (manager.host_adopt re-verifies
  // the staged container + its signer). All zero = not hosting.
  uint8_t  host_mid[4] = {0,0,0,0};
  // `ota config region <name>`: OTA floods this node originates carry this region's transport code (persisted).
  OtaRegion region;
  // `ota config airtime <pct>|off`: OTA TX (own + relayed) limited to this share of the duty budget (persisted).
  OtaAirtime air;
  // `ota config fastlane airtime <pct>`: the same kind of limit while on the fastlane (persisted). Default
  // 100 % = no limit besides the node's own duty budget. No burst limit: the lane is there to go fast.
  OtaAirtime lane_air = lane_airtime();
  static OtaAirtime lane_airtime() { OtaAirtime a; a.pct = 100; a.burst_ms = 0; return a; }
  bool lane_limited() const { return lane_air.pct > 0 && lane_air.pct < 100; }
  // No room for one more full packet (`cost_ms`) in the budget of the channel we are on.
  bool ota_air_blocked(uint32_t now, uint32_t cost_ms) {
    if (fastlane.on_lane()) return lane_limited() && !lane_air.allow(now, cost_ms);
    return air.limited() && !air.allow(now, cost_ms);
  }
  // `ota config fastlane <MHz> <kHz> <sf> <cr>|off`: preset + handshake state (preset persisted).
  OtaFastLane fastlane;
  // The delta that produced the running firmware, re-served to neighbours still on the old base
  // (ota_open_tail, once after boot when the boot guard has confirmed the image).
  TailMotaSource tail_src;
  const char* tail_why = nullptr;
  bool prev_off = false;          // `ota prev off`: don't offer that delta until the next reboot
  bool host_set() const { return host_mid[0] | host_mid[1] | host_mid[2] | host_mid[3]; }
  char     hw_id[33] = {0};                 // this device's hardware tag (from board.getOtaHwId(), set in begin)

#if defined(OTA_FOLDER_PULL)
  // ---- Pull destinations (`ota pull <#> <dest>`): where a fetched .mota is staged. `flash` (fetch_store,
  //      always present) or `folder` — an external host folder over the seeder link, registered by
  //      attach_folder() (`ota folder on`; else no `folder` dest is offered). Captures the
  //      container to the host as <mid>.mota so an exact firmware copy can be pulled for delta-building. ----
  FolderMotaStore* folder_dest = nullptr;   // non-null == a folder destination is currently connected
  char     folder_dest_info[24] = {0};      // human id of the link (e.g. "serial")
  void set_folder_dest(FolderMotaStore* fs, const char* info) {
    folder_dest = fs;
    strncpy(folder_dest_info, info ? info : "?", sizeof(folder_dest_info) - 1);
    folder_dest_info[sizeof(folder_dest_info) - 1] = 0;
  }
  void clear_folder_dest() { folder_dest = nullptr; folder_dest_info[0] = 0; }
#endif

  // True if the staged .mota's hw_id is compatible with this device: equal tags, or either side empty
  // ("unknown" -> can't enforce -> permissive). Brick-safety gate for apply (esp. manual cross-target).
  bool hwMatches(const uint8_t* mhw /*32B, may be null*/) const {
    if (!hw_id[0] || !mhw) return true;
    bool declared = false; for (int i = 0; i < 32; i++) if (mhw[i]) { declared = true; break; }
    if (!declared) return true;
    return strncmp((const char*)mhw, hw_id, 32) == 0;
  }

  // Apply the COMPLETE fetched .mota (platform dispatch) and arm the slot; sets apply_pending on success
  // so the deferred-reboot path (mesh loop) takes over. Caller ensures the fetch is COMPLETE. Shared by
  // manual `ota applydelta` and the auto-install path.
  // msg: at least OTA_APPLY_MSG_MAX bytes.
  // operator: an explicit `ota install` / `ota update` (local or remote admin). Only then is a bootloader image
  // (codec 5) installed; auto-install and nudges leave it staged with a note.
  // allow_older_bl (`ota install force`): a bootloader image older than the running one is accepted too.
  bool apply_fetched(char* msg, bool operator_request = false, bool allow_older_bl = false) {
    (void)allow_older_bl;            // nRF52 only
    manager.clear_probe_note();      // from here on a refusal reason is about the staged update itself
    if (!operator_request && staged_codec() == CODEC_BOOTLOADER) {
      snprintf(msg, 96, "bootloader update fetched: install it with `ota install`");
      snprintf(last_refusal, sizeof last_refusal, "%s", msg);
      return false;
    }
    // hardware-compatibility gate (brick-safety) — refuse a .mota whose hw_id is for different hardware,
    // independent of signature; covers an operator's cross-target `ota get` onto an incompatible board.
    {
      uint8_t hdr[8], mb[256];
      uint32_t total = fetch_store.staged_size();
      if (total >= 13 && fetch_store.read(0, hdr, 8) && memcmp(hdr, MOTA_MAGIC, 4) == 0) {
        uint32_t mr = total - 8; if (mr > sizeof(mb)) mr = sizeof(mb);
        MotaManifest mm;
        if (fetch_store.read(8, mb, mr) && mota_parse_manifest(mb, mr, mm) && !hwMatches(mm.hw_id)) {
          char want[33] = {0}; memcpy(want, mm.hw_id, 32);
          snprintf(msg, 96, "refused: .mota hw_id '%.32s' != this device '%s' (incompatible hardware)", want, hw_id);
          return false;
        }
      }
    }
    bool ok;
#if defined(NRF52_PLATFORM)
    ok = ota_apply_mota_nrf52(fetch_store.data(), fetch_store.staged_size(), allow, apply_st, msg, allow_older_bl);
#elif defined(ESP32_PLATFORM)
    ok = ota_apply_detools_mota(fetch_store, allow, apply_st, msg);
#else
    strcpy(msg, "installing is not supported on this platform"); ok = false;
#endif
    if (ok) apply_pending = true;
    if (ok) last_refusal[0] = 0;
    else    snprintf(last_refusal, sizeof last_refusal, "%s", msg);   // kept for `ota status` (auto-install is silent)
    return ok;
  }
  char     last_refusal[72] = {0};   // why the last install of the COMPLETE fetch was refused ("" = none)

  // codec_id of the staged .mota (0xFF if none / unreadable)
  uint8_t staged_codec() {
    uint8_t hdr[8], mf[MOTA_OFF_CODEC + 1];
    if (fetch_store.staged_size() < 8 + sizeof(mf) || !fetch_store.read(0, hdr, 8) || memcmp(hdr, MOTA_MAGIC, 4) != 0
        || !fetch_store.read(8, mf, sizeof(mf))) return 0xFF;
    return mf[MOTA_OFF_CODEC];
  }

  // Deferred apply-reboot: a verified `ota applydelta` approves the update but does NOT reboot inline,
  // so the CLI can first deliver the "verified; applying" reply (over LoRa it's the only way the
  // operator learns the apply started). The mesh loop then calls ota_reboot_to_apply() once that reply
  // has actually been transmitted. apply_at/apply_hard are mesh-clock deadlines the loop fills in.
  bool     apply_pending = false;
  // `ota install` only sets this; Mesh::loop() runs apply_fetched() from the top of the loop. The CLI handler
  // can run deep inside packet reception (remote admin over LoRa), and verifying there (SHA-256 + Ed25519 on
  // top of the receive path's buffers) overflowed the nRF52 loop task's stack: the node hung, never rebooted.
  bool     install_requested = false;
  bool     install_force = false;   // `ota install force`: also accept an OLDER bootloader image (codec 5)
  uint32_t apply_at = 0;         // earliest reboot time (lets the reply get queued + start sending)
  uint32_t apply_hard = 0;       // hard cap, in case the TX queue never idles on a busy node

  // Bootloader OTA-apply capability (nRF52): can THIS device's bootloader apply a .mota? Read from flash
  // ONCE (the scan is ~40 KB) and cached in RAM. On other platforms present=false (apply is in-app).
  OtaBlCaps _bl_caps;
  bool      _bl_caps_read = false;
  const OtaBlCaps& bootloaderCaps() {
    if (!_bl_caps_read) { _bl_caps = ota_bootloader_caps(); _bl_caps_read = true; }
    return _bl_caps;
  }

  // --- discovery: the "what mOTAs are available around me" view ----------------------------------
  // The catalog (heard mOTAs) + the heard-sources table now live in OtaManager (built from beacons +
  // OTA_HAVE catalog replies, the two-tier discovery). `ota neighbors` renders manager.catalogRow();
  // `ota pull` acts on a mid. Here we only keep the fetch-session age stamp.
  uint32_t session_started_ms = 0;   // when the fetch session last left IDLE (for the age display)
  uint8_t  prev_fstate = OtaManager::IDLE;
  bool     folder_active = false;    // an external `.mota` folder is attached + being relayed

  // Attach/detach an external folder of `.mota` served by a host daemon over the seeder UART (the node
  // then advertises + relays them alongside its own fw). Only built when OTA_FOLDER_SERIAL is configured.
#if defined(OTA_FOLDER_SERIAL)
  static SerialMotaSource& folder_src() { static SerialMotaSource src(OTA_FOLDER_SERIAL_STREAM, 600); return src; }
  bool attach_folder(char* msg, size_t cap) {
    SerialMotaSource& src = folder_src();
    src.revive();                                              // a fresh attach starts with a clean link state
#ifdef OTA_FOLDER_SERIAL_BEGIN
    OTA_FOLDER_SERIAL_STREAM.begin(OTA_FOLDER_SERIAL_BAUD);     // dedicated UART; console is already up
#endif
    manager.clear_sources();                                   // idempotent re-attach
    if (!manager.add_source(&src)) { strncpy(msg, "ERR no free source slot", cap); return false; }
    folder_active = true;
#if defined(OTA_FOLDER_PULL)
    static FolderMotaStore dest(OTA_FOLDER_SERIAL_STREAM, 3000);
    set_folder_dest(&dest, "serial");
    // a folder pull that PAUSED when the link dropped: the host still holds the partial, go on with it
    if (manager.fetchState() == OtaManager::PAUSED && !manager.parked()) manager.resumeStaged(nullptr);
#endif
    snprintf(msg, cap, "OK folder attached (serial) — serving %u mOTA total (own fw + folder)",
             (unsigned)manager.servedCount());
    return true;
  }
#endif
  void detach_folder() {
    manager.clear_sources(); folder_active = false;
#if defined(OTA_FOLDER_PULL)
    clear_folder_dest();
#endif
  }
  // The host of the attached folder stopped answering (see SerialMotaSource::dead): detach, so peers stop
  // being offered motas we can no longer read, and say so on the console (the push page re-attaches if it is
  // still there). Returns true when it detached; the caller re-announces. Polled from the mesh loop.
  bool folder_link_lost() {
#if defined(OTA_FOLDER_SERIAL)
    if (!folder_active) return false;
    folder_src().keepalive();        // an idle folder: is the host still there?
    if (!folder_src().dead()) return false;
    detach_folder();
    OTA_FOLDER_SERIAL_STREAM.println("  -> OTA folder detached: the host stopped answering (`ota folder on` re-attaches)");
    return true;
#else
    return false;
#endif
  }

  void track_session(uint8_t fstate, uint32_t now) {            // stamp the session start (age display)
    if (fstate != prev_fstate) {
      if (prev_fstate == OtaManager::IDLE && fstate != OtaManager::IDLE) session_started_ms = now;
      prev_fstate = fstate;
    }
  }

  // Before any prefs are loaded (first boot, or a role without them): offer deltas only. A node's full image is
  // unsigned and ~1 MB (`ota config serve all` turns it on; not on nRF52, see OTA_SELF_IMAGE).
  OtaContext() { manager.set_serve_full(false); }

  void begin(uint32_t target_id, OtaSend send, void* ctx, const char* hw = nullptr) {
    // Prefer the firmware's SELF-DESCRIBING EndF identity (docs §2) over the build-flag values the caller
    // passed — it's correct on any build (build.sh injection, bare IDE build, ...), so `ota ls`/`status`
    // and fetch-routing show the right hardware/role instead of 0 / "".
    SelfFwInfo _fi;
    if (ota_self_firmware(_fi) && _fi.valid) {
      if (_fi.target_id) target_id = _fi.target_id;
      if (_fi.hw_id[0]) hw = _fi.hw_id;
    }
    manager.begin(target_id, send, ctx);
    if (hw) { strncpy(hw_id, hw, sizeof(hw_id) - 1); hw_id[sizeof(hw_id) - 1] = 0; }
    // a node only fetches firmware it can apply: ESP32 A/B -> sequential, nRF52 single-slot -> in-place
#if defined(NRF52_PLATFORM)
    manager.set_apply_codec(CODEC_DETOOLS_INPLACE);
    if (bootloaderCaps().codec_mask & (1u << CODEC_DETOOLS_INPLACE_LZMA))
      manager.set_apply_codec2(CODEC_DETOOLS_INPLACE_LZMA);   // ~half the size; this bootloader unpacks it
    // bootloader images: repeater/sensor only, and only a bootloader that installs them (it names its board);
    // never auto-fetched (their target is ota_bl_target_id(board), not ours), so only `ota get` / `ota update`
    if (mota_nrf52_role_keeps_extrafs_free() && (bootloaderCaps().codec_mask & (1u << CODEC_BOOTLOADER))
        && (bootloaderCaps().features & MOTA_BL_FEAT_EXT)) {
      manager.set_apply_codec3(CODEC_BOOTLOADER);
      manager.set_bootloader_target(ota_bl_target_id(bootloaderCaps().board));   // `ota update` / a nudge may name it
    }
#elif defined(ESP32_PLATFORM)
    manager.set_apply_codec(CODEC_DETOOLS_SEQUENTIAL);   // preferred (streams straight to the slot)
    manager.set_apply_codec2(CODEC_DETOOLS_SEQUENTIAL_LZMA);   // smaller on the air; unwrapped while applying
#endif
    manager.set_fetch_store(&fetch_store);
    manager.set_manifest_gate(ota_manifest_gate, this);   // nudged updates: signed + allowlisted only
    manager.set_trust_gate(ota_trust_gate, this);         // `ota host`: signed + allowlisted (any base)
    manager.set_fit_check(ota_fit_check, this);           // autofetch: skip images this node can't/shouldn't use
    manager.set_base_check(ota_base_check, this);         // `pull flash` / `update`: delta base must be ours
  }

  // Manifest gate for a nudged (trusted-only) update: the manifest's Ed25519 signature must verify against
  // its embedded signer key, AND that key must be in this node's allowlist (`ota key add`).
  static bool ota_manifest_gate(void* ctx, const uint8_t* mf, uint16_t mfl);
  static bool ota_trust_gate(void* ctx, const uint8_t* mf, uint16_t mfl);
  static bool ota_fit_check(void* ctx, const uint8_t* mf, uint16_t mfl);
  static bool ota_base_check(void* ctx, const uint8_t* mf, uint16_t mfl);
};

OtaContext& ota_ctx();   // process-wide singleton

} // namespace ota
} // namespace mesh
