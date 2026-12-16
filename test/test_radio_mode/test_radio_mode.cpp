#include <gtest/gtest.h>
#include <string>
#include <vector>
#include <deque>

#include "helpers/RadioModeTest.h"

// Two fake radios joined by a "link": a packet sent at power p reaches the receiver if p >= threshold.
struct Link;

struct FakePort : RmtPort {
  Link* link = nullptr;
  bool is_rx = false;
  bool busy = false;          // canSwitch() == false
  bool refuse_enter = false;
  bool in_test = false;
  int enters = 0, leaves = 0;
  int8_t power = 0;
  std::vector<int8_t> sent_powers;
  std::vector<std::string> lines;
  std::deque<std::vector<uint8_t>> inbox;
  bool sending = false;
  RmtMode mode = {};

  bool canSwitch() override { return !busy; }
  bool enter(const RmtMode& m, float) override { if (refuse_enter) return false; enters++; in_test = true; mode = m; return true; }
  void leave() override { leaves++; in_test = false; }
  void setPower(int8_t dbm) override { power = dbm; }
  bool startSend(const uint8_t* buf, int len) override;
  bool sendDone() override { if (!sending) return false; sending = false; return true; }
  int recv(uint8_t* buf, int cap, float* rssi, float* snr) override {
    if (inbox.empty()) return 0;
    auto p = inbox.front(); inbox.pop_front();
    int n = (int)p.size() < cap ? (int)p.size() : cap;
    memcpy(buf, p.data(), n); *rssi = -80.0f; *snr = 5.0f;
    return n;
  }
  void print(const char* line) override { lines.push_back(line); }
};

struct Link { FakePort* rx = nullptr; int8_t threshold = -128; };

bool FakePort::startSend(const uint8_t* buf, int len) {
  sending = true;
  sent_powers.push_back(power);
  if (link && link->rx && link->rx->in_test && power >= link->threshold)
    link->rx->inbox.push_back(std::vector<uint8_t>(buf, buf + len));
  return true;
}

// "lora7" is fixed; "mesh"/"lane" get their settings from the role (here: SF5/125, as a fastlane preset).
static RmtMode mode(const char* n) {
  RmtMode m;
  if (rmt_fixed_mode(n, m)) return m;
  memset(&m, 0, sizeof(m)); strncpy(m.name, n, sizeof(m.name) - 1); m.bw = 125.0f; m.sf = 5; m.cr = 5;
  return m;
}

static void run(RadioModeTest& a, RadioModeTest& b, uint32_t& now, uint32_t until_ms, uint32_t step = 10) {
  for (uint32_t t = 0; t < until_ms && (a.active() || b.active()); t += step) { now += step; a.loop(now); b.loop(now); }
}

TEST(RadioModeTest, ModesAndPacket) {
  RmtMode m;
  EXPECT_TRUE(rmt_fixed_mode("lora7", m)); EXPECT_EQ(m.sf, 7); EXPECT_FLOAT_EQ(m.bw, 125.0f);
  EXPECT_FALSE(rmt_fixed_mode("fsk9", m));   // GFSK removed
  EXPECT_FALSE(rmt_fixed_mode("mesh", m));   // filled in by the role
  EXPECT_NE(RadioModeTest::mode_id("mesh"), 0);
  EXPECT_EQ(RadioModeTest::mode_id("fsk9"), 0);
  EXPECT_NE(RadioModeTest::mode_id("lane"), RadioModeTest::mode_id("lora7"));

  uint8_t b[RMT_PKT_LEN];
  EXPECT_EQ(RadioModeTest::encode(b, 4, 0, 3, 9, -2, 7, 0xBEEF), RMT_PKT_LEN);
  uint8_t md, k, s, ns; int8_t d; uint16_t r;
  ASSERT_TRUE(RadioModeTest::decode(b, RMT_PKT_LEN, md, k, s, ns, d, r));
  EXPECT_EQ(md, 4); EXPECT_EQ(s, 3); EXPECT_EQ(ns, 9); EXPECT_EQ(d, -2); EXPECT_EQ(r, 0xBEEF);
  b[1] = 'X';
  EXPECT_FALSE(RadioModeTest::decode(b, RMT_PKT_LEN, md, k, s, ns, d, r));
}

TEST(RadioModeTest, StaircaseCountsAndBothReturn) {
  FakePort tx, rx; Link link; link.rx = &rx; link.threshold = 4; tx.link = &link;
  RadioModeTest T, R; uint32_t now = 1000; const char* err = nullptr;
  ASSERT_TRUE(R.start(&rx, RadioModeTest::RX, mode("lane"), 869.475f, 22, 1, now, &err));
  ASSERT_TRUE(T.start(&tx, RadioModeTest::TX, mode("lane"), 869.475f, 17, 42, now, &err));
  EXPECT_FALSE(T.holdsRadio());           // still pending: the CLI reply goes out first
  run(T, R, now, 600000);
  EXPECT_FALSE(T.active()); EXPECT_FALSE(R.active());
  EXPECT_EQ(tx.enters, 1); EXPECT_EQ(tx.leaves, 1);
  EXPECT_EQ(rx.enters, 1); EXPECT_EQ(rx.leaves, 1);

  // 17, 14, ..., -7: 9 steps x 20, then 3 end markers at full power
  EXPECT_EQ(T.steps(), 9);
  ASSERT_EQ(tx.sent_powers.size(), 9u * RMT_PER_STEP + RMT_END_COUNT);
  EXPECT_EQ(tx.sent_powers.front(), 17);
  EXPECT_EQ(tx.sent_powers[9 * RMT_PER_STEP - 1], -7);
  EXPECT_EQ(tx.sent_powers.back(), 17);

  char s[200];
  R.summary(s, sizeof(s), false);
  EXPECT_STREQ(s, "lane 869.475 rx: +17:20 +14:20 +11:20 +8:20 +5:20 +2:0 -1:0 -4:0 -7:0");
  R.summary(s, sizeof(s), true);
  EXPECT_STREQ(s, "lane 869.475 rx rssi: +17:-80 +14:-80 +11:-80 +8:-80 +5:-80 +2:- -1:- -4:- -7:-");
  // a line per step, then the end
  int step_lines = 0;
  for (auto& l : rx.lines) if (l.find(" dBm: ") != std::string::npos) step_lines++;
  EXPECT_EQ(step_lines, 9);
  EXPECT_NE(rx.lines[9].find("done"), std::string::npos);
}

TEST(RadioModeTest, ReceiverOnlyCountsItsOwnMode) {
  FakePort tx, rx; Link link; link.rx = &rx; tx.link = &link;
  RadioModeTest T, R; uint32_t now = 0;
  ASSERT_TRUE(R.start(&rx, RadioModeTest::RX, mode("lora7"), 869.475f, 22, 1, now, nullptr));
  ASSERT_TRUE(T.start(&tx, RadioModeTest::TX, mode("lane"), 869.475f, 10, 2, now, nullptr));
  run(T, R, now, 60000);
  EXPECT_FALSE(T.active());
  EXPECT_TRUE(R.active());                 // nothing of its mode heard yet
  EXPECT_EQ(R.total_rx(), 0);
  R.stop(now, "stopped");
  EXPECT_EQ(rx.leaves, 1);
}

TEST(RadioModeTest, ReceiverGivesUpAndReturns) {
  FakePort rx;
  RadioModeTest R; uint32_t now = 0;
  ASSERT_TRUE(R.start(&rx, RadioModeTest::RX, mode("lane"), 869.475f, 22, 1, now, nullptr));
  RadioModeTest none;
  run(R, none, now, RMT_RX_WAIT_MS + RMT_START_DELAY_MS + 1000, 100);
  EXPECT_FALSE(R.active());
  EXPECT_EQ(rx.leaves, 1);
  bool said = false; for (auto& l : rx.lines) if (l.find("nothing heard") != std::string::npos) said = true;
  EXPECT_TRUE(said);
}

TEST(RadioModeTest, LostSignalEndsTheReceiver) {
  FakePort tx, rx; Link link; link.rx = &rx; tx.link = &link;
  RadioModeTest T, R; uint32_t now = 0;
  ASSERT_TRUE(R.start(&rx, RadioModeTest::RX, mode("lane"), 869.475f, 22, 1, now, nullptr));
  ASSERT_TRUE(T.start(&tx, RadioModeTest::TX, mode("lane"), 869.475f, 10, 2, now, nullptr));
  run(T, R, now, 5000);                    // some packets through
  EXPECT_GT(R.total_rx(), 0);
  T.stop(now, "stopped");                  // transmitter gone: no end marker
  run(T, R, now, RMT_RX_IDLE_MS + 1000);
  EXPECT_FALSE(R.active());
  EXPECT_EQ(rx.leaves, 1); EXPECT_EQ(tx.leaves, 1);
  bool said = false; for (auto& l : rx.lines) if (l.find("signal lost") != std::string::npos) said = true;
  EXPECT_TRUE(said);
}

TEST(RadioModeTest, BusyRadioOrRefusedSwitchNeverHoldsTheRadio) {
  FakePort p; p.busy = true;
  RadioModeTest T; RadioModeTest none; uint32_t now = 0;
  ASSERT_TRUE(T.start(&p, RadioModeTest::TX, mode("lane"), 869.475f, 10, 1, now, nullptr));
  run(T, none, now, RMT_START_DELAY_MS + RMT_SWITCH_WAIT_MS + 100);
  EXPECT_FALSE(T.active()); EXPECT_EQ(p.enters, 0); EXPECT_EQ(p.leaves, 0);

  FakePort q; q.refuse_enter = true;
  ASSERT_TRUE(T.start(&q, RadioModeTest::TX, mode("lane"), 869.475f, 10, 1, now, nullptr));
  run(T, none, now, RMT_START_DELAY_MS + 100);
  EXPECT_FALSE(T.active()); EXPECT_EQ(q.leaves, 0);
  EXPECT_NE(q.lines.back().find("switch failed"), std::string::npos);
}

TEST(RadioModeTest, StartChecks) {
  FakePort p; RadioModeTest T; const char* err = nullptr; uint32_t now = 0;
  EXPECT_FALSE(T.start(&p, RadioModeTest::TX, mode("lane"), 2400.0f, 10, 1, now, &err));
  EXPECT_FALSE(T.start(&p, RadioModeTest::TX, mode("lane"), 869.475f, -12, 1, now, &err));
  RmtMode bad = {}; strcpy(bad.name, "nope");
  EXPECT_FALSE(T.start(&p, RadioModeTest::TX, bad, 869.475f, 10, 1, now, &err));
  ASSERT_TRUE(T.start(&p, RadioModeTest::TX, mode("lane"), 869.475f, 30, 1, now, &err));
  EXPECT_EQ(T.steps(), (22 - RMT_MIN_DBM) / RMT_STEP_DB + 1);   // clamped to 22 dBm
  EXPECT_FALSE(T.start(&p, RadioModeTest::RX, mode("lane"), 869.475f, 10, 1, now, &err));
  EXPECT_STREQ(err, "a test is already running (fltest stop)");
}

TEST(RadioModeTest, TimeLimitReturnsTheRadio) {
  FakePort tx;   // sendDone never becomes true if we keep "sending" stuck
  struct Stuck : FakePort { bool sendDone() override { return false; } } st;
  RadioModeTest T, none; uint32_t now = 0;
  ASSERT_TRUE(T.start(&st, RadioModeTest::TX, mode("lane"), 869.475f, 10, 1, now, nullptr));
  run(T, none, now, RMT_MAX_MS + RMT_START_DELAY_MS + 1000, 100);
  EXPECT_FALSE(T.active());
  EXPECT_EQ(st.leaves, 1);
}
