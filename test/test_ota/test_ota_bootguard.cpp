// The ESP32 boot guard (OtaBootGuard) with two RAM slots, NVS in RAM and the boot selection as the IDF reports it.
#define ESP32_PLATFORM 1
#include <gtest/gtest.h>
#include <vector>
#include "helpers/ota/OtaBootGuard.cpp"

using namespace mesh::ota;

namespace {
const uint32_t SLOT = 0x10000;
std::vector<uint8_t> g_mem[2] = {std::vector<uint8_t>(SLOT, 0xFF), std::vector<uint8_t>(SLOT, 0xFF)};
esp_partition_t g_app[2] = {{0x10000, SLOT, "app0", g_mem[0].data()}, {0x20000, SLOT, "app1", g_mem[1].data()}};
int g_run, g_sel, g_state[2], g_restarts;      // running slot, selected slot, otadata state per slot (-1 = none)
const uint8_t MID[4] = {1, 2, 3, 4};

void flash(int slot, uint8_t seed, bool hash = true) {        // an ESP image: 2 segments that end on 16 bytes, checksum, digest
  auto& m = g_mem[slot]; std::fill(m.begin(), m.end(), 0xFF);
  m[0] = 0xE9; m[1] = 2; m[23] = hash;
  uint32_t o = 24;
  for (uint32_t len : {1000u, 2048u}) {
    for (int i = 0; i < 4; i++) { m[o + i] = 0; m[o + 4 + i] = (uint8_t)(len >> (8 * i)); }
    o += 8 + len;
  }
  o = (o / 16 + 1) * 16;                                      // the checksum is the last byte of this block
  if (hash) for (int i = 0; i < 32; i++) m[o + i] = (uint8_t)(seed + i);
}
void power_on() { g_loaded = g_booted = false; bootguard_on_boot(); }
// `from` runs, an update was written to the other slot and armed; the node restarts into it.
void arm(int from, const uint8_t* mid = MID, bool hash = true) {
  nvs_mock().clear(); g_restarts = 0; g_state[0] = g_state[1] = -1;
  flash(from, 10); flash(1 - from, 50, hash);
  g_loaded = false; g_run = from; g_sel = 1 - from;
  bootguard_arm(mid);
  g_run = g_sel;
}
void usb_flash(uint8_t seed) { flash(0, seed); g_run = g_sel = 0; g_state[0] = g_state[1] = -1; }   // app0 + boot_app0
}

const esp_partition_t* esp_partition_find_first(esp_partition_type_t, esp_partition_subtype_t, const char* label) {
  for (auto& p : g_app) if (!strcmp(p.label, label)) return &p;
  return nullptr;
}
const esp_partition_t* esp_ota_get_running_partition() { return &g_app[g_run]; }
const esp_partition_t* esp_ota_get_boot_partition() { return &g_app[g_sel]; }
esp_err_t esp_ota_set_boot_partition(const esp_partition_t* p) { g_sel = (int)(p - g_app); return ESP_OK; }
esp_err_t esp_ota_get_state_partition(const esp_partition_t* p, esp_ota_img_states_t* s) {
  if (g_state[p - g_app] < 0) return ESP_FAIL;
  *s = (esp_ota_img_states_t)g_state[p - g_app]; return ESP_OK;
}
int esp_reset_reason() { return 0; }
void esp_restart() { g_restarts++; g_run = g_sel; }

TEST(OtaBootGuard, ATrialThatIsNeverConfirmedIsRolledBack) {
  for (int from : {0, 1}) {
    arm(from);
    for (int i = 0; i < OTA_BOOTGUARD_MAX_BOOTS; i++) { power_on(); EXPECT_TRUE(bootguard_pending()); EXPECT_EQ(g_restarts, 0); }
    power_on();
    EXPECT_EQ(g_restarts, 1); EXPECT_EQ(g_run, from); EXPECT_TRUE(bootguard_rejected(MID));
  }
}

TEST(OtaBootGuard, FirmwareFlashedOverUsbIsNotOnTrial) {
  for (int from : {0, 1}) for (int boots : {0, 1, 3}) {
    arm(from);
    for (int i = 0; i < boots; i++) power_on();
    usb_flash(90);
    for (int i = 0; i < 5; i++) power_on();
    EXPECT_FALSE(bootguard_pending()) << from << boots;
    EXPECT_EQ(g_restarts, 0) << from << boots; EXPECT_EQ(g_run, 0);
    EXPECT_FALSE(bootguard_rejected(MID));
  }
}

TEST(OtaBootGuard, TheSameImageFlashedOverUsbStaysOnTrial) {
  arm(1); power_on(); usb_flash(50); power_on();
  EXPECT_TRUE(bootguard_pending());
}

TEST(OtaBootGuard, WithoutAUsableDigestTheTrialGoesOn) {
  arm(1, MID, false); power_on(); EXPECT_TRUE(bootguard_pending());     // image without a digest
  arm(1, nullptr); usb_flash(90); power_on(); EXPECT_TRUE(bootguard_pending());   // no manifest id
  arm(1);                                                              // armed by older firmware: the id is another trial's
  nvs_mock()["id"][0] ^= 1; nvs_mock()["id"][10] ^= 1; power_on(); EXPECT_TRUE(bootguard_pending());
  nvs_mock().erase("id"); power_on(); EXPECT_TRUE(bootguard_pending());
  arm(1); g_mem[0][24 + 7] = 0xFF; power_on(); EXPECT_TRUE(bootguard_pending());   // nonsense segment length
}

TEST(OtaBootGuard, TheDigestIsTheOneAtTheEndOfTheImage) {
  flash(0, 90); uint8_t d[32];
  ASSERT_TRUE(image_digest(&g_app[0], d));
  for (int i = 0; i < 32; i++) EXPECT_EQ(d[i], 90 + i);
}

TEST(OtaBootGuard, OlderFirmwareCanStillReadTheState) {
  arm(1); EXPECT_EQ(nvs_mock()["st"].size(), 48u);
}

TEST(OtaBootGuard, AnImageThatResetAtOnceIsRemembered) {
  for (int from : {0, 1}) {
    arm(from); g_run = g_sel = from; g_state[1 - from] = ESP_OTA_IMG_ABORTED;     // fell back; the IDF skips the slot
    power_on();
    EXPECT_FALSE(bootguard_pending()); EXPECT_TRUE(bootguard_rejected(MID));
  }
}
