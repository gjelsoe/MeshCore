#include "OtaBootGuard.h"
#include <string.h>
#include <stdio.h>

#if defined(ESP32_PLATFORM) || defined(ESP32)
  #define OTA_BOOTGUARD_ESP32 1
  #include "esp_ota_ops.h"
  #include "esp_partition.h"
  #include "esp_system.h"
  #include "nvs_flash.h"
  #include "nvs.h"
#endif

namespace mesh {
namespace ota {

#if defined(OTA_BOOTGUARD_ESP32)

namespace {

const char* BG_NS  = "mota_bg";   // NVS namespace
const char* BG_KEY = "st";        // single blob (written rarely: arm, each trial boot, confirm/rollback)
const char* BG_KEY_ID = "id";     // TrialId. A key of its own: older firmware must still be able to read `st`
const uint8_t BG_VER = 1;

struct BgState {
  uint8_t ver;
  uint8_t pending;        // 1 = trial running
  uint8_t boots;          // boots used by the trial image so far
  uint8_t last;           // BootGuardResult of the most recent trial
  uint8_t last_reset;     // esp_reset_reason() of the boot that triggered the last decision (diagnostic)
  uint8_t has_rej;        // rej_mid valid
  uint8_t mid[4];         // manifest id of the trial update
  uint8_t rej_mid[4];     // manifest id of the last rolled-back update
  char    prev[17];       // partition label we came from (fallback)
  char    next[17];       // partition label under trial
};

// Which image is on trial. Used only if `mid` is the pending trial's (older firmware arms without writing this).
struct TrialId { uint8_t mid[4]; uint8_t digest[32]; };

BgState g_st;
bool    g_loaded = false;

void load() {
  if (g_loaded) return;
  g_loaded = true;
  memset(&g_st, 0, sizeof(g_st));
  nvs_flash_init();   // already initialised by the Arduino core -> returns an error we can ignore
  nvs_handle_t h;
  if (nvs_open(BG_NS, NVS_READONLY, &h) != ESP_OK) { g_st.ver = BG_VER; return; }
  size_t len = sizeof(g_st);
  if (nvs_get_blob(h, BG_KEY, &g_st, &len) != ESP_OK || len != sizeof(g_st) || g_st.ver != BG_VER) {
    memset(&g_st, 0, sizeof(g_st));
  }
  g_st.ver = BG_VER;
  nvs_close(h);
}

bool save() {
  nvs_handle_t h;
  if (nvs_open(BG_NS, NVS_READWRITE, &h) != ESP_OK) return false;
  bool ok = nvs_set_blob(h, BG_KEY, &g_st, sizeof(g_st)) == ESP_OK && nvs_commit(h) == ESP_OK;
  nvs_close(h);
  return ok;
}

// The SHA-256 that esptool appends to an ESP image: header (24 bytes), segments (8-byte header + data each), padding
// up to a checksum byte that ends a 16-byte block, digest. Reads only the headers. False if there is none.
bool image_digest(const esp_partition_t* p, uint8_t out[32]) {
  uint8_t h[24];
  if (!p || esp_partition_read(p, 0, h, sizeof h) != ESP_OK) return false;
  if (h[0] != 0xE9 || h[1] == 0 || h[1] > 16 || h[23] != 1) return false;   // magic, segment count, hash_appended
  uint32_t off = sizeof h;
  for (uint8_t i = 0; i < h[1]; i++) {
    uint8_t s[8];
    if (off > p->size - sizeof s || esp_partition_read(p, off, s, sizeof s) != ESP_OK) return false;
    const uint32_t len = (uint32_t)s[4] | ((uint32_t)s[5] << 8) | ((uint32_t)s[6] << 16) | ((uint32_t)s[7] << 24);
    off += sizeof s;
    if (len > p->size - off) return false;
    off += len;
  }
  off = (off + 16) & ~(uint32_t)15;
  return off <= p->size - 32 && esp_partition_read(p, off, out, 32) == ESP_OK;
}

void save_trial_id(const esp_partition_t* next) {
  TrialId id;
  memcpy(id.mid, g_st.mid, 4);
  nvs_handle_t h;
  if (nvs_open(BG_NS, NVS_READWRITE, &h) != ESP_OK) return;
  if (image_digest(next, id.digest)) nvs_set_blob(h, BG_KEY_ID, &id, sizeof id);
  else nvs_erase_key(h, BG_KEY_ID);
  nvs_commit(h);
  nvs_close(h);
}

// True only if `run` certainly holds another image than the one put on trial there.
bool other_image(const esp_partition_t* run) {
  static const uint8_t none[4] = {0};
  TrialId id;
  size_t len = sizeof id;
  nvs_handle_t h;
  if (nvs_open(BG_NS, NVS_READONLY, &h) != ESP_OK) return false;
  const bool ok = nvs_get_blob(h, BG_KEY_ID, &id, &len) == ESP_OK && len == sizeof id;
  nvs_close(h);
  if (!ok || memcmp(id.mid, none, 4) == 0 || memcmp(id.mid, g_st.mid, 4) != 0) return false;
  uint8_t d[32];
  return image_digest(run, d) && memcmp(d, id.digest, sizeof d) != 0;
}

void finish(uint8_t result) {
  g_st.pending = 0;
  g_st.last = result;
  g_st.last_reset = (uint8_t)esp_reset_reason();
  save();
}

// The trial image works. If the same update was rolled back here earlier, autofetch may take it again.
void accept_mid() {
  if (g_st.has_rej && memcmp(g_st.rej_mid, g_st.mid, 4) == 0) g_st.has_rej = 0;
}

// Select the previous slot and restart. Returns only if that failed.
bool do_rollback(uint8_t result) {
  const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY,
                                                      g_st.prev);
  memcpy(g_st.rej_mid, g_st.mid, 4);
  g_st.has_rej = (g_st.mid[0] | g_st.mid[1] | g_st.mid[2] | g_st.mid[3]) != 0;
  // esp_ota_set_boot_partition() verifies the target image before selecting it
  if (!p || esp_ota_set_boot_partition(p) != ESP_OK) { finish(BG_RB_FAILED); return false; }
  finish(result);
  esp_restart();   // does not return
  return true;
}

const char* result_word(uint8_t r) {
  switch (r) {
    case BG_CONFIRMED:        return "confirmed";
    case BG_CONFIRMED_MANUAL: return "confirmed (manual)";
    case BG_RB_CRASHLOOP:     return "ROLLED BACK (crash/reboot loop)";
    case BG_RB_NO_RX:         return "ROLLED BACK (no radio RX)";
    case BG_RB_BOOTLOADER:    return "ROLLED BACK (bootloader rejected image)";
    case BG_RB_MANUAL:        return "ROLLED BACK (manual)";
    case BG_RB_FAILED:        return "rollback FAILED (previous slot not bootable)";
    default:                  return "none";
  }
}

} // namespace

void bootguard_arm(const uint8_t* mid) {
  load();
  const esp_partition_t* run  = esp_ota_get_running_partition();
  const esp_partition_t* boot = esp_ota_get_boot_partition();     // the slot the apply just armed
  if (!run || !boot || run == boot) return;                        // nothing to guard
  g_st.pending = 1;
  g_st.boots = 0;
  if (mid) memcpy(g_st.mid, mid, 4); else memset(g_st.mid, 0, 4);
  strncpy(g_st.prev, run->label, sizeof(g_st.prev) - 1);  g_st.prev[sizeof(g_st.prev) - 1] = 0;
  strncpy(g_st.next, boot->label, sizeof(g_st.next) - 1); g_st.next[sizeof(g_st.next) - 1] = 0;
  save();                  // first: the trial also works without its id
  save_trial_id(boot);
}

bool g_booted = false;   // on_boot runs once (static ctor + Mesh::begin fallback)

void bootguard_on_boot() {
  if (g_booted) return;
  g_booted = true;
  load();
  if (!g_st.pending) return;
  const esp_partition_t* run = esp_ota_get_running_partition();
  if (!run || strcmp(run->label, g_st.next) != 0) {
    // We are not running the trial image: the bootloader already fell back (invalid image) or someone
    // re-flashed over USB. Either way the trial is over.
    // A fallback by the bootloader leaves the trial slot selected; a USB flash selects the slot it wrote. The
    // latter says nothing about the update, so it is not remembered as failed.
    const esp_partition_t* sel = esp_ota_get_boot_partition();
    bool reflashed = run && sel && strcmp(run->label, sel->label) == 0;
    // Except when the new image reset before the core marked it valid: the bootloader then marks its slot aborted, and
    // the IDF skips such a slot when it names the boot partition. A USB flash rewrites those marks.
    const esp_partition_t* next = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, g_st.next);
    esp_ota_img_states_t st;
    if (next && esp_ota_get_state_partition(next, &st) == ESP_OK
        && (st == ESP_OTA_IMG_ABORTED || st == ESP_OTA_IMG_INVALID)) reflashed = false;
    bool back_on_prev = run && !reflashed && strcmp(run->label, g_st.prev) == 0;
    if (back_on_prev) { memcpy(g_st.rej_mid, g_st.mid, 4); g_st.has_rej = 1; }
    finish(back_on_prev ? BG_RB_BOOTLOADER : BG_NONE);
    return;
  }
  // Someone flashed other firmware over USB into the trial slot (a normal USB flash writes app0 and selects it): it is
  // not on trial, and a rollback would remove it.
  if (other_image(run)) { finish(BG_NONE); return; }
  if (g_st.boots >= OTA_BOOTGUARD_MAX_BOOTS) {   // used up its boots without reaching confirmation
    do_rollback(BG_RB_CRASHLOOP);
    return;                                       // only if rollback failed
  }
  g_st.boots++;
  save();
}

void bootguard_loop(uint32_t uptime_ms, uint32_t rx_count) {
  if (!g_loaded || !g_st.pending) return;
  bool need_rx = OTA_BOOTGUARD_RX_DEADLINE_MS != 0;
  if (uptime_ms >= OTA_BOOTGUARD_CONFIRM_MS && (!need_rx || rx_count > 0)) {
    accept_mid();
    finish(BG_CONFIRMED);
    return;
  }
  if (need_rx && rx_count == 0 && uptime_ms >= OTA_BOOTGUARD_RX_DEADLINE_MS) {
    do_rollback(BG_RB_NO_RX);
  }
}

bool bootguard_pending() { load(); return g_st.pending != 0; }

#if defined(ENABLE_OTA)
// Count the boot BEFORE setup() runs: a trial image that crashes during board/radio init (before
// Mesh::begin) must still use up its boots, or a crash loop there would never roll back. Global
// constructors run after the flash driver is up; load() initialises NVS itself.
namespace { struct BootGuardEarly { BootGuardEarly() { bootguard_on_boot(); } } s_bootguard_early; }
#endif

bool bootguard_confirm() {
  load();
  if (!g_st.pending) return false;
  accept_mid();
  finish(BG_CONFIRMED_MANUAL);
  return true;
}

bool bootguard_rollback() {
  load();
  if (!g_st.prev[0]) {   // never trialled: fall back to "the other slot"
    const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
    if (!other) return false;
    strncpy(g_st.prev, other->label, sizeof(g_st.prev) - 1);
  }
  return do_rollback(BG_RB_MANUAL);
}

bool bootguard_rejected(const uint8_t* mid) {
  load();
  return mid && g_st.has_rej && memcmp(mid, g_st.rej_mid, 4) == 0;
}

bool bootguard_forget() {
  load();
  if (!g_st.has_rej) return false;
  g_st.has_rej = 0;
  save();
  return true;
}

const uint8_t* bootguard_rejected_mid() { load(); return g_st.has_rej ? g_st.rej_mid : nullptr; }

void bootguard_status(char* out, size_t n) {
  load();
  if (g_st.pending) {
    snprintf(out, n, "boot guard: TRIAL %s (boot %u/%u, fallback %s) - confirms after %lus uptime%s",
             g_st.next, (unsigned)g_st.boots, (unsigned)OTA_BOOTGUARD_MAX_BOOTS, g_st.prev,
             (unsigned long)(OTA_BOOTGUARD_CONFIRM_MS / 1000),
             OTA_BOOTGUARD_RX_DEADLINE_MS ? " + 1 RX" : "");
  } else {
    char rej[16] = "";
    if (g_st.has_rej)
      snprintf(rej, sizeof rej, " rej=%02X%02X%02X%02X", g_st.rej_mid[0], g_st.rej_mid[1], g_st.rej_mid[2], g_st.rej_mid[3]);
    snprintf(out, n, "boot guard: idle | last: %s | reset=%u%s", result_word(g_st.last),
             (unsigned)g_st.last_reset, rej);
  }
}

#else  // ---------------- non-ESP32: no-op ----------------

void bootguard_arm(const uint8_t*) {}
void bootguard_on_boot() {}
void bootguard_loop(uint32_t, uint32_t) {}
bool bootguard_pending() { return false; }
bool bootguard_confirm() { return false; }
bool bootguard_rollback() { return false; }
bool bootguard_rejected(const uint8_t*) { return false; }
bool bootguard_forget() { return false; }
const uint8_t* bootguard_rejected_mid() { return nullptr; }
void bootguard_status(char* out, size_t n) { snprintf(out, n, "boot guard: n/a on this platform"); }

#endif

} // namespace ota
} // namespace mesh
