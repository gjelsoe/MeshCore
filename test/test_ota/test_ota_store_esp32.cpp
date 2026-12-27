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
