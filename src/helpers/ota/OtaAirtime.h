#pragma once

#include <stdint.h>

namespace mesh {
namespace ota {

// `ota config airtime <pct>|off`: OTA may use at most <pct> % of this node's own TX duty budget (the
// Dispatcher's budget: duty = 1 / (1 + airtime_factor) over its window, normally 1 hour). Counts every OTA
// packet this node transmits — its own beacons/requests/answers and relays of other nodes' OTA — so a busy
// OTA transfer can never use up the airtime normal mesh traffic needs. Same token-bucket shape as the
// Dispatcher: refills continuously, starts full. 0 = off (OTA only limited by the node's duty budget).
// Not locked down on purpose: an operator who moves to another frequency to update sets it off.
struct OtaAirtime {
  uint8_t  pct = 10;           // share of the node's duty budget in percent; 0 = no OTA-specific limit
  float    duty = 0.5f;        // the node's duty cycle, 1 / (1 + airtime_factor) — kept current by Mesh
  uint32_t window_ms = 3600000;// the Dispatcher's duty-cycle window
  // Set while an `ota ...` CLI command runs: packets it sends itself (a nudge, an announce, the first
  // request of `ota get`) always go out, so an operator is never told "OK" for a packet that was dropped.
  // They are still charged.
  bool     operator_tx = false;

  bool limited() const { return pct > 0; }

  void set_budget(float d, uint32_t window) {
    if (d > 1.0f) d = 1.0f;
    if (d < 0.0f) d = 0.0f;
    duty = d; window_ms = window;
  }

  // Capacity of the bucket: ms of OTA airtime per window.
  uint32_t cap_ms() const {
    if (!limited()) return 0;
    return (uint32_t)((float)window_ms * duty * (float)pct / 100.0f);
  }

  // Refill to 'now', then: can a packet of 'cost_ms' airtime go out? Does not spend.
  bool allow(uint32_t now, uint32_t cost_ms) {
    if (!limited()) return true;
    refill(now);
    return _avail_ms >= (float)cost_ms;
  }

  // Charge a packet that is going out (relays and own packets alike).
  void spend(uint32_t cost_ms) {
    _used_ms += cost_ms;                 // counted also when off (shown by `ota status`)
    if (!limited()) return;
    _avail_ms -= (float)cost_ms;
    if (_avail_ms < 0.0f) _avail_ms = 0.0f;
  }

  // One OTA transmission: true = send it (charged), false = over budget, don't send.
  bool take(uint32_t now, uint32_t cost_ms) {
    if (!operator_tx && !allow(now, cost_ms)) return false;
    if (limited()) refill(now);
    spend(cost_ms);
    return true;
  }

  // For `ota status`: airtime left now (ms) and total OTA airtime charged since boot (ms).
  uint32_t avail_ms(uint32_t now) {
    refill(now);
    return (uint32_t)_avail_ms;
  }
  uint32_t used_ms() const { return _used_ms; }

  // A changed setting starts from a full bucket (the new share applies at once).
  void reset() { _init = false; }

private:
  float    _avail_ms = 0.0f;
  uint32_t _last_ms  = 0;
  uint32_t _used_ms  = 0;
  bool     _init     = false;

  void refill(uint32_t now) {
    float cap = (float)cap_ms();
    if (!_init) { _avail_ms = cap; _last_ms = now; _init = true; return; }
    uint32_t el = now - _last_ms;   // wraps safely
    _last_ms = now;
    if (window_ms == 0) { _avail_ms = cap; return; }
    _avail_ms += (float)el * cap / (float)window_ms;
    if (_avail_ms > cap) _avail_ms = cap;
  }
};

} // namespace ota
} // namespace mesh
