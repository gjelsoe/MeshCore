// The nRF52 staging store (OtaStoreFlashNrf52) on RAM mapped at the real flash addresses. Linux only (macOS keeps
// the low 4 GB unmapped). The layout headers are included before NRF52_PLATFORM is defined: no linker symbols.
#if defined(__linux__)
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <vector>
#include "helpers/ota/OtaFlashLayout_nrf52.h"
#include "helpers/ota/OtaBlInfo.h"
#include "helpers/ota/OtaSelf.h"
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

namespace mesh { namespace ota {
static uint32_t g_top = MOTA_NRF52_STAGE_TOP;
static uint32_t mota_nrf52_stage_top() { return g_top; }
static bool self_fw(SelfFwInfo& fi) { fi = SelfFwInfo(); fi.valid = true; fi.image_len = 500000; return true; }
}}
#define ota_self_firmware self_fw
#define NRF52_PLATFORM 1
#define OTA_FLASH_STORE 1
#include "helpers/ota/OtaStoreFlashNrf52.cpp"

using namespace mesh::ota;

namespace {
const uint32_t BASE = MOTA_NRF52_APP_BASE, END = MOTA_NRF52_FS_START_HIGH, APP_END = BASE + 500000;
bool map_flash() {
  static void* p = mmap((void*)(uintptr_t)BASE, END - BASE, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (p != (void*)(uintptr_t)BASE) return false;
  memset(p, 0xFF, END - BASE);
  return true;
}
std::vector<uint8_t> container(uint32_t total, uint8_t seed) {
  std::vector<uint8_t> c(total);
  for (uint32_t i = 8; i < total; i++) c[i] = (uint8_t)(i * 7 + (i >> 8) + seed);
  memcpy(&c[0], MOTA_MAGIC, 4); for (int i = 0; i < 4; i++) c[4 + i] = (uint8_t)(total >> (8 * i));
  return c;
}
void put(const std::vector<uint8_t>& c, uint32_t bytes) {   // leftover: its first `bytes`, where begin() stages it
  uint32_t start; ASSERT_TRUE(mota_nrf52_stage_plan((uint32_t)c.size(), APP_END, start, BASE, g_top));
  memcpy((void*)(uintptr_t)start, c.data(), bytes);
}
}

TEST(OtaStoreNrf52, AnUnfinishedDownloadIsFoundAfterARebootAlthoughOlderOnesWereStaged) {
  if (!map_flash()) GTEST_SKIP() << "the flash addresses are not free in this process";
  for (uint32_t top : {MOTA_NRF52_STAGE_TOP, MOTA_NRF52_STAGE_TOP_HIGH}) {
    map_flash(); g_top = top;
    const auto old1 = container(9000, 1), old2 = container(30000, 2), neu = container(70000, 3);
    static OtaStoreFlashNrf52 a, b, c;
    ASSERT_TRUE(a.begin((uint32_t)old1.size())); ASSERT_TRUE(a.write(0, old1.data(), (uint32_t)old1.size())); a.finalize();
    put(old2, 4096);                                      // two leftovers, as nodes in the field can have
    // the running image is never touched, whatever it holds
    const auto app = container(top - (APP_END / 4096 * 4096) - 100, 9);
    memcpy((void*)(uintptr_t)(APP_END / 4096 * 4096), app.data(), 200);
    ASSERT_TRUE(b.begin((uint32_t)neu.size()));
    ASSERT_TRUE(b.write(0, neu.data(), 20000)); b.checkpoint();
    EXPECT_EQ(0, memcmp((void*)(uintptr_t)(APP_END / 4096 * 4096), app.data(), 200));
    ASSERT_TRUE(c.reopen());                              // "reboot"
    EXPECT_EQ(c.staged_size(), neu.size());
    std::vector<uint8_t> r(20000);
    ASSERT_TRUE(c.read(0, r.data(), 20000)); EXPECT_TRUE(std::equal(r.begin(), r.end(), neu.begin()));
    c.discard();
    EXPECT_FALSE(c.reopen()) << "`ota cancel` must not bring an older one back";
  }
  g_top = MOTA_NRF52_STAGE_TOP;
}

TEST(OtaStoreNrf52, AnEmptyStagingAreaCostsNoErase) {
  if (!map_flash()) GTEST_SKIP() << "the flash addresses are not free in this process";
  static OtaStoreFlashNrf52 st;
  const uint32_t n = flash_nrf5x_pages();
  ASSERT_TRUE(st.begin(50000)); EXPECT_EQ(flash_nrf5x_pages(), n);
  st.checkpoint(); ASSERT_TRUE(st.begin(50000)); // garbage page 0 without magic
  EXPECT_FALSE(st.begin(400000)) << "would reach the running image";
}
#endif
