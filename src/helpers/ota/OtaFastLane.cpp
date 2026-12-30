#include "OtaFastLane.h"
#include <stdio.h>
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
  if (n) { _send(_ctx, b, n); if (log_open(_now)) log_msg(_now, true, type, type == OTA_FL_OFFER ? arg : 0); }
}

uint8_t OtaFastLane::format_log(char* out, uint16_t cap, uint8_t page, uint32_t now) const {
  static const char* const NAMES[7] = { "REQ", "OFR", "GO", "PNG", "PON", "DON", "ACK" };
  if (!_log_on) { snprintf(out, cap, "fl log: no fastlane attempt since boot"); return 0; }
  const uint16_t BODY = 118;              // characters of events per page (the header and tail fit in 160)
  char tok[20];
  uint8_t pages = 1, cur = 1;
  uint16_t used = 0;
  // first pass: count pages; second: write the requested one
  for (int pass = 0; pass < 2; pass++) {
    int n = 0;
    if (pass == 1) {
      if (page < 1) page = 1;
      if (page > pages) page = pages;
      n = snprintf(out, cap, "fl log %s %lus ago %u/%u:", _log_seeder ? "seeder" : "fetcher",
                   (unsigned long)((uint32_t)(now - _log_t0) / 1000), (unsigned)page, (unsigned)pages);
    }
    cur = 1; used = 0;
    for (uint8_t i = 0; i < _log_n; i++) {
      const LogEntry& e = _log[i];
      unsigned s = e.t_ds / 10, d = e.t_ds % 10;
      switch (e.ev) {
        case LOG_TX: case LOG_RX: {
          uint8_t k = e.arg & 0x0F, code = e.arg >> 4;
          if (code) snprintf(tok, sizeof tok, " %s%c%u.%u:%u", k < 7 ? NAMES[k] : "?", e.ev == LOG_TX ? '>' : '<', s, d, code);
          else      snprintf(tok, sizeof tok, " %s%c%u.%u", k < 7 ? NAMES[k] : "?", e.ev == LOG_TX ? '>' : '<', s, d);
          break;
        }
        case LOG_LANE:         snprintf(tok, sizeof tok, " LANE%u.%u", s, d); break;
        case LOG_LANE_BUSY:    snprintf(tok, sizeof tok, " LANE*%u.%u", s, d); break;
        case LOG_LANE_REFUSED: snprintf(tok, sizeof tok, " LANE?%u.%u", s, d); break;
        case LOG_BACK:         snprintf(tok, sizeof tok, " BACK%u.%u", s, d); break;
        case LOG_STUCK:        snprintf(tok, sizeof tok, " BACK?%u.%u", s, d); break;
        case LOG_BLOCKS:       snprintf(tok, sizeof tok, " BLK+%u@%u.%u", (unsigned)e.arg, s, d); break;
        default:               tok[0] = 0; break;
      }
      uint16_t tl = (uint16_t)strlen(tok);
      if (used + tl > BODY) { cur++; used = 0; }
      used += tl;
      if (pass == 1 && cur == page && n >= 0 && n + tl < cap) { memcpy(out + n, tok, tl + 1); n += tl; }
    }
    if (pass == 0) pages = cur;
    else {
      if (page == pages && _log_lost && n >= 0 && n < (int)cap - 12) n += snprintf(out + n, cap - n, " +%u lost", (unsigned)_log_lost);
      if (page == pages && _st == IDLE && _result[0] && n >= 0 && n < (int)cap - 8)
        snprintf(out + n, cap - n, " | %s", _result);
    }
  }
  return pages;
}

// The role may refuse a switch for a moment (a packet is on the air): retry each pass for FL_RADIO_RETRY_MS,
// then give up. A refusal that lasts (e.g. `tempradio`) ends as "radio switch failed".
bool OtaFastLane::switch_to_lane(uint32_t now, bool tx_idle) {
  if (!_radio || !preset.valid()) { _no_retry = true; back(now, "radio switch failed"); return false; }
  if (!_radio(_ctx, &preset)) {
    if (!_sw_try) { _sw_try = true; _sw_since = now; log(now, LOG_LANE_REFUSED, 0); }
    if ((uint32_t)(now - _sw_since) >= FL_RADIO_RETRY_MS) { _sw_try = false; _no_retry = true; back(now, "radio switch failed"); }
    return false;
  }
  _sw_try = false;
  _on_lane = true; _lane_since = now; _t0 = now; _last_ms = now;
  log(now, tx_idle ? LOG_LANE : LOG_LANE_BUSY, 0);
  return true;
}

// Fetcher leaves the fastlane: tell the seeder (FL_DONE, repeated — one can be lost while the seeder
// transmits, then it only returns after FL_IDLE_MS), switch back once they are on the air.
void OtaFastLane::finish(uint32_t now, const char* why) {
  if (_st == F_ACTIVE) {                        // blocks received on the lane
    uint32_t got = _have_at_check >= _lane_have0 ? _have_at_check - _lane_have0 : 0;
    log(now, LOG_BLOCKS, (uint8_t)(got > 255 ? 255 : got));
    // The lane works, it was only cut short: a long transfer over a poor link must not run out of attempts. (Fewer
    // blocks do not count: a stall and the way back cost about a minute, the main channel is no slower then.)
    if (got >= FL_MIN_BLOCKS) _attempts = 0;
  }
  send(OTA_FL_DONE, _self, _peer);
  _dones = 1; _last_ms = now; _t0 = now; _done_why = why;
  _st = F_DONE;
}

void OtaFastLane::back(uint32_t now, const char* why) {
  (void)now;
  // back to the normal radio; if the role refuses right now (mid-transmit), loop() keeps retrying —
  // never leave the node on the fastlane frequency
  if (_on_lane) { if (_radio && _radio(_ctx, nullptr)) _on_lane = false; else _restore = true; }
  if (_log_on) log(now, _restore ? LOG_STUCK : LOG_BACK, 0);
  _st = IDLE;
  _offer_pending = _refuse_pending = false;
  _result = why;
  _retry_at = now + FL_RETRY_AFTER_MS;         // fetcher: a failed attempt may be retried after a pause
}

void OtaFastLane::on_message(const uint8_t* msg, uint16_t len, uint32_t now, OtaManager& m) {
  FlMsg f;
  if (!decode_fl(msg, len, f)) return;
  _now = now;
  if (log_open(now) && f.type != OTA_FL_REQ) log_msg(now, false, f.type, f.type == OTA_FL_OFFER ? f.arg : 0);
  uint8_t k = (uint8_t)(f.type - OTA_FL_REQ);
  if (k < sizeof(_rx) / sizeof(_rx[0]) && _rx[k] < 255) _rx[k]++;   // for `ota config fastlane` (field debugging)
  const bool to_me_as_fetcher = memcmp(f.fetcher, _self, 4) == 0;
  const bool to_me_as_seeder  = memcmp(f.seeder, _self, 4) == 0;

  switch (f.type) {
    case OTA_FL_REQ: {                          // a neighbour wants to move its transfer
      if (_st == S_OFFERED && memcmp(f.fetcher, _peer, 4) == 0 && memcmp(f.mid, _mid, 4) == 0) {
        log_msg(now, false, f.type, 0);
        _offer_pending = true; _offer_at = now;  // a repeated REQ: our offer was lost, send it again
        return;
      }
      if (log_open(now) && !to_me_as_fetcher) log_msg(now, false, f.type, 0);   // during / just after an attempt
      if (to_me_as_fetcher) return;            // our own (echo)
      if (_on_lane || _restore) return;        // not on the main channel: nobody there would hear an answer
      if (_st != IDLE && memcmp(f.fetcher, _peer, 4) == 0) return;   // a late copy from the node we are pairing with
      if (!m.holdsFully(f.mid)) return;         // we can't serve all of it: stay quiet
      uint16_t code = OFFER_OK;
      if (!supported || !preset.active() || !preset.valid()) code = OFFER_NO_LANE;
      else if (f.tag != preset.tag())                       code = OFFER_DIFFERS;
      else if (_st != IDLE)                                 code = OFFER_BUSY;   // one fetcher at a time
      FlMsg& o = code == OFFER_OK ? _offer : _refuse;
      o.type = OTA_FL_OFFER; memcpy(o.mid, f.mid, 4); memcpy(o.fetcher, f.fetcher, 4);
      memcpy(o.seeder, _self, 4); o.tag = preset.tag(); o.arg = code;
      const uint32_t at = now + (uint32_t)(_self[0] % 8) * 100;   // de-sync several seeders
      if (code != OFFER_OK) { _refuse_pending = true; _refuse_at = at; }
      else {
        _offer_pending = true; _offer_at = at;
        _st = S_OFFERED; _t0 = now; memcpy(_mid, f.mid, 4); memcpy(_peer, f.fetcher, 4);
        log_start(now, true); log_msg(now, false, f.type, 0);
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
      _st = F_ACTIVE; _last_ms = now; _have_at_check = m.blocksHave(); _lane_have0 = (uint16_t)m.blocksHave();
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

void OtaFastLane::send_queued(uint32_t now, bool& pending, uint32_t at, const FlMsg& f) {
  if (!pending || (int32_t)(now - at) < 0) return;
  pending = false;
  if (!_send || _on_lane) return;
  uint8_t b[18]; uint16_t n = encode_fl(b, sizeof b, f);
  if (n) { _send(_ctx, b, n); if (log_open(now)) log_msg(now, true, OTA_FL_OFFER, f.arg); }
}

const char* OtaFastLane::why_not(uint32_t now, const OtaManager& m) const {
  if (_st != IDLE || m.fetchState() != OtaManager::FETCHING) return nullptr;
  if (!supported) return "this node type cannot switch its radio";
  if (!preset.active() || !preset.valid()) return "fastlane is off";
  if (!m.operator_started()) return "automatic download";
  if (m.blocksTotal() < m.blocksHave() + FL_MIN_BLOCKS) return "too few blocks left";
  if (!_tried_set || memcmp(_tried, m.fetchManifestId(), 4) != 0) return nullptr;
  if (_no_retry) return "ended for this download";
  if (_attempts >= FL_ATTEMPTS) return "no attempts left";
  if ((int32_t)(now - _retry_at) < 0) return _differs >= FL_ATTEMPTS ? "asks again within 5 min" : "asks again soon";
  return nullptr;
}

void OtaFastLane::loop(uint32_t now, OtaManager& m, bool tx_idle) {
  _now = now;
  if (_restore) {                               // a switch back that was refused: retry until it works
    if (_radio && _radio(_ctx, nullptr)) { _restore = false; _on_lane = false; if (_log_on) log(now, LOG_BACK, 0); }
    return;
  }
  send_queued(now, _offer_pending, _offer_at, _offer);
  send_queued(now, _refuse_pending, _refuse_at, _refuse);
  if (_on_lane && _st != F_DONE && (uint32_t)(now - _lane_since) >= FL_MAX_MS) {   // bounds every state
    if (_st == F_ACTIVE || _st == F_PING) finish(now, "time limit");
    else back(now, "time limit");
    return;
  }

  switch (_st) {
    case IDLE: {
      // that transfer has ended: a new download, also of the same mota, starts with new attempts
      if (m.fetchState() != OtaManager::FETCHING) { _tried_set = false; return; }
      if (why_not(now, m)) return;
      const uint8_t* fid = m.fetchManifestId();
      if (!_tried_set || memcmp(_tried, fid, 4) != 0) {
        memcpy(_tried, fid, 4); _tried_set = true; _attempts = 0; _differs = 0; _no_retry = false;
      }
      memcpy(_mid, fid, 4); _attempts++;
      static const uint8_t none[4] = {0, 0, 0, 0};
      _worst = 0xFFFF;
      log_start(now, false);
      send(OTA_FL_REQ, _self, none, (uint16_t)(m.blocksTotal() - m.blocksHave()));
      _st = F_ASKED; _t0 = now; _last_ms = now; _reqs = 1; _result = "asking neighbours";
      return;
    }
    case F_ASKED: {
      // repeat REQ like GO: the seeder may be transmitting a block (deaf) when the first one arrives. A
      // refusal does not end this: it speaks for one neighbour only, another may still offer.
      static const uint8_t none[4] = {0, 0, 0, 0};
      if (_reqs < FL_GO_TRIES && (uint32_t)(now - _last_ms) >= FL_GO_EVERY_MS) {
        send(OTA_FL_REQ, _self, none, (uint16_t)(m.blocksTotal() - m.blocksHave())); _reqs++; _last_ms = now;
      }
      if (_reqs >= FL_GO_TRIES && (uint32_t)(now - _last_ms) >= FL_OFFER_WAIT_MS) {
        back(now, _worst == OFFER_DIFFERS ? "neighbour's fastlane settings differ"
                : _worst == OFFER_BUSY    ? "neighbour busy with another fastlane"
                : _worst == OFFER_NO_LANE ? "neighbour has no fastlane"
                                          : "no direct neighbour with this update answered");
        // Different settings are a mistake that may be corrected on either node, and this node cannot tell when the
        // other one was: that uses up no attempt, but is asked rarely after a while (asking holds the transfer 15 s).
        if (_worst == OFFER_DIFFERS) {
          if (_attempts) _attempts--;
          if (_differs < 255) _differs++;
          if (_differs >= FL_ATTEMPTS) _retry_at = now + FL_DIFFERS_RETRY_MS;
        } else {
          _differs = 0;
        }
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
        if (!switch_to_lane(now, tx_idle)) return;
        _st = S_WAIT_PING;
      }
      return;
    case F_SWITCH:
      if (tx_idle || (uint32_t)(now - _t0) >= FL_SWITCH_MAX_MS) {
        bool fetcher = (_st == F_SWITCH);
        if (!switch_to_lane(now, tx_idle)) return;
        if (fetcher) { _st = F_PING; _pings = 0; }    // first PING after FL_FIRST_PING_MS
        else         { _st = S_WAIT_PING; }
      }
      return;
    case F_PING:
      if ((uint32_t)(now - _t0) >= FL_RENDEZVOUS_MS) { back(now, "no contact on the fastlane"); return; }
      if ((uint32_t)(now - _last_ms) >= (_pings ? (uint32_t)FL_PING_EVERY_MS : (uint32_t)FL_FIRST_PING_MS)) { send(OTA_FL_PING, _self, _peer); _pings++; _last_ms = now; }
      return;
    case F_ACTIVE: {
      const uint8_t* fid = m.fetchManifestId();
      if (m.fetchState() != OtaManager::FETCHING && memcmp(fid, _mid, 4) == 0) _have_at_check = m.blocksHave();
      if (m.fetchState() != OtaManager::FETCHING || memcmp(fid, _mid, 4) != 0) {
        _no_retry = true;                      // the transfer itself has ended
        finish(now, "done");
        return;
      }
      if (m.blocksHave() != _have_at_check) {
        _have_at_check = m.blocksHave(); _last_ms = now;
        if (!_logged_blocks) { _logged_blocks = true; log(now, LOG_BLOCKS, 1); }   // the first block on the lane
      }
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
