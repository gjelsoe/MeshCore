#include <gtest/gtest.h>

#include <vector>
#include "helpers/ota/OtaBlImage.h"
#include "helpers/ota/OtaFit.h"

using namespace mesh::ota;

// Bootloader images over OTA (codec 5): the app's checks before approving one (OtaBlImage.h) mirror the
// OTAFIX bootloader's bl_image_check(). A synthetic 40 KB region: 0xFF, a vector table, and a MOTABLDR marker.

namespace {

const uint32_t MARK = 0x90DC;   // marker offset inside the region (as in a real T096 build: 0xFD0DC)

void put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

std::vector<uint8_t> region(const char* board = "heltec_t096", uint16_t sd = 0x0611, uint16_t codecs = 0x34,
                            uint8_t features = 0x07, uint32_t blv = 0x000902, uint16_t release = 0) {
  std::vector<uint8_t> r(MOTA_BL_IMAGE_SIZE, 0xFF);
  put32(&r[0], 0x20040000u); put32(&r[4], 0x000FCADDu);   // stack top, reset handler (thumb) in the region
  for (uint32_t i = 8; i < 0x400; i++) r[i] = (uint8_t)(i * 7);
  uint8_t* m = &r[MARK];
  memcpy(m, "MOTABLDR", 8); put16(m + 8, 3); put16(m + 10, codecs); m[12] = features; m[13] = m[14] = m[15] = 0;
  put16(m + 16, sd); put16(m + 18, release); put32(m + 20, blv);
  memset(m + 24, 0, 24); strncpy((char*)m + 24, board, 24);
  return r;
}

// A parsed manifest pointing at `payload` (pad + image); image_hash = sha256(image).
struct Pkg {
  std::vector<uint8_t> payload;
  uint8_t hash[32];
  MotaManifest m;
  explicit Pkg(const std::vector<uint8_t>& img) {
    payload.assign(MOTA_BL_IMAGE_PAD, 0);
    payload.insert(payload.end(), img.begin(), img.end());
    mh32(hash, img.data(), img.size());
    m.format_ver = MOTA_FORMAT_VER; m.flags = MFLAG_FULL | MFLAG_SIGNED; m.codec_id = CODEC_BOOTLOADER;
    m.image_size = MOTA_BL_IMAGE_SIZE; m.payload_size = (uint32_t)payload.size();
    m.payload = payload.data(); m.image_hash = hash;
  }
};

}  // namespace

TEST(OtaBlImage, MarkerParseReadsBoardSoftDeviceVersion) {
  auto r = region();
  OtaBlCaps c = ota_bl_caps_parse(r.data(), (uint32_t)r.size());
  ASSERT_TRUE(c.present);
  EXPECT_EQ(c.apply_abi, 3); EXPECT_EQ(c.codec_mask, 0x34); EXPECT_EQ(c.features, 0x07);
  EXPECT_EQ(c.sd_version, 0x0611); EXPECT_EQ(c.bl_version, 0x000902u);
  EXPECT_STREQ(c.board, "heltec_t096");
}

TEST(OtaBlImage, OlderMarkerHasNoBoard) {
  auto r = region("heltec_t096", 0x0611, 0x14, 0x03);
  OtaBlCaps c = ota_bl_caps_parse(r.data(), (uint32_t)r.size());
  ASSERT_TRUE(c.present);
  EXPECT_EQ(c.board[0], 0); EXPECT_EQ(c.sd_version, 0);
}

TEST(OtaBlImage, ForeignForkMarkerGetsNoFeatures) {
  // mikecarper's OTAFIX fork: same magic, codec_mask 0x05 / 0x04, byte 12 = storage flags (0x02 = staging
  // ceiling, 0x04 = QSPI, 0x08 = bootloader update). Must not read as HIGH_STAGE / EXT / JOURNAL here.
  for (uint16_t codecs : { (uint16_t)0x05, (uint16_t)0x04 }) {
    auto r = region("heltec_t096", 0x0611, codecs, 0x0A);
    OtaBlCaps c = ota_bl_caps_parse(r.data(), (uint32_t)r.size());
    ASSERT_TRUE(c.present);
    EXPECT_TRUE(c.foreign);
    EXPECT_EQ(c.features, 0);
    EXPECT_EQ(c.board[0], 0);
  }
  auto ours = region();
  EXPECT_FALSE(ota_bl_caps_parse(ours.data(), (uint32_t)ours.size()).foreign);
}

TEST(OtaBlImage, MarkerCutOffAtTheEndIsTreatedAsOld) {
  auto r = region();
  OtaBlCaps c = ota_bl_caps_parse(r.data(), MARK + 20);    // the 16 base bytes fit, the extension does not
  ASSERT_TRUE(c.present);
  EXPECT_FALSE(c.features & MOTA_BL_FEAT_EXT);
  EXPECT_EQ(c.board[0], 0);
}

TEST(OtaBlImage, TargetIdIsShaOfBoardName) {
  // sha256("bl:heltec_t096")[0..4] as LE uint32 (the push page computes the same)
  uint8_t h[4]; mh4(h, (const uint8_t*)"bl:heltec_t096", 14);
  EXPECT_EQ(ota_bl_target_id("heltec_t096"), (uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24);
  EXPECT_NE(ota_bl_target_id("heltec_t096"), ota_bl_target_id("heltec_t114"));
}

TEST(OtaBlImage, ImageHashSkipsThePad) {
  Pkg p(region());
  EXPECT_TRUE(mota_check_image_hash_full(p.m));
  mh32(p.hash, p.payload.data(), p.payload.size());          // a hash over pad + image is wrong
  EXPECT_FALSE(mota_check_image_hash_full(p.m));
  Pkg q(region()); q.m.payload_size -= 1;                     // wrong size
  EXPECT_FALSE(mota_check_image_hash_full(q.m));
}

TEST(OtaBlImage, NewBootloaderForThisBoardIsOk) {
  auto running = region();
  auto next = region("heltec_t096", 0x0611, 0x34, 0x07, 0x000903);
  Pkg p(next);
  OtaBlCaps run = ota_bl_caps_parse(running.data(), (uint32_t)running.size()), img;
  EXPECT_EQ(ota_bl_image_check(p.m, run, running.data(), &img), BLI_OK);
  EXPECT_EQ(img.bl_version, 0x000903u);
}

TEST(OtaBlImage, Refusals) {
  auto running = region();
  OtaBlCaps run = ota_bl_caps_parse(running.data(), (uint32_t)running.size());
  auto next = region("heltec_t096", 0x0611, 0x34, 0x07, 0x000903);

  { Pkg p(running); EXPECT_EQ(ota_bl_image_check(p.m, run, running.data()), BLI_SAME); }
  { Pkg p(next); p.m.codec_id = CODEC_FULL; EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_NOT_BL); }
  { Pkg p(next); p.m.flags = 0;             EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_NOT_BL); }
  { Pkg p(next); p.payload[1] = 1;          EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_BAD_IMAGE); }
  { auto b = next; put32(&b[4], 0x00027001u);   // reset handler in the app
    Pkg p(b); EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_BAD_IMAGE); }
  { auto b = next; put32(&b[0], 0x10000000u);   // stack not in RAM
    Pkg p(b); EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_BAD_IMAGE); }
  { auto b = next; b[MARK] = 'X';               // no marker (stock bootloader)
    Pkg p(b); EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_NO_MARKER); }
  { Pkg p(region("heltec_t096", 0x0611, 0x34, 0x03));   // marker without the board name
    EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_NO_MARKER); }
  { Pkg p(region("heltec_t114"));                         // same USB VID/PID, other board
    EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_OTHER_BOARD); }
  { Pkg p(region("heltec_t096", 0x0730));                 // other SoftDevice
    EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_OTHER_BOARD); }
  { Pkg p(region("heltec_t096", 0x0611, 0x30));           // no in-place deltas
    EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_NOT_OTA); }
  { Pkg p(region("heltec_t096", 0x0611, 0x14, 0x07));     // could not take the next bootloader
    EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_NOT_OTA); }
  { Pkg p(region("heltec_t096", 0x0611, 0x05, 0x0E));     // the other fork's bootloader (QSPI flag = our EXT bit)
    EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_NO_MARKER); }
  { Pkg p(region("heltec_t096", 0x0611, 0x34, 0x06));     // no journal
    EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_NOT_OTA); }
}

TEST(OtaBlImage, OlderBootloaderOnlyWhenForced) {
  auto running = region("heltec_t096", 0x0611, 0x34, 0x07, 0x000903);
  OtaBlCaps run = ota_bl_caps_parse(running.data(), (uint32_t)running.size());
  Pkg older(region("heltec_t096", 0x0611, 0x34, 0x07, 0x000902));
  EXPECT_EQ(ota_bl_image_check(older.m, run, running.data()), BLI_OLDER);
  EXPECT_EQ(ota_bl_image_check(older.m, run, running.data(), nullptr, true), BLI_OK);
  Pkg other(region("heltec_t114", 0x0611, 0x34, 0x07, 0x000902));      // force skips nothing else
  EXPECT_EQ(ota_bl_image_check(other.m, run, running.data(), nullptr, true), BLI_OTHER_BOARD);
  Pkg unknown(region("heltec_t096", 0x0611, 0x34, 0x07, 0));           // no version in the marker: cannot tell
  EXPECT_EQ(ota_bl_image_check(unknown.m, run, running.data()), BLI_OK);
}

TEST(OtaBlImage, ReleaseDecidesWhenTheVersionIsTheSame) {
  auto running = region("heltec_t096", 0x0611, 0x34, 0x07, 0x000902, 0x0324);
  OtaBlCaps run = ota_bl_caps_parse(running.data(), (uint32_t)running.size());
  EXPECT_EQ(run.release, 0x0324);
  char s[OTA_BL_VERSION_STR];
  EXPECT_STREQ(ota_bl_version_str(run, s), "0.9.2-mota3.2.4");
  auto check = [&](uint32_t v, uint16_t rel) {
    Pkg p(region("heltec_t096", 0x0611, 0x34, 0x07, v, rel));
    return ota_bl_image_check(p.m, run, running.data());
  };
  EXPECT_EQ(check(0x000902, 0x0323), BLI_OLDER);
  EXPECT_EQ(check(0x000902, 0x0330), BLI_OK);
  EXPECT_EQ(check(0x000903, 0x0310), BLI_OK);              // the version goes first
  EXPECT_EQ(check(0x000901, 0x0400), BLI_OLDER);
  EXPECT_EQ(check(0x000902, 0), BLI_OK);                   // before mota3.2.4 / no tag: cannot tell
}

TEST(OtaBlImage, RunningBootloaderMustInstallImages) {
  Pkg p(region("heltec_t096", 0x0611, 0x34, 0x07, 0x000903));
  auto old = region("heltec_t096", 0x0611, 0x14, 0x03);   // codec 4 bootloader: no codec 5, no board name
  OtaBlCaps run = ota_bl_caps_parse(old.data(), (uint32_t)old.size());
  EXPECT_EQ(ota_bl_image_check(p.m, run, nullptr), BLI_RUNNING_OLD);
  EXPECT_EQ(ota_bl_image_check(p.m, OtaBlCaps(), nullptr), BLI_RUNNING_OLD);
}

TEST(OtaBlImage, FitCheckDoesNotCompareWithTheApp) {
  Pkg p(region());
  p.m.fw_version = 0x00090200u;                           // far below any app version
  SelfFwInfo self; self.valid = true; self.fw_version = 0x13000500u;
  EXPECT_EQ(ota_fit_verdict(p.m, self, nullptr), FIT_OK);
}
