// The ESP32 slot store (OtaStoreFlashEsp32) on a RAM partition.
#define ESP32_PLATFORM 1
#define OTA_FLASH_STORE 1
#include <gtest/gtest.h>
#include <vector>
#include "esp_ota_ops.h"
#include "helpers/ota/OtaStoreFlashEsp32.cpp"

using namespace mesh::ota;

namespace {
const uint32_t SLOT = 0x1E0000;
std::vector<uint8_t> g_slot(SLOT, 0xFF);
esp_partition_t g_part = {0x10000, SLOT, "app1", g_slot.data()};
}
const esp_partition_t* esp_ota_get_next_update_partition(const esp_partition_t*) { return &g_part; }

namespace {
struct Staged {                                  // a finished container of `total` bytes, leaves up to `meta`
  OtaStoreFlashEsp32 st; std::vector<uint8_t> data;
  Staged(bool full, uint32_t image, uint32_t meta, uint32_t pay) {
    std::fill(g_slot.begin(), g_slot.end(), 0xFF);
    for (uint32_t i = 0; i < meta + pay + 5; i++) data.push_back((uint8_t)(i * 31 + (i >> 8)));
    EXPECT_TRUE(st.plan_layout(full, image, meta, pay));
    EXPECT_TRUE(st.begin((uint32_t)data.size()));
    for (uint32_t o = 0; o < data.size(); o += 700)
      EXPECT_TRUE(st.write(o, &data[o], std::min<uint32_t>(700, (uint32_t)data.size() - o)));
    st.finalize();
  }
  bool intact() const {
    std::vector<uint8_t> b(data.size());
    return st.staged_size() == data.size() && st.read(0, b.data(), (uint32_t)b.size()) && b == data;
  }
};
}

TEST(OtaStoreEsp32, ARefusedLayoutLeavesTheStagedContainerReadable) {
  for (bool full : {false, true}) {
    Staged s(full, full ? 20000 : 900000, 500, 20000);
    ASSERT_TRUE(s.intact());
    const uint32_t ws = s.st.write_start();
    EXPECT_FALSE(s.st.plan_layout(false, SLOT - 4096, 2700, 300000));      // decoded image would reach the container
    EXPECT_FALSE(s.st.plan_layout(true, SLOT - 2048, 16000, SLOT - 2048));   // no room for its leaves
    EXPECT_FALSE(s.st.plan_layout(false, 1000, 80000, 100000));             // too many leaves
    EXPECT_FALSE(s.st.plan_layout(true, 1000, 300, 0xFFFFFF00u));           // nonsense sizes
    EXPECT_TRUE(s.intact()) << "full=" << full;
    EXPECT_EQ(s.st.write_start(), ws); EXPECT_EQ(s.st.is_full(), full);
  }
}

// A container with a manifest that parses (hashes left zero): 1 KB blocks, `kb` KB of payload.
static std::vector<uint8_t> container(uint32_t kb, bool full, uint8_t seed) {
  const uint32_t pay = kb * 1024, meta = 8 + MOTA_MFL + kb * OTA_HASH_LEN, total = meta + pay + 5;
  std::vector<uint8_t> c(total);
  for (uint32_t i = 8 + MOTA_MFL; i < total; i++) c[i] = (uint8_t)(i * 7 + seed);
  auto w32 = [&](uint32_t o, uint32_t v) { for (int i = 0; i < 4; i++) c[o + i] = (uint8_t)(v >> (8 * i)); };
  memcpy(&c[0], MOTA_MAGIC, 4); w32(4, total);
  c[8] = MOTA_FORMAT_VER; c[8 + MOTA_OFF_FLAGS] = full ? MFLAG_FULL : 0;
  w32(8 + MOTA_OFF_IMAGE_SIZE, full ? pay : 300000); w32(8 + MOTA_OFF_PAYLOAD_SIZE, pay);
  c[8 + MOTA_OFF_BSL] = 10; c[8 + MOTA_OFF_ROOT] = seed; c[8 + MOTA_OFF_CODEC] = full ? 0 : 1;
  return c;
}
static void stage(OtaStoreFlashEsp32& st, const std::vector<uint8_t>& c, uint32_t bytes, bool full) {
  const uint32_t kb = (uint32_t)(c.size() - 5 - 8 - MOTA_MFL) / (1024 + OTA_HASH_LEN);
  const uint32_t meta = 8 + MOTA_MFL + kb * OTA_HASH_LEN;
  ASSERT_TRUE(st.plan_layout(full, full ? kb * 1024 : 300000, meta, kb * 1024));
  ASSERT_TRUE(st.begin((uint32_t)c.size()));
  ASSERT_TRUE(st.write(0, c.data(), bytes));
}

TEST(OtaStoreEsp32, AnUnfinishedDownloadIsFoundAfterARebootAlthoughOlderOnesWereStaged) {
  for (bool old_full : {false, true}) for (bool full : {false, true}) {
    std::fill(g_slot.begin(), g_slot.end(), 0xFF);
    const auto old1 = container(8, old_full, 1), neu = container(120, full, 3);
    { OtaStoreFlashEsp32 st; stage(st, old1, (uint32_t)old1.size(), old_full); st.finalize(); }
    { OtaStoreFlashEsp32 st; ASSERT_TRUE(st.reopen()); ASSERT_EQ(st.staged_size(), old1.size()); }
    // a second leftover, as nodes in the field can have: its header page, where the store would have put it
    const auto old2 = container(40, false, 2);
    memcpy(&g_slot[(SLOT - old2.size()) / 4096 * 4096], old2.data(), 4096);
    { OtaStoreFlashEsp32 st; stage(st, neu, 20000, full); st.checkpoint(); }
    OtaStoreFlashEsp32 st;                                                // "reboot"
    ASSERT_TRUE(st.reopen());
    EXPECT_EQ(st.staged_size(), neu.size()) << "old_full=" << old_full << " full=" << full;
    std::vector<uint8_t> b(20000);
    ASSERT_TRUE(st.read(0, b.data(), 20000)); EXPECT_TRUE(std::equal(b.begin(), b.end(), neu.begin()));
    st.discard();
    OtaStoreFlashEsp32 none; EXPECT_FALSE(none.reopen()) << "`ota cancel` must not bring an older one back";
  }
}

TEST(OtaStoreEsp32, ARefusedLayoutKeepsTheOldContainerInFlash) {
  std::fill(g_slot.begin(), g_slot.end(), 0xFF);
  const auto old1 = container(8, false, 1);
  OtaStoreFlashEsp32 st; stage(st, old1, (uint32_t)old1.size(), false); st.finalize();
  const auto before = g_slot;
  EXPECT_FALSE(st.plan_layout(false, SLOT - 4096, 2700, 300000));
  EXPECT_EQ(g_slot, before);
}
