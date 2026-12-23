#pragma once

#include <stdint.h>

#ifndef OTA_AIRTIME_BURST_MS
#define OTA_AIRTIME_BURST_MS 60000
#endif

namespace mesh {
namespace ota {

// `ota config airtime <pct>|off`: OTA may use at most <pct> % of this node's own TX duty budget (the
// Dispatcher's budget: duty = 1 / (1 + airtime_factor) over its window, normally 1 hour). Counts every OTA
// packet this node transmits — its own beacons/requests/answers and relays of other nodes' OTA — so a busy
// OTA transfer can never use up the airtime normal mesh traffic needs. Same token-bucket shape as the
// Dispatcher: refills continuously, starts full. 0 = off (OTA only limited by the node's duty budget).
// The bucket holds at most `burst_ms`, so a node that has been quiet does not spend an hour's share in one go
// (180 s back to back at the defaults); the share per hour is unchanged.
// Not locked down on purpose: an operator who moves to another frequency to update sets it off.
struct OtaAirtime {
  uint8_t  pct = 10;           // share of the node's duty budget in percent; 0 = no OTA-specific limit
  float    duty = 0.5f;        // the node's duty cycle, 1 / (1 + airtime_factor) — kept current by Mesh
  uint32_t window_ms = 3600000;// the Dispatcher's duty-cycle window
  uint32_t burst_ms = OTA_AIRTIME_BURST_MS;   // most airtime that can be saved up; 0 = the whole share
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

  // The share: ms of OTA airtime per window (the refill rate).
  uint32_t cap_ms() const {
    if (!limited()) return 0;
    return (uint32_t)((float)window_ms * duty * (float)pct / 100.0f);
  }

  // Size of the bucket: the share, but at most burst_ms.
  uint32_t bucket_ms() const {
    uint32_t c = cap_ms();
    return burst_ms && c > burst_ms ? burst_ms : c;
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

  // A charged packet was taken back out of the TX queue unsent.
  void refund(uint32_t cost_ms) {
    _used_ms -= cost_ms < _used_ms ? cost_ms : _used_ms;
    if (!limited()) return;
    _avail_ms += (float)cost_ms;
    if (_avail_ms > (float)bucket_ms()) _avail_ms = (float)bucket_ms();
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
    const float share = (float)cap_ms(), cap = (float)bucket_ms();
    if (!_init) { _avail_ms = cap; _last_ms = now; _init = true; return; }
    uint32_t el = now - _last_ms;   // wraps safely
    _last_ms = now;
    if (window_ms == 0) { _avail_ms = cap; return; }
    _avail_ms += (float)el * share / (float)window_ms;
    if (_avail_ms > cap) _avail_ms = cap;
  }
};

} // namespace ota
} // namespace mesh
