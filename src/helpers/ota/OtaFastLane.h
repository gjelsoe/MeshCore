#pragma once

#include <stdint.h>
#include <string.h>
#include "OtaManager.h"

namespace mesh {
namespace ota {

// ---- Fastlane (`ota config fastlane <MHz> <kHz> <sf> <cr> | off`) ------------------------------------------
// An operator-started transfer between two DIRECT neighbours moves to a faster, separate radio channel (e.g.
// EU 869.475 MHz / 125 kHz / SF7, next to the 869.618 / 62.5 kHz mesh channel), then both nodes return.
//
//   fetcher                           seeder (holds the whole mota)
//   FL_REQ(mid, tag)        ------>   main channel, zero hop
//                           <------   FL_OFFER(code: 0 ok | no fastlane | differs | busy)
//   FL_GO(seeder)           ------>   repeated every FL_GO_EVERY_MS (max FL_GO_TRIES) until ...
//                           <------   FL_ACK             ... then both switch (seeder once its ACK is out)
//   FL_PING (every 3 s)     ------>   fastlane
//                           <------   FL_PONG            -> the transfer continues on the fastlane
//   FL_DONE                 ------>   fetch COMPLETE (or ended): both switch back
//
// The settings never go over the air: both nodes need the same preset, compared by a 2-byte tag (shown by
// `ota config fastlane`). Any missing step means "stay on / go back to the main channel": no offer, no PONG
// within FL_RENDEZVOUS_MS, no progress for FL_IDLE_MS, or FL_MAX_MS in total. Only for operator-started fetches
// (`ota update`, a nudge, `ota get` to flash), one fetcher per seeder at a time; never for autofetch.
// The radio switch itself is done by the role (Mesh::otaFastLaneRadio; repeater + room server).

#ifndef FL_MIN_BLOCKS
#define FL_MIN_BLOCKS        4        // don't bother for fewer blocks left
#endif
#define FL_OFFER_WAIT_MS     3000     // fetcher: wait this long for offers after the last FL_REQ
#define FL_OFFER_HOLD_MS     20000    // seeder: an offer expires without FL_GO (> all GO repeats)
#define FL_GO_EVERY_MS       2500     // fetcher: repeat GO until ACKed (a busy seeder is transmitting, not listening)
#define FL_GO_TRIES          6        // 15 s: longer than the seeder's DATA burst for one block at SF8/CR8
#define FL_SWITCH_MAX_MS     2500     // switch at the latest this long after ACK, even with a busy TX queue
#define FL_ACK_TRIES         2        // seeder: ACK sent this many times before it switches (a lost ACK left the
#define FL_ACK_EVERY_MS      600      // ... fetcher on the main channel: seen on hardware), this far apart
#define FL_PING_EVERY_MS     2000
// Fetcher: the first PING goes out this long after its own switch. It switches on the first ACK it hears; the
// seeder still sends the remaining ACKs (FL_ACK_EVERY_MS apart) before it follows, so a PING sent at once was
// always lost (seen on hardware) and the next one only came FL_PING_EVERY_MS later. Extra 200 ms: its retune.
#define FL_FIRST_PING_MS     ((FL_ACK_TRIES - 1) * FL_ACK_EVERY_MS + 200)
#define FL_RENDEZVOUS_MS     15000    // fetcher: no PONG within this -> back
#define FL_SEEDER_WAIT_MS    20000    // seeder: no PING within this -> back
#define FL_IDLE_MS           30000    // no progress (fetcher) / no OTA traffic (seeder) -> back
#define FL_RETRY_CAP_MS      6000     // fetcher on the lane: re-request a lost block at least this often
#define FL_ATTEMPTS          3        // fetcher: fastlane attempts per transfer (a stall/lost contact is retried); one
                                      // that brought FL_MIN_BLOCKS blocks or more gives them all back
#define FL_RETRY_AFTER_MS    20000    // ... after this long back on the main channel
#define FL_DIFFERS_RETRY_MS  300000UL // ... after FL_ATTEMPTS refusals in a row for different settings: ask this often
#define FL_MAX_MS            600000UL // hard cap on the fastlane (10 min), like `tempradio`
#define FL_DONE_TRIES        3        // fetcher: FL_DONE sent this many times ...
#define FL_DONE_EVERY_MS     600      // ... this far apart
#define FL_DONE_HOLD_MS      4000     // fetcher: switch back at the latest this long after the first FL_DONE
#define FL_RADIO_RETRY_MS    3000     // a refused radio switch (packet on the air) is retried this long
#ifndef FL_LOG_LEN
#define FL_LOG_LEN           40       // `ota config fastlane log`: events kept of the last attempt (4 B each)
#endif
#define FL_LOG_LINGER_MS     30000    // after an attempt, keep logging handshake messages this long (late ones)

struct FastLanePreset {
  uint32_t freq_khz = 0;   // 0 = off
  uint32_t bw_hz    = 0;
  uint8_t  sf       = 0;
  uint8_t  cr       = 0;
  bool active() const { return freq_khz != 0; }
  bool valid() const {
    return freq_khz >= 137000 && freq_khz <= 1020000 && bw_hz >= 7800 && bw_hz <= 500000
        && sf >= 5 && sf <= 12 && cr >= 5 && cr <= 8;
  }
  uint16_t tag() const;    // first 2 bytes of SHA-256 over the four values (little endian)
};

// Fastlane message: type ver mid[4] fetcher[4] seeder[4] tag(2) arg(2) = 18 bytes, all types alike.
struct FlMsg { uint8_t type; uint8_t mid[4]; uint8_t fetcher[4]; uint8_t seeder[4]; uint16_t tag; uint16_t arg; };
uint16_t encode_fl(uint8_t* buf, uint16_t cap, const FlMsg& m);
bool     decode_fl(const uint8_t* buf, uint16_t len, FlMsg& m);
inline bool is_fl_type(uint8_t t) { return t >= OTA_FL_REQ && t <= OTA_FL_ACK; }

class OtaFastLane {
public:
  enum Offer : uint16_t { OFFER_OK = 0, OFFER_NO_LANE = 1, OFFER_DIFFERS = 2, OFFER_BUSY = 3 };
  enum State : uint8_t {
    IDLE,
    F_ASKED, F_GO, F_SWITCH, F_PING, F_ACTIVE, F_DONE,  // fetcher
    S_OFFERED, S_GO, S_WAIT_PING, S_ACTIVE,          // seeder
  };
  typedef void (*SendFn)(void* ctx, const uint8_t* msg, uint16_t len);   // zero hop, never relayed
  typedef bool (*RadioFn)(void* ctx, const FastLanePreset* p);          // nullptr = back to the normal radio

  FastLanePreset preset;   // configured (persisted by CommonCLI)
  bool supported = false;  // the role can switch its radio (set by Mesh)

  void begin(SendFn s, RadioFn r, void* ctx, const uint8_t* self_id4) {
    _send = s; _radio = r; _ctx = ctx; if (self_id4) memcpy(_self, self_id4, 4);
  }
  // A zero-hop fastlane message (Mesh filters type + hop count).
  void on_message(const uint8_t* msg, uint16_t len, uint32_t now, OtaManager& m);
  // Any other OTA message received (seeder: the fetcher is still asking).
  void note_ota_rx(uint32_t now) { if (_st == S_ACTIVE) _last_ms = now; }
  // Called from the OTA tick. tx_idle = nothing waiting in this node's TX queue.
  void loop(uint32_t now, OtaManager& m, bool tx_idle);
  // Leave the fastlane now (e.g. operator turned it off).
  void abort(uint32_t now) { if (_st != IDLE) { _no_retry = true; back(now, "stopped"); } }

  // The operator set the fastlane (or turned it off): leave it if it is in use, and give the running transfer new
  // attempts; the ones already spent were with the old settings.
  void set_preset(const FastLanePreset& p, uint32_t now) { abort(now); preset = p; _tried_set = false; _differs = 0; }

  State state() const { return _st; }
  // Fetcher: why the running download is not on the fastlane, or on its way there; nullptr = no download, or
  // nothing in the way (the next loop() asks the neighbours).
  const char* why_not(uint32_t now, const OtaManager& m) const;
  // Fetcher: hold the transfer's own requests during the handshake, so the seeder's TX queue drains and it
  // hears GO (a seeder answering a REQ transmits a whole block back to back and can't receive meanwhile) —
  // and on the lane until the seeder's PONG: block requests there made the seeder send DATA trains that
  // collided with PING/PONG, the PONG never got through and the attempt failed (seen on hardware).
  bool holding_fetch() const { return _st == F_ASKED || _st == F_GO || _st == F_SWITCH || _st == F_PING; }
  bool  on_lane() const { return _on_lane; }
  // Handshake or lane in progress (incl. sending FL_DONE and switching back): an install must wait for it.
  bool  busy() const { return _st != IDLE || _on_lane || _restore; }
  const char* last_result() const { return _result; }

  // Timeline of the last attempt, for field debugging (`ota config fastlane log [page]`). One page into `out`
  // (cap >= 160): "fl log fetcher 42s ago 1/2: REQ>0.0 OFR<3.1 GO>3.2 ACK<3.9 LANE4.1 PNG>4.1 ...". Times are
  // seconds from the start of the attempt; > sent, < heard; LANE* = switched with packets still queued,
  // LANE? = the radio refused the switch (retried), BLK+n = blocks received on the lane. Returns the number
  // of pages (0 = no attempt since boot).
  uint8_t format_log(char* out, uint16_t cap, uint8_t page, uint32_t now) const;
  const uint8_t* peer() const { return _peer; }
  uint8_t rx_count(uint8_t type) const {
    uint8_t k = (uint8_t)(type - OTA_FL_REQ); return k < 7 ? _rx[k] : 0;
  }

private:
  SendFn  _send = nullptr;
  RadioFn _radio = nullptr;
  void*   _ctx = nullptr;
  uint8_t _self[4] = {0, 0, 0, 0};
  State   _st = IDLE;
  bool    _on_lane = false;
  uint8_t _mid[4] = {0, 0, 0, 0};
  uint8_t _peer[4] = {0, 0, 0, 0};     // fetcher: the chosen seeder; seeder: the fetcher
  uint8_t _tried[4] = {0, 0, 0, 0};    // fetcher: mid of the transfer the attempts below belong to
  bool    _tried_set = false;
  uint8_t _attempts = 0;               // fetcher: fastlane attempts for _tried
  uint8_t _differs = 0;                // fetcher: attempts in a row refused for different settings (not in _attempts)
  bool    _no_retry = false;           // last attempt ended for good (done, radio refused, stopped)
  uint32_t _retry_at = 0;              // fetcher: not before this (back on the main channel for a while)
  uint32_t _t0 = 0;                    // state entry
  uint32_t _lane_since = 0;            // switched at
  uint32_t _last_ms = 0;               // last progress / traffic / ping
  uint32_t _have_at_check = 0;
  uint8_t  _pings = 0;
  uint8_t  _gos = 0;                   // fetcher: GO sent this many times
  uint8_t  _reqs = 0;                  // fetcher: REQ sent this many times
  uint8_t  _dones = 0;                 // fetcher: DONE sent this many times
  uint8_t  _acks = 0;                  // seeder: ACK sent this many times
  const char* _done_why = "done";
  uint8_t  _rx[7] = {0};               // handshake messages heard since boot: REQ OFFER GO PING PONG DONE ACK
  bool     _sw_try = false;            // a switch to the lane was refused once; retrying since _sw_since
  uint32_t _sw_since = 0;
  bool     _restore = false;           // the switch back was refused: loop() retries it
  uint16_t _worst = 0xFFFF;            // fetcher: best negative offer seen (for the result text)
  bool     _offer_pending = false;     // seeder: an ok offer queued for its jitter
  uint32_t _offer_at = 0;
  FlMsg    _offer;
  bool     _refuse_pending = false;    // a refusal (no fastlane / differs / busy) queued for its jitter; separate,
  uint32_t _refuse_at = 0;             // so "busy" to a third node never replaces the offer to our own peer
  FlMsg    _refuse;
  void send_queued(uint32_t now, bool& pending, uint32_t at, const FlMsg& f);
  const char* _result = "";

  enum LogEv : uint8_t { LOG_TX, LOG_RX, LOG_LANE, LOG_LANE_BUSY, LOG_LANE_REFUSED, LOG_BACK, LOG_STUCK, LOG_BLOCKS };
  struct LogEntry { uint16_t t_ds; uint8_t ev; uint8_t arg; };   // tenths of a second since _log_t0
  LogEntry _log[FL_LOG_LEN];
  uint8_t  _log_n = 0;
  uint8_t  _log_lost = 0;              // events after the log was full
  bool     _log_seeder = false;
  bool     _log_on = false;            // an attempt has been logged since boot
  uint32_t _log_t0 = 0, _log_last = 0;
  uint16_t _lane_have0 = 0;            // fetcher: blocks held when PONG came
  bool     _logged_blocks = false;
  void log_start(uint32_t now, bool seeder) {
    _log_on = true; _log_n = 0; _log_lost = 0; _log_seeder = seeder; _log_t0 = now; _log_last = now; _logged_blocks = false;
  }
  bool log_open(uint32_t now) const {
    return _log_on && (_st != IDLE || _on_lane || _restore || (uint32_t)(now - _log_last) < FL_LOG_LINGER_MS);
  }
  void log(uint32_t now, uint8_t ev, uint8_t arg) {
    if (_log_n >= FL_LOG_LEN) { if (_log_lost < 255) _log_lost++; return; }
    uint32_t ds = (uint32_t)(now - _log_t0) / 100;
    _log[_log_n].t_ds = (uint16_t)(ds > 0xFFFF ? 0xFFFF : ds); _log[_log_n].ev = ev; _log[_log_n].arg = arg;
    _log_n++; _log_last = now;
  }
  void log_msg(uint32_t now, bool tx, uint8_t type, uint16_t arg) {   // arg: offer code
    log(now, tx ? LOG_TX : LOG_RX, (uint8_t)((type - OTA_FL_REQ) | ((arg & 0x0F) << 4)));
  }
  uint32_t _now = 0;                   // time of the current on_message/loop (send() logs with it)

  void send(uint8_t type, const uint8_t* fetcher, const uint8_t* seeder, uint16_t arg = 0);
  bool switch_to_lane(uint32_t now, bool tx_idle = true);
  void back(uint32_t now, const char* why);
  void finish(uint32_t now, const char* why);   // fetcher: FL_DONE (repeated), then back
};

} // namespace ota
} // namespace mesh
