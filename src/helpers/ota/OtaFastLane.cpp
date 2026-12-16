#include "OtaFastLane.h"
#include <SHA256.h>

namespace mesh {
namespace ota {

uint16_t FastLanePreset::tag() const {
  uint8_t b[10];
  b[0] = (uint8_t)freq_khz; b[1] = (uint8_t)(freq_khz >> 8); b[2] = (uint8_t)(freq_khz >> 16); b[3] = (uint8_t)(freq_khz >> 24);
  b[4] = (uint8_t)bw_hz;    b[5] = (uint8_t)(bw_hz >> 8);    b[6] = (uint8_t)(bw_hz >> 16);    b[7] = (uint8_t)(bw_hz >> 24);
  b[8] = sf; b[9] = cr;
  uint8_t h[2];
  SHA256 sha;
  sha.update(b, sizeof b);
  sha.finalize(h, sizeof h);
  return (uint16_t)(h[0] | ((uint16_t)h[1] << 8));
}

uint16_t encode_fl(uint8_t* buf, uint16_t cap, const FlMsg& m) {
  if (cap < 18 || !is_fl_type(m.type)) return 0;
  buf[0] = m.type; buf[1] = OTA_PROTO_VER;
  memcpy(buf + 2, m.mid, 4); memcpy(buf + 6, m.fetcher, 4); memcpy(buf + 10, m.seeder, 4);
  buf[14] = (uint8_t)m.tag; buf[15] = (uint8_t)(m.tag >> 8);
  buf[16] = (uint8_t)m.arg; buf[17] = (uint8_t)(m.arg >> 8);
  return 18;
}

bool decode_fl(const uint8_t* buf, uint16_t len, FlMsg& m) {
  if (len != 18 || !is_fl_type(buf[0]) || buf[1] != OTA_PROTO_VER) return false;
  m.type = buf[0];
  memcpy(m.mid, buf + 2, 4); memcpy(m.fetcher, buf + 6, 4); memcpy(m.seeder, buf + 10, 4);
  m.tag = (uint16_t)(buf[14] | ((uint16_t)buf[15] << 8));
  m.arg = (uint16_t)(buf[16] | ((uint16_t)buf[17] << 8));
  return true;
}

void OtaFastLane::send(uint8_t type, const uint8_t* fetcher, const uint8_t* seeder, uint16_t arg) {
  if (!_send) return;
  FlMsg f; f.type = type; memcpy(f.mid, _mid, 4); memcpy(f.fetcher, fetcher, 4); memcpy(f.seeder, seeder, 4);
  f.tag = preset.tag(); f.arg = arg;
  uint8_t b[18];
  uint16_t n = encode_fl(b, sizeof b, f);
  if (n) _send(_ctx, b, n);
}

// The role may refuse a switch for a moment (a packet is on the air): retry each pass for FL_RADIO_RETRY_MS,
// then give up. A refusal that lasts (e.g. `tempradio`) ends as "radio switch failed".
bool OtaFastLane::switch_to_lane(uint32_t now) {
  if (!_radio || !preset.valid()) { _no_retry = true; back(now, "radio switch failed"); return false; }
  if (!_radio(_ctx, &preset)) {
    if (!_sw_try) { _sw_try = true; _sw_since = now; }
    if ((uint32_t)(now - _sw_since) >= FL_RADIO_RETRY_MS) { _sw_try = false; _no_retry = true; back(now, "radio switch failed"); }
    return false;
  }
  _sw_try = false;
  _on_lane = true; _lane_since = now; _t0 = now; _last_ms = now;
  return true;
}

// Fetcher leaves the fastlane: tell the seeder (FL_DONE, repeated — one can be lost while the seeder
// transmits, then it only returns after FL_IDLE_MS), switch back once they are on the air.
void OtaFastLane::finish(uint32_t now, const char* why) {
  send(OTA_FL_DONE, _self, _peer);
  _dones = 1; _last_ms = now; _t0 = now; _done_why = why;
  _st = F_DONE;
}

void OtaFastLane::back(uint32_t now, const char* why) {
  (void)now;
  // back to the normal radio; if the role refuses right now (mid-transmit), loop() keeps retrying —
  // never leave the node on the fastlane frequency
  if (_on_lane) { if (_radio && _radio(_ctx, nullptr)) _on_lane = false; else _restore = true; }
  _st = IDLE;
  _offer_pending = false;
  _result = why;
  _retry_at = now + FL_RETRY_AFTER_MS;         // fetcher: a failed attempt may be retried after a pause
}

void OtaFastLane::on_message(const uint8_t* msg, uint16_t len, uint32_t now, OtaManager& m) {
  FlMsg f;
  if (!decode_fl(msg, len, f)) return;
  uint8_t k = (uint8_t)(f.type - OTA_FL_REQ);
  if (k < sizeof(_rx) / sizeof(_rx[0]) && _rx[k] < 255) _rx[k]++;   // for `ota config fastlane` (field debugging)
  const bool to_me_as_fetcher = memcmp(f.fetcher, _self, 4) == 0;
  const bool to_me_as_seeder  = memcmp(f.seeder, _self, 4) == 0;

  switch (f.type) {
    case OTA_FL_REQ: {                          // a neighbour wants to move its transfer
      if (_st == S_OFFERED && memcmp(f.fetcher, _peer, 4) == 0 && memcmp(f.mid, _mid, 4) == 0) {
        _offer_pending = true; _offer_at = now;  // a repeated REQ: our offer was lost, send it again
        return;
      }
      if (_st != IDLE) return;                 // one fetcher at a time
      if (to_me_as_fetcher) return;            // our own (echo)
      if (!m.holdsFully(f.mid)) return;         // we can't serve all of it: stay quiet
      uint16_t code = OFFER_OK;
      if (!supported || !preset.active() || !preset.valid()) code = OFFER_NO_LANE;
      else if (f.tag != preset.tag())                       code = OFFER_DIFFERS;
      else if (_st != IDLE)                                 code = OFFER_BUSY;
      _offer.type = OTA_FL_OFFER; memcpy(_offer.mid, f.mid, 4); memcpy(_offer.fetcher, f.fetcher, 4);
      memcpy(_offer.seeder, _self, 4); _offer.tag = preset.tag(); _offer.arg = code;
      _offer_pending = true;
      _offer_at = now + (uint32_t)(_self[0] % 8) * 100;   // de-sync several seeders
      if (code == OFFER_OK) {
        _st = S_OFFERED; _t0 = now; memcpy(_mid, f.mid, 4); memcpy(_peer, f.fetcher, 4);
      }
      return;
    }
    case OTA_FL_OFFER: {
      if (_st != F_ASKED || !to_me_as_fetcher || memcmp(f.mid, _mid, 4) != 0) return;
      if (f.arg == OFFER_OK && f.tag == preset.tag()) {
        memcpy(_peer, f.seeder, 4);
        send(OTA_FL_GO, _self, _peer);
        _st = F_GO; _t0 = now; _last_ms = now; _gos = 1;
      } else {
        // remember the most telling refusal: differs > busy > no fastlane
        uint16_t c = (f.arg == OFFER_OK) ? (uint16_t)OFFER_DIFFERS : f.arg;
        uint8_t rank_new = c == OFFER_DIFFERS ? 3 : c == OFFER_BUSY ? 2 : 1;
        uint8_t rank_old = _worst == OFFER_DIFFERS ? 3 : _worst == OFFER_BUSY ? 2 : _worst == OFFER_NO_LANE ? 1 : 0;
        if (rank_new > rank_old) _worst = c;
      }
      return;
    }
    case OTA_FL_GO: {
      if ((_st != S_OFFERED && _st != S_GO) || memcmp(f.fetcher, _peer, 4) != 0 || memcmp(f.mid, _mid, 4) != 0) return;
      if (!to_me_as_seeder) { if (_st == S_OFFERED) _st = IDLE; return; }   // it picked another seeder
      send(OTA_FL_ACK, _peer, _self);          // (again, if our first ACK was lost)
      if (_st == S_OFFERED) { _st = S_GO; _t0 = now; _acks = 1; _last_ms = now; }
      return;
    }
    case OTA_FL_ACK: {
      if (_st != F_GO || !to_me_as_fetcher || memcmp(f.seeder, _peer, 4) != 0 || memcmp(f.mid, _mid, 4) != 0) return;
      _st = F_SWITCH; _t0 = now;
      return;
    }
    case OTA_FL_PING: {
      if ((_st != S_WAIT_PING && _st != S_ACTIVE) || !to_me_as_seeder || memcmp(f.fetcher, _peer, 4) != 0) return;
      send(OTA_FL_PONG, _peer, _self);
      if (_st == S_WAIT_PING) { _st = S_ACTIVE; _result = "active (seeder)"; }
      _last_ms = now;
      return;
    }
    case OTA_FL_PONG: {
      if (_st != F_PING || !to_me_as_fetcher || memcmp(f.seeder, _peer, 4) != 0) return;
      _st = F_ACTIVE; _last_ms = now; _have_at_check = m.blocksHave();
      _result = "active";
      return;
    }
    case OTA_FL_DONE: {
      if (_st == S_ACTIVE && to_me_as_seeder && memcmp(f.fetcher, _peer, 4) == 0) back(now, "done (seeder)");
      return;
    }
    default: return;
  }
}

void OtaFastLane::loop(uint32_t now, OtaManager& m, bool tx_idle) {
  if (_restore) {                               // a switch back that was refused: retry until it works
    if (_radio && _radio(_ctx, nullptr)) { _restore = false; _on_lane = false; }
    return;
  }
  if (_offer_pending && (int32_t)(now - _offer_at) >= 0) {
    _offer_pending = false;
    if (_send) { uint8_t b[18]; uint16_t n = encode_fl(b, sizeof b, _offer); if (n) _send(_ctx, b, n); }
  }
  if (_on_lane && _st != F_DONE && (uint32_t)(now - _lane_since) >= FL_MAX_MS) {   // bounds every state
    if (_st == F_ACTIVE || _st == F_PING) finish(now, "time limit");
    else back(now, "time limit");
    return;
  }

  switch (_st) {
    case IDLE: {
      if (!supported || !preset.active() || !preset.valid()) return;
      if (m.fetchState() != OtaManager::FETCHING || !m.operator_fetch()) return;
      const uint8_t* fid = m.fetchManifestId();
      if (_tried_set && memcmp(_tried, fid, 4) == 0) {                // this transfer was tried before:
        if (_no_retry || _attempts >= FL_ATTEMPTS) return;             // ... for good, or often enough
        if ((int32_t)(now - _retry_at) < 0) return;                    // ... retry after a pause on main
      } else {
        memcpy(_tried, fid, 4); _tried_set = true; _attempts = 0; _no_retry = false;
      }
      if (m.blocksTotal() < m.blocksHave() + FL_MIN_BLOCKS) return;  // nearly done: not worth it
      memcpy(_mid, fid, 4); _attempts++;
      static const uint8_t none[4] = {0, 0, 0, 0};
      _worst = 0xFFFF;
      send(OTA_FL_REQ, _self, none, (uint16_t)(m.blocksTotal() - m.blocksHave()));
      _st = F_ASKED; _t0 = now; _last_ms = now; _reqs = 1; _result = "asking neighbours";
      return;
    }
    case F_ASKED: {
      // repeat REQ like GO: the seeder may be transmitting a block (deaf) when the first one arrives
      static const uint8_t none[4] = {0, 0, 0, 0};
      const bool answered = _worst != 0xFFFF;   // a refusal came in: no point asking again
      if (!answered && _reqs < FL_GO_TRIES && (uint32_t)(now - _last_ms) >= FL_GO_EVERY_MS) {
        send(OTA_FL_REQ, _self, none, (uint16_t)(m.blocksTotal() - m.blocksHave())); _reqs++; _last_ms = now;
      }
      if ((answered || _reqs >= FL_GO_TRIES) && (uint32_t)(now - _last_ms) >= FL_OFFER_WAIT_MS) {
        if (_worst == OFFER_DIFFERS || _worst == OFFER_NO_LANE) _no_retry = true;   // asking again won't help
        back(now, _worst == OFFER_DIFFERS ? "neighbour's fastlane settings differ"
                : _worst == OFFER_BUSY    ? "neighbour busy with another fastlane"
                : _worst == OFFER_NO_LANE ? "neighbour has no fastlane"
                                          : "no direct neighbour with this update answered");
      }
      return;
    }
    case F_GO:                                  // repeat GO until the seeder ACKs it
      if ((uint32_t)(now - _last_ms) >= FL_GO_EVERY_MS) {
        if (_gos >= FL_GO_TRIES) { back(now, "neighbour did not confirm the switch"); return; }
        send(OTA_FL_GO, _self, _peer); _gos++; _last_ms = now;
      }
      return;
    case S_GO:                                  // ACK x FL_ACK_TRIES, then switch once they are out
      if (_acks < FL_ACK_TRIES) {
        if ((uint32_t)(now - _last_ms) >= FL_ACK_EVERY_MS) { send(OTA_FL_ACK, _peer, _self); _acks++; _last_ms = now; }
        return;
      }
      if (tx_idle || (uint32_t)(now - _last_ms) >= FL_SWITCH_MAX_MS) {
        if (!switch_to_lane(now)) return;
        _st = S_WAIT_PING;
      }
      return;
    case F_SWITCH:
      if (tx_idle || (uint32_t)(now - _t0) >= FL_SWITCH_MAX_MS) {
        bool fetcher = (_st == F_SWITCH);
        if (!switch_to_lane(now)) return;
        if (fetcher) { _st = F_PING; _pings = 0; send(OTA_FL_PING, _self, _peer); _pings++; _last_ms = now; }
        else         { _st = S_WAIT_PING; }
      }
      return;
    case F_PING:
      if ((uint32_t)(now - _t0) >= FL_RENDEZVOUS_MS) { back(now, "no contact on the fastlane"); return; }
      if ((uint32_t)(now - _last_ms) >= FL_PING_EVERY_MS) { send(OTA_FL_PING, _self, _peer); _pings++; _last_ms = now; }
      return;
    case F_ACTIVE: {
      const uint8_t* fid = m.fetchManifestId();
      if (m.fetchState() != OtaManager::FETCHING || memcmp(fid, _mid, 4) != 0) {
        _no_retry = true;                      // the transfer itself has ended
        finish(now, "done");
        return;
      }
      if (m.blocksHave() != _have_at_check) { _have_at_check = m.blocksHave(); _last_ms = now; }
      if ((uint32_t)(now - _last_ms) >= FL_IDLE_MS) finish(now, "stalled, back on the main channel");
      return;
    }
    case F_DONE:                                // DONE x FL_DONE_TRIES, then back once they are out
      if (_dones < FL_DONE_TRIES) {
        if ((uint32_t)(now - _last_ms) >= FL_DONE_EVERY_MS) { send(OTA_FL_DONE, _self, _peer); _dones++; _last_ms = now; }
      } else if (tx_idle || (uint32_t)(now - _t0) >= FL_DONE_HOLD_MS) {
        back(now, _done_why);
      }
      return;
    case S_OFFERED:
      if ((uint32_t)(now - _t0) >= FL_OFFER_HOLD_MS) { _st = IDLE; _result = "offered, but no GO heard"; }
      return;
    case S_WAIT_PING:
      if ((uint32_t)(now - _t0) >= FL_SEEDER_WAIT_MS) back(now, "no contact on the fastlane");
      return;
    case S_ACTIVE:
      if ((uint32_t)(now - _last_ms) >= FL_IDLE_MS) back(now, "idle, back on the main channel");
      return;
  }
}

} // namespace ota
} // namespace mesh
