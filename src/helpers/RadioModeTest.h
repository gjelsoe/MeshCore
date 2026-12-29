#pragma once

#include <stdint.h>
#include <stddef.h>

// Only used by builds with -D RADIO_MODE_TEST=1 (repeater).
// ---- Radio link margin bench test (`fltest`) ---------------------------------------------------------------
// Measures how much link margin a LoRa setting has on one real link (the mesh settings, the fastlane preset, or
// SF7/125 kHz). One node receives, the other transmits a power staircase: N packets at the node's configured TX
// power, then 3 dB lower, ... down to -9 dBm. The receiver counts what got through per step, with RSSI and SNR.
// Where packets start to go missing gives the margin in dB on that link; compare settings on the same link.
//
//   fltest rx <mode> [MHz]     listen (up to RMT_RX_WAIT_MS for the first packet)
//   fltest tx <mode> [MHz]     send the staircase, then 3 end markers at full power
//   fltest stop                abort, back to the mesh radio settings
//   fltest | fltest rssi       last result: packets per step | average RSSI per step
//
// Both nodes are set up by hand (USB or remote CLI); nothing is negotiated over the air. The test owns the radio
// while it runs (the mesh is deaf meanwhile) and always returns to the mesh settings: at the end marker, after
// RMT_RX_IDLE_MS without packets, after RMT_MAX_MS in total, or on `fltest stop`. Not for production use.

#define RMT_PKT_LEN        64       // bytes per test packet (about a fastlane DATA block's size class)
#define RMT_PER_STEP       20       // packets per power step
#define RMT_STEP_DB        3        // dB between steps
#define RMT_MIN_DBM        (-9)     // SX126x lowest output power
#define RMT_MAX_STEPS      16
#define RMT_START_DELAY_MS 2000     // after the command: the CLI reply (maybe over LoRa) goes out first
#define RMT_TX_LEAD_MS     1000     // tx: after switching, before the first packet
#define RMT_GAP_MS         80       // tx: between packets
#define RMT_STEP_GAP_MS    300      // tx: between power steps
#define RMT_END_COUNT      3
#define RMT_END_GAP_MS     200
#define RMT_RX_WAIT_MS     300000UL // rx: wait this long for the first packet
#define RMT_RX_IDLE_MS     20000UL  // rx: after the first packet, give up this long after the last one
#define RMT_MAX_MS         420000UL // hard cap on any test, either role
#define RMT_SWITCH_WAIT_MS 5000     // a packet still on the air delays the switch at most this long

struct RmtMode {
  char     name[8];
  float    bw;     // kHz
  uint8_t  sf, cr;
};

// Fixed mode: "lora7" (SF7/125/4:5). "mesh" (the node's own LoRa settings) and "lane" (the fastlane preset) are
// filled in by the caller. Returns false for an unknown name.
bool rmt_fixed_mode(const char* name, RmtMode& out);

// Radio access, implemented by the role (repeater). All calls come from RadioModeTest::loop().
class RmtPort {
public:
  virtual ~RmtPort() { }
  virtual bool canSwitch() = 0;                                   // nothing on the air right now
  virtual bool enter(const RmtMode& m, float freq_mhz) = 0;       // retune; false = can't (radio busy)
  virtual void leave() = 0;                                       // back to the mesh settings (must not fail)
  virtual void setPower(int8_t dbm) = 0;
  virtual bool startSend(const uint8_t* buf, int len) = 0;
  virtual bool sendDone() = 0;                                    // polled; true once the packet is out
  virtual int  recv(uint8_t* buf, int cap, float* rssi, float* snr) = 0;  // keeps the receiver armed
  virtual void print(const char* line) = 0;                       // a result line for the console
};

class RadioModeTest {
public:
  enum Role : uint8_t { NONE, TX, RX };
  enum Phase : uint8_t { IDLE, PENDING, LEAD, SENDING, WAIT_SENT, GAP, ENDING, LISTEN };

  // Starts after RMT_START_DELAY_MS. top_dbm = the node's TX power (first step). err gets a reason on false.
  bool start(RmtPort* port, Role role, const RmtMode& m, float freq_mhz, int8_t top_dbm, uint16_t run_id,
             uint32_t now, const char** err);
  void stop(uint32_t now, const char* why);
  void loop(uint32_t now);

  bool active() const { return _phase != IDLE; }
  bool holdsRadio() const { return _phase != IDLE && _phase != PENDING; }   // the mesh must not touch the radio
  Role role() const { return _role; }
  uint8_t steps() const { return _nsteps; }
  uint16_t total_rx() const;
  uint32_t est_ms() const;   // tx: rough duration of the whole staircase (shown in the command reply)

  // Last (or current) result, compact for a CLI reply: "lane 869.475 rx: +17:20 +14:20 +11:19 ..." (or RSSI).
  void summary(char* out, size_t n, bool rssi) const;

  // packet format, exposed for tests
  static int  encode(uint8_t* buf, uint8_t mode_id, uint8_t kind, uint8_t step, uint8_t nsteps, int8_t dbm,
                     uint8_t seq, uint16_t run_id);
  static bool decode(const uint8_t* buf, int len, uint8_t& mode_id, uint8_t& kind, uint8_t& step,
                     uint8_t& nsteps, int8_t& dbm, uint16_t& run_id);
  static uint8_t mode_id(const char* name);

private:
  RmtPort* _port = nullptr;
  Role     _role = NONE;
  Phase    _phase = IDLE;
  RmtMode  _mode = {};
  float    _freq = 0;
  int8_t   _top = 0;
  uint8_t  _nsteps = 0;
  uint16_t _run = 0;
  uint32_t _t0 = 0;          // test start (after the switch)
  uint32_t _at = 0;          // next action / phase entry
  uint32_t _last_rx = 0;
  uint8_t  _step = 0, _seq = 0, _ends = 0;
  bool     _heard = false;
  int8_t   _last_printed = -1;
  uint8_t  _cnt[RMT_MAX_STEPS] = {0};
  int8_t   _dbm[RMT_MAX_STEPS] = {0};
  float    _rssi[RMT_MAX_STEPS] = {0};
  float    _snr[RMT_MAX_STEPS] = {0};
  const char* _result = "";

  int8_t step_dbm(uint8_t s) const { return (int8_t)(_top - RMT_STEP_DB * s); }
  void   send_next(uint32_t now);
  void   print_step(uint8_t s);
  void   finish(uint32_t now, const char* why);
};
