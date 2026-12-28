#include <gtest/gtest.h>

#include "helpers/ota/OtaFlashLayout_nrf52.h"

using namespace mesh::ota;

// These lock down the nRF52 (RAK4631) single-slot staging geometry that OtaStoreFlashNrf52::begin()/
// reopen() rely on. A received `.mota` is placed bottom-aligned below the filesystem region — ExtraFS
// (0xD4000) / InternalFS (0xED000), where the node's user preferences live — and above the running image.
// The prefs region is assumed IMMUTABLE (its bytes are outside the served/hashed self-image), so staging
// or an in-place apply must never reach into it. If a layout constant or the placement math is edited
// inconsistently, these fail here instead of silently corrupting prefs / the app on real hardware.

static constexpr uint32_t CAP = MOTA_NRF52_STAGE_TOP - MOTA_NRF52_APP_BASE;   // 0xAE000, 696 KB

// A typical running image (~520 KB) leaves room; the container lands strictly within (app_end, STAGE_TOP].
TEST(OtaFlashPlan, StagesBelowFilesystemAndAboveApp) {
  uint32_t app_end = MOTA_NRF52_APP_BASE + 520u * 1024u;
  uint32_t start = 0xDEADBEEF;
  ASSERT_TRUE(mota_nrf52_stage_plan(64u * 1024u, app_end, start));
  EXPECT_GE(start, app_end);                                    // never overlaps the running image
  EXPECT_LE(start + 64u * 1024u, MOTA_NRF52_STAGE_TOP);          // never reaches into ExtraFS/InternalFS/prefs
  EXPECT_EQ(start % MOTA_NRF52_FLASH_PAGE, 0u);                 // page-aligned (the flash erase unit)
}

// Bottom-aligned: the container's trailer ends AT STAGE_TOP (the bootloader scans downward from there),
// so start is the page-aligned STAGE_TOP - total_size and sits within one page of the ceiling.
TEST(OtaFlashPlan, BottomAlignedTrailerEndsAtCeiling) {
  uint32_t start = 0;
  uint32_t total = 100000;
  ASSERT_TRUE(mota_nrf52_stage_plan(total, MOTA_NRF52_APP_BASE, start));
  EXPECT_EQ(start, (MOTA_NRF52_STAGE_TOP - total) & ~(MOTA_NRF52_FLASH_PAGE - 1));
  EXPECT_LE(start + total, MOTA_NRF52_STAGE_TOP);
  EXPECT_GT(start + total, MOTA_NRF52_STAGE_TOP - MOTA_NRF52_FLASH_PAGE);   // within one page of the ceiling
}

// An exactly-capacity container (no app below it) fills the whole staging region; one byte more never fits.
TEST(OtaFlashPlan, RejectsOversizedContainer) {
  uint32_t start = 0;
  ASSERT_TRUE(mota_nrf52_stage_plan(CAP, MOTA_NRF52_APP_BASE, start));
  EXPECT_EQ(start, MOTA_NRF52_APP_BASE);                        // exactly fills [APP_BASE, STAGE_TOP)
  EXPECT_EQ(start + CAP, MOTA_NRF52_STAGE_TOP);
  EXPECT_FALSE(mota_nrf52_stage_plan(CAP + 1, MOTA_NRF52_APP_BASE, start));
}

// A container that would fit below STAGE_TOP on its own but overlaps the running image is refused —
// the pull fails cleanly rather than corrupting the app that is currently executing.
TEST(OtaFlashPlan, RejectsCollisionWithRunningImage) {
  uint32_t app_end = MOTA_NRF52_STAGE_TOP - 8u * 1024u;         // only 8 KB free below the ceiling
  uint32_t start = 0;
  EXPECT_TRUE(mota_nrf52_stage_plan(4u * 1024u, app_end, start));       // 4 KB fits in the 8 KB gap
  EXPECT_GE(start, app_end);
  EXPECT_FALSE(mota_nrf52_stage_plan(16u * 1024u, app_end, start));     // 16 KB does not
}

// Minimum container is header(8)+trailer(5)=13 bytes; anything smaller is not a container.
TEST(OtaFlashPlan, RejectsUndersizedContainer) {
  uint32_t start = 0;
  EXPECT_FALSE(mota_nrf52_stage_plan(12, MOTA_NRF52_APP_BASE, start));
  EXPECT_TRUE(mota_nrf52_stage_plan(13, MOTA_NRF52_APP_BASE, start));
}

// The user-preferences filesystems (ExtraFS @ 0xD4000, InternalFS @ 0xED000) are entirely ABOVE any
// staged container AND above the in-place apply workspace — the immutability the shared-firmware hashes
// depend on. Hard-code the FS addresses here (independent of the layout header) so a future edit to
// FS_START that drifts into a filesystem is caught.
TEST(OtaFlashPlan, PrefsRegionNeverStaged) {
  const uint32_t EXTRAFS_START    = 0xD4000u;   // companion ExtraFS (CustomLFS(0xD4000, 0x19000))
  const uint32_t INTERNALFS_START = 0xED000u;   // primary LittleFS (holds /com_prefs)
  EXPECT_LE(MOTA_NRF52_FS_START, EXTRAFS_START);      // staging ceiling at/below the first filesystem
  EXPECT_LT(EXTRAFS_START, INTERNALFS_START);
  // the largest possible staged container still ends at the ceiling, never into a filesystem
  uint32_t start = 0;
  ASSERT_TRUE(mota_nrf52_stage_plan(CAP, MOTA_NRF52_APP_BASE, start));
  EXPECT_LE(start + CAP, EXTRAFS_START);
  // and the in-place apply workspace ends below the filesystem too
  EXPECT_LE(MOTA_NRF52_APP_BASE + MOTA_NRF52_INPLACE_MEMORY, EXTRAFS_START);
}

// out_start is only written on success — a rejected plan must not clobber the caller's variable.
TEST(OtaFlashPlan, LeavesOutputUntouchedOnReject) {
  uint32_t start = 0x1234ABCD;
  EXPECT_FALSE(mota_nrf52_stage_plan(CAP + 1, MOTA_NRF52_APP_BASE, start));
  EXPECT_EQ(start, 0x1234ABCDu);
}

// The bootloader's apply journal (the page just below FS_START) must never receive staged container bytes:
// for every size that fits, the container ends at/below STAGE_TOP, i.e. strictly before the journal page.
TEST(OtaFlashPlan, JournalPageNeverStaged) {
  EXPECT_EQ(MOTA_NRF52_JOURNAL, MOTA_NRF52_FS_START - MOTA_NRF52_FLASH_PAGE);
  for (uint32_t total = 13; total <= CAP; total += 997) {
    uint32_t start = 0;
    ASSERT_TRUE(mota_nrf52_stage_plan(total, MOTA_NRF52_APP_BASE, start));
    EXPECT_LE(start + total, MOTA_NRF52_JOURNAL) << "total=" << total;
  }
  uint32_t start = 0;
  EXPECT_FALSE(mota_nrf52_stage_plan(CAP + 1, MOTA_NRF52_APP_BASE, start));   // one byte too many -> refused
}

// S140 v7 boards link the app at 0x27000: with that base the plan uses 4 KB less room and still never
// stages over the running image; an unknown base (0) or an app end below the base is refused (fail closed).
TEST(OtaFlashPlan, SoftDeviceV7BaseAndFailClosed) {
  const uint32_t V7 = 0x00027000u;
  const uint32_t cap_v7 = MOTA_NRF52_STAGE_TOP - V7;
  uint32_t start = 0;
  ASSERT_TRUE(mota_nrf52_stage_plan(cap_v7, V7, start, V7));
  EXPECT_EQ(start, V7);                                                     // exactly fills [v7 base, STAGE_TOP)
  EXPECT_FALSE(mota_nrf52_stage_plan(cap_v7 + 1, V7, start, V7));           // 4 KB less than on S140 v6
  const uint32_t app_end = V7 + 520u * 1024u;
  ASSERT_TRUE(mota_nrf52_stage_plan(64u * 1024u, app_end, start, V7));
  EXPECT_GE(start, app_end);                                                // above the running image
  EXPECT_FALSE(mota_nrf52_stage_plan(1000, app_end, start, 0));             // base unknown
  EXPECT_FALSE(mota_nrf52_stage_plan(1000, V7 - 4096u, start, V7));         // app end below the base
}

// High staging layout (repeater/sensor builds + a bootloader with MOTA_BL_FEAT_HIGH_STAGE). The container ends
// below the page under InternalFS (0xEC000, the high journal), never in it; the room above the in-place apply
// workspace is 155,648 B instead of 53,248 B.
TEST(OtaFlashPlan, HighLayoutStagesBelowTheHighJournal) {
  EXPECT_EQ(MOTA_NRF52_JOURNAL_HIGH, 0xEC000u);
  EXPECT_EQ(MOTA_NRF52_JOURNAL_HIGH + MOTA_NRF52_FLASH_PAGE, MOTA_NRF52_FS_START_HIGH);   // InternalFS
  EXPECT_EQ(MOTA_NRF52_STAGE_TOP - (MOTA_NRF52_APP_BASE + MOTA_NRF52_INPLACE_MEMORY), 53248u);
  EXPECT_EQ(MOTA_NRF52_STAGE_TOP_HIGH - (MOTA_NRF52_APP_BASE + MOTA_NRF52_INPLACE_MEMORY), 155648u);
  const uint32_t app_end = MOTA_NRF52_APP_BASE + 590968u;        // the large T096 18.13.16 image
  const uint32_t total = 150000u;                                // a large delta
  uint32_t lo = 0, hi = 0;
  EXPECT_FALSE(mota_nrf52_stage_plan(total, app_end, lo));       // low: it would overlap the running image
  ASSERT_TRUE(mota_nrf52_stage_plan(total, app_end, hi, MOTA_NRF52_APP_BASE, MOTA_NRF52_STAGE_TOP_HIGH));
  EXPECT_GE(hi, MOTA_NRF52_APP_BASE + MOTA_NRF52_INPLACE_MEMORY);   // high: above the apply workspace
  EXPECT_LE(hi + total, MOTA_NRF52_STAGE_TOP_HIGH);
  EXPECT_GT(hi + total, MOTA_NRF52_STAGE_TOP_HIGH - MOTA_NRF52_FLASH_PAGE);
  // only the two known ceilings are accepted
  EXPECT_FALSE(mota_nrf52_stage_plan(1000, app_end, hi, MOTA_NRF52_APP_BASE, MOTA_NRF52_FS_START_HIGH));
  EXPECT_FALSE(mota_nrf52_stage_plan(1000, app_end, hi, MOTA_NRF52_APP_BASE, MOTA_NRF52_FS_START));
}

// The high layout needs all three: the role keeps ExtraFS's region free, the link map gives the app flash up
// to InternalFS (an *_extrafs ldscript ends at 0xD4000), and the bootloader supports it.
TEST(OtaFlashPlan, HighLayoutNeedsRoleLinkMapAndBootloader) {
  EXPECT_TRUE(mota_nrf52_high_stage_ok(true, 0xED000u, true));
  EXPECT_FALSE(mota_nrf52_high_stage_ok(false, 0xED000u, true));   // companion / other roles
  EXPECT_FALSE(mota_nrf52_high_stage_ok(true, 0xD4000u, true));    // extrafs ldscript
  EXPECT_FALSE(mota_nrf52_high_stage_ok(true, 0u, true));          // link map unknown
  EXPECT_FALSE(mota_nrf52_high_stage_ok(true, 0xED000u, false));   // older bootloader
}

// The workspace size is read from the detools in-place header (type byte, then a size varint).
TEST(OtaFlashPlan, InplaceMemorySizeFromPatchHeader) {
  const uint8_t p608[] = { 0x10, 0x80, 0x80, 0x4c, 0x00 };       // in-place, memory 0x98000
  const uint8_t p640[] = { 0x10, 0x80, 0x80, 0x50, 0x00 };       // memory 0xA0000
  const uint8_t p576[] = { 0x10, 0x80, 0x80, 0x48, 0x00 };       // memory 0x90000
  const uint8_t small[] = { 0x10, 0x3f };                         // memory 63
  const uint8_t cut[] = { 0x10, 0x80, 0x80 };                     // varint runs past the end
  EXPECT_EQ(mota_inplace_memory_size(p608, sizeof p608), 0x98000u);
  EXPECT_EQ(mota_inplace_memory_size(p640, sizeof p640), 0xA0000u);
  EXPECT_EQ(mota_inplace_memory_size(p576, sizeof p576), 0x90000u);
  EXPECT_EQ(mota_inplace_memory_size(small, sizeof small), 63u);
  EXPECT_EQ(mota_inplace_memory_size(cut, sizeof cut), 0u);
  EXPECT_EQ(mota_inplace_memory_size(p608, 1), 0u);
}

// Codec 4: the app decodes the whole LZMA stream with the bootloader's own decoder before approving.
#include "helpers/ota/OtaInplaceLzma.h"
#include "inplace_lzma_vectors.h"
#include <vector>

TEST(OtaInplaceLzma, DecodesTheBootloaderVector) {
  InplaceLzmaInfo li; const char* why = "";
  ASSERT_TRUE(mota_inplace_lzma_check(INPLACE_LZMA_PAYLOAD, sizeof(INPLACE_LZMA_PAYLOAD), li, &why)) << why;
  EXPECT_EQ(li.patch_len, INPLACE_LZMA_PATCH_LEN);
  EXPECT_EQ(li.memory_size, mota_inplace_memory_size(INPLACE_PATCH_HEAD, sizeof(INPLACE_PATCH_HEAD)));
  EXPECT_EQ(li.memory_size, 0x98000u);
}

TEST(OtaInplaceLzma, RefusesWhatTheBootloaderCannotDecode) {
  InplaceLzmaInfo li; const char* why = "";
  std::vector<uint8_t> p(INPLACE_LZMA_PAYLOAD, INPLACE_LZMA_PAYLOAD + sizeof(INPLACE_LZMA_PAYLOAD));
  auto bad = [&](std::vector<uint8_t> v) { return !mota_inplace_lzma_check(v.data(), (uint32_t)v.size(), li, &why); };
  { auto v = p; v[0] = 0x5d; EXPECT_TRUE(bad(v)); }                    // lc=3 lp=0 pb=2 (the LZMA default)
  { auto v = p; v[3] = 0x01; EXPECT_TRUE(bad(v)); }                    // 64 KB+ dictionary
  { auto v = p; for (int i = 5; i < 13; i++) v[i] = 0xff; EXPECT_TRUE(bad(v)); }   // size unknown (end marker)
  { auto v = p; v.resize(v.size() / 2); EXPECT_TRUE(bad(v)); }        // cut short
  { auto v = p; v[5] = (uint8_t)(v[5] + 1); EXPECT_TRUE(bad(v)); }    // header claims one byte more
  { auto v = p; v[v.size() / 2] ^= 0x55; EXPECT_TRUE(bad(v)); }       // corrupt in the middle
}

TEST(OtaFlashPlan, InplaceMemorySizeNeedsAnInplacePatch) {
  const uint8_t seq[] = { 0x00, 0x80, 0x80, 0x4c };                 // type 0 = sequential
  EXPECT_EQ(mota_inplace_memory_size(seq, sizeof seq), 0u);
}
