#pragma once

// Shared OTA flash-layout constants for the nRF52840 (RAK4631) single-slot delta-apply path.
// SINGLE SOURCE OF TRUTH — keep byte-identical with the bootloader's src/ota_layout.h.
//
// The running app occupies [APP_BASE, app_end]; the primary LittleFS (InternalFS) starts at FS_START.
// MeshCore stages a verified+approved `.mota` in the free flash below FS_START (bottom-aligned), then
// sets GPREGRET_OTA_APPLY and resets; the bootloader scans [APP_BASE, FS_START) for it and applies it
// in place. These must match the bootloader and the running SoftDevice's app base.

#include <stdint.h>

#if defined(NRF52_PLATFORM)
extern "C" uint32_t __isr_vector[];   // the app's vector table: the linker places it at the app's flash origin
#endif

namespace mesh {
namespace ota {

// Nominal application base: the end of S140 v6 (RAK4631 and most boards). S140 v7 boards (T1000-E,
// XIAO nRF52840, Wio Tracker L1, ...) link the app at 0x27000, so on the device use mota_nrf52_app_base()
// below; this constant is the host/test value and the reference for the compile-time checks.
static const uint32_t MOTA_NRF52_APP_BASE   = 0x00026000u;  // S140 v6 end (== CODE_REGION_1_START)
// Staging ceiling: the lowest filesystem region above the app. RAK4631 companion builds use the
// extrafs ldscript with ExtraFS at 0xD4000..0xED000 (and InternalFS at 0xED000), while the repeater
// uses the default ldscript (InternalFS at 0xED000, 0xD4000..0xED000 free). 0xD4000 is the safe
// universal ceiling for ALL RAK4631 roles: staging below it never touches ExtraFS or InternalFS, and
// the app (~520 KB) sits well below 0xD4000 either way.
static const uint32_t MOTA_NRF52_FS_START   = 0x000D4000u;  // ExtraFS start (universal staging ceiling)
static const uint32_t MOTA_NRF52_FLASH_PAGE = 4096u;
// Apply journal: the last page below FS_START belongs to the bootloader, which records there which `.mota`
// it is applying and which in-place steps are done, so a power cut mid-apply RESUMES on the next boot.
// The app stages strictly below it. Compatible both ways: an older bootloader scans below FS_START and finds
// this container; an older app's container (ending at FS_START) overlaps the journal and a journalling
// bootloader refuses it — safe, nothing applied. Mirror of the bootloader's MOTA_NRF52_JOURNAL/STAGE_TOP.
static const uint32_t MOTA_NRF52_JOURNAL    = MOTA_NRF52_FS_START - MOTA_NRF52_FLASH_PAGE;   // 0xD3000
static const uint32_t MOTA_NRF52_STAGE_TOP  = MOTA_NRF52_JOURNAL;   // a staged container ends at/below this
static const uint8_t  GPREGRET_OTA_APPLY    = 0x6Au;        // distinct from DFU magics 0x57/0x4E/0xA8

// High staging layout (bootloader MOTA_BL_FEAT_HIGH_STAGE). Repeater and sensor builds have no ExtraFS: their
// ldscript gives the app flash up to InternalFS (0xED000) and 0xD4000..0xED000 is free. There the container
// may end at the page below InternalFS, the journal is that page, and the apply is requested with
// GPREGRET_OTA_APPLY_HIGH. Room for a staged delta: 0xEC000 - 0xC6000 = 155,648 B instead of 53,248 B.
// Used only when the role says so, the link map agrees and the bootloader supports it (mota_nrf52_stage_top
// in OtaBlInfo.h). Mirror of the bootloader's *_HIGH constants.
static const uint32_t MOTA_NRF52_FS_START_HIGH  = 0x000ED000u;   // InternalFS start
static const uint32_t MOTA_NRF52_JOURNAL_HIGH   = MOTA_NRF52_FS_START_HIGH - MOTA_NRF52_FLASH_PAGE;   // 0xEC000
static const uint32_t MOTA_NRF52_STAGE_TOP_HIGH = MOTA_NRF52_JOURNAL_HIGH;
static const uint8_t  GPREGRET_OTA_APPLY_HIGH   = 0x6Bu;

// In-place patches are built with --inplace-memory = this (the apply workspace, from APP_BASE up).
// It must hold the new image (a T096 repeater is ~605 KB) with some pages to spare, else the delta grows; what
// is above it is the room for the staged delta: 0xC6000..0xEC000 on a repeater/sensor (high staging),
// 0xC6000..0xD3000 on the rest. The value here is what the push page uses: it gives `ota self` its
// "max delta". App and bootloader take the size from the patch itself, so a 608 KB package (0x98000, the
// default until 2026-12-28) still installs, and nodes with older firmware take 640 KB ones. The bootloader
// also bounds writes to < the (scanned) mota start, so a mis-sized memory still fails safe.
static const uint32_t MOTA_NRF52_INPLACE_MEMORY = 0x000A0000u;  // 640 KB (APP_BASE .. 0xC6000)

// Bootloader flash region (nRF52840: 39 KB ending just below the CF2/MBR-params pages). The app scans
// this for the bootloader capability marker (OtaBlInfo.h) to know whether THIS device's bootloader can
// actually apply a .mota before staging+approving+rebooting.
static const uint32_t MOTA_NRF52_BL_START = 0x000F4000u;
static const uint32_t MOTA_NRF52_BL_END   = 0x000FE000u;

// The running application's real start address. On the device it is where the linker put the vector table
// (the board's ldscript: 0x26000 for S140 v6, 0x27000 for v7), which is also the base the OTAFIX bootloader
// uses (DFU_BANK_0_REGION_START). 0 = not plausible: callers must then refuse to stage (fail closed).
inline uint32_t mota_nrf52_app_base() {
#if defined(NRF52_PLATFORM)
  const uint32_t a = (uint32_t)(uintptr_t)__isr_vector;
  if ((a % MOTA_NRF52_FLASH_PAGE) != 0 || a < 0x1000u || a >= MOTA_NRF52_STAGE_TOP) return 0;
  return a;
#else
  return MOTA_NRF52_APP_BASE;
#endif
}

// Compile-time layout-ordering invariants. If a constant above is edited inconsistently these fail the
// BUILD rather than silently letting a stage/apply corrupt the filesystem (user prefs) or the app.
static_assert((MOTA_NRF52_APP_BASE % MOTA_NRF52_FLASH_PAGE) == 0, "APP_BASE must be page-aligned");
static_assert((MOTA_NRF52_FS_START % MOTA_NRF52_FLASH_PAGE) == 0, "FS_START must be page-aligned");
static_assert(MOTA_NRF52_APP_BASE < MOTA_NRF52_FS_START,  "app must precede the staging ceiling");
static_assert(MOTA_NRF52_FS_START < MOTA_NRF52_BL_START,  "staging (+FS) must end below the bootloader");
static_assert(MOTA_NRF52_BL_START < MOTA_NRF52_BL_END,    "bootloader region must be non-empty");
// The in-place apply workspace [APP_BASE, APP_BASE+INPLACE_MEMORY) must end at/below the staging ceiling,
// so an in-place apply never writes into ExtraFS/InternalFS (where user prefs live).
static_assert(MOTA_NRF52_APP_BASE + MOTA_NRF52_INPLACE_MEMORY <= MOTA_NRF52_STAGE_TOP,
              "in-place apply workspace must end at or below the staging ceiling");
static_assert(MOTA_NRF52_STAGE_TOP + MOTA_NRF52_FLASH_PAGE == MOTA_NRF52_FS_START,
              "the journal is exactly the one page between the staging ceiling and the filesystem");

// True when this build may use the high staging layout: its role keeps 0xD4000..0xED000 free (no ExtraFS),
// its link map really gives the app flash up to InternalFS (`flash_end` = the ldscript's FLASH end, 0xD4000
// with an *_extrafs ldscript) and the bootloader announces MOTA_BL_FEAT_HIGH_STAGE (`bl_high`). Pure, tested.
inline bool mota_nrf52_high_stage_ok(bool role_keeps_free, uint32_t flash_end, bool bl_high) {
  return role_keeps_free && flash_end >= MOTA_NRF52_FS_START_HIGH && bl_high;
}

// The apply workspace a detools in-place patch was built for (its --inplace-memory): the header is
// [type<<4 | compression] then memory_size as a detools size varint (6 value bits, then 7 per byte, bit 7 =
// more). The bootloader writes [app base, app base + this) and refuses a container staged below that end.
// Returns 0 if the header is not readable or the patch is not an in-place one (type 1 in the high nibble).
inline uint32_t mota_inplace_memory_size(const uint8_t* patch, uint32_t len) {
  if (len < 2 || ((patch[0] >> 4) & 7) != 1) return 0;
  uint32_t i = 1, v = patch[1] & 0x3fu, sh = 6;
  while (patch[i] & 0x80u) {
    if (++i >= len || sh > 27) return 0;
    v |= (uint32_t)(patch[i] & 0x7fu) << sh; sh += 7;
  }
  return v;
}

// Plan where to stage a received `.mota` of `total_size` bytes. It is placed bottom-aligned so its
// 5-byte trailer ends exactly at FS_START (the bootloader scans downward from there), and it must sit
// ENTIRELY within [app_end, FS_START): above the running image (`app_end` = APP_BASE + its EndF image_len)
// and below the filesystem region (ExtraFS/InternalFS — where user prefs live, assumed immutable).
// Returns false (and leaves out_start untouched) if it does not fit. This is the SINGLE place the FS
// ceiling + app-collision bounds are enforced; begin()/reopen() both go through it. Pure — no flash I/O —
// so it is unit-tested natively in test/test_ota/test_ota_flashplan.cpp.
// `stage_top` is MOTA_NRF52_STAGE_TOP, or MOTA_NRF52_STAGE_TOP_HIGH where the high layout is in use.
inline bool mota_nrf52_stage_plan(uint32_t total_size, uint32_t app_end, uint32_t& out_start,
                                  uint32_t app_base = MOTA_NRF52_APP_BASE,
                                  uint32_t stage_top = MOTA_NRF52_STAGE_TOP) {
  if (app_base == 0 || app_end < app_base) return false;        // running image extent unknown: fail closed
  if (stage_top != MOTA_NRF52_STAGE_TOP && stage_top != MOTA_NRF52_STAGE_TOP_HIGH) return false;
  if (app_base >= stage_top) return false;
  const uint32_t capacity = stage_top - app_base;
  if (total_size < 13 || total_size > capacity) return false;   // 13 = header(8)+trailer(5); must fit below the journal
  uint32_t start = (stage_top - total_size) & ~(MOTA_NRF52_FLASH_PAGE - 1);  // bottom-align down
  if (start < app_end) return false;                            // would overlap the running image
  out_start = start;
  return true;
}

} // namespace ota
} // namespace mesh
