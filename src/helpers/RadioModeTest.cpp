#include "RadioModeTest.h"

#include <string.h>
#include <stdio.h>

// Mode table: the ids go into every packet, so a receiver only counts packets of its own mode. Append only.
static const char* const MODE_NAMES[] = { "mesh", "lane", "lora7" };
#define N_MODES (sizeof(MODE_NAMES) / sizeof(MODE_NAMES[0]))

uint8_t RadioModeTest::mode_id(const char* name) {
  for (uint8_t i = 0; i < N_MODES; i++) if (strcmp(name, MODE_NAMES[i]) == 0) return (uint8_t)(i + 1);
  return 0;
}

bool rmt_fixed_mode(const char* name, RmtMode& m) {
  memset(&m, 0, sizeof(m));
  if (strcmp(name, "lora7") == 0) { m.bw = 125.0f; m.sf = 7; m.cr = 5; }
  else return false;
  strncpy(m.name, name, sizeof(m.name) - 1);
  return true;
}

// ---- packet: 'F' 'L' 'T' ver mode kind step nsteps dbm seq run(2) + filler up to RMT_PKT_LEN -----------------

#define RMT_VER       1
#define RMT_KIND_DATA 0
#define RMT_KIND_END  1

int RadioModeTest::encode(uint8_t* b, uint8_t mode, uint8_t kind, uint8_t step, uint8_t nsteps, int8_t dbm,
                          uint8_t seq, uint16_t run) {
  b[0] = 'F'; b[1] = 'L'; b[2] = 'T'; b[3] = RMT_VER;
  b[4] = mode; b[5] = kind; b[6] = step; b[7] = nsteps; b[8] = (uint8_t)dbm; b[9] = seq;
  b[10] = (uint8_t)run; b[11] = (uint8_t)(run >> 8);
  for (int i = 12; i < RMT_PKT_LEN; i++) b[i] = (uint8_t)(i * 37 + seq * 11 + run);   // not all zeros
  return RMT_PKT_LEN;
}

bool RadioModeTest::decode(const uint8_t* b, int len, uint8_t& mode, uint8_t& kind, uint8_t& step,
                           uint8_t& nsteps, int8_t& dbm, uint16_t& run) {
  if (len < 12 || b[0] != 'F' || b[1] != 'L' || b[2] != 'T' || b[3] != RMT_VER) return false;
  mode = b[4]; kind = b[5]; step = b[6]; nsteps = b[7]; dbm = (int8_t)b[8];
  run = (uint16_t)(b[10] | (b[11] << 8));
  return nsteps > 0 && nsteps <= RMT_MAX_STEPS && step < nsteps;
}

// ---- control -----------------------------------------------------------------------------------------------

bool RadioModeTest::start(RmtPort* port, Role role, const RmtMode& m, float freq, int8_t top, uint16_t run,
                          uint32_t now, const char** err) {
  const char* e = nullptr;
  if (_phase != IDLE)                        e = "a test is already running (fltest stop)";
  else if (!port || role == NONE)            e = "bad arguments";
  else if (mode_id(m.name) == 0)             e = "unknown mode";
  else if (freq < 137.0f || freq > 1020.0f)  e = "frequency out of range";
  else if (top < RMT_MIN_DBM)                e = "TX power below the lowest step";
  if (e) { if (err) *err = e; return false; }

  _port = port; _role = role; _mode = m; _freq = freq; _run = run;
  if (top > 22) top = 22;
  _top = top;
  _nsteps = (uint8_t)((top - RMT_MIN_DBM) / RMT_STEP_DB + 1);
  if (_nsteps > RMT_MAX_STEPS) _nsteps = RMT_MAX_STEPS;
  memset(_cnt, 0, sizeof(_cnt)); memset(_rssi, 0, sizeof(_rssi)); memset(_snr, 0, sizeof(_snr));
  for (uint8_t s = 0; s < RMT_MAX_STEPS; s++) _dbm[s] = step_dbm(s);
  _step = _seq = _ends = 0; _heard = false; _last_printed = -1;
  _result = "running";
  _phase = PENDING; _at = now + RMT_START_DELAY_MS; _t0 = now;
  return true;
}

uint32_t RadioModeTest::est_ms() const {
  // airtime is not known here: the role adds it; this is the fixed part (lead, gaps, end markers)
  return RMT_TX_LEAD_MS + (uint32_t)_nsteps * (RMT_PER_STEP * RMT_GAP_MS + RMT_STEP_GAP_MS)
       + RMT_END_COUNT * RMT_END_GAP_MS;
}

uint16_t RadioModeTest::total_rx() const {
  uint16_t t = 0;
  for (uint8_t s = 0; s < _nsteps; s++) t += _cnt[s];
  return t;
}

void RadioModeTest::stop(uint32_t now, const char* why) {
  if (_phase == IDLE) return;
  finish(now, why ? why : "stopped");
}

void RadioModeTest::finish(uint32_t now, const char* why) {
  (void)now;
  bool held = holdsRadio();
  _phase = IDLE;
  _result = why;
  if (held && _port) _port->leave();
  if (!_port) return;
  char line[96];
  if (_role == RX) {
    for (uint8_t s = 0; s < _nsteps; s++) if ((int8_t)s > _last_printed) print_step(s);
  }
  snprintf(line, sizeof(line), "fltest %s %s: %s", _role == TX ? "tx" : "rx", _mode.name, why);
  _port->print(line);
  if (_role == RX) {
    char sum[160];
    summary(sum, sizeof(sum), false); _port->print(sum);
    summary(sum, sizeof(sum), true);  _port->print(sum);
  }
}

void RadioModeTest::print_step(uint8_t s) {
  if (!_port || s >= _nsteps) return;
  char line[96];
  int n = snprintf(line, sizeof(line), "fltest %s %+d dBm: %u/%u", _mode.name, _dbm[s], _cnt[s], RMT_PER_STEP);
  if (_cnt[s] && n > 0 && n < (int)sizeof(line)) {
    n += snprintf(line + n, sizeof(line) - n, "  rssi %.1f", (double)(_rssi[s] / _cnt[s]));
    if (n > 0 && n < (int)sizeof(line))
      snprintf(line + n, sizeof(line) - n, "  snr %.1f", (double)(_snr[s] / _cnt[s]));
  }
  _port->print(line);
  if ((int8_t)s > _last_printed) _last_printed = (int8_t)s;
}

void RadioModeTest::summary(char* out, size_t n, bool rssi) const {
  if (!n) return;
  if (_role == NONE) { snprintf(out, n, "no test run yet"); return; }
  int k = snprintf(out, n, "%s %.3f %s%s:", _mode.name, (double)_freq, _role == TX ? "tx" : "rx",
                   rssi ? " rssi" : "");
  if (_role == TX) {
    if (k > 0 && (size_t)k < n) snprintf(out + k, n - k, " %s, %u steps from %+d dBm", _result, _nsteps, _top);
    return;
  }
  for (uint8_t s = 0; s < _nsteps && k > 0 && (size_t)k < n; s++) {
    if (rssi) {
      if (_cnt[s]) k += snprintf(out + k, n - k, " %+d:%.0f", _dbm[s], (double)(_rssi[s] / _cnt[s]));
      else         k += snprintf(out + k, n - k, " %+d:-", _dbm[s]);
    } else {
      k += snprintf(out + k, n - k, " %+d:%u", _dbm[s], _cnt[s]);
    }
  }
  if (_phase != IDLE && k > 0 && (size_t)k < n) snprintf(out + k, n - k, " (running)");
}

// ---- loop --------------------------------------------------------------------------------------------------

void RadioModeTest::send_next(uint32_t now) {
  uint8_t buf[RMT_PKT_LEN];
  uint8_t id = mode_id(_mode.name);
  if (_phase == ENDING) encode(buf, id, RMT_KIND_END, 0, _nsteps, _top, _ends, _run);
  else                  encode(buf, id, RMT_KIND_DATA, _step, _nsteps, step_dbm(_step), _seq, _run);
  if (!_port->startSend(buf, RMT_PKT_LEN)) { finish(now, "radio refused to send"); return; }
  _at = now;   // WAIT_SENT entry: a send that never completes is caught by RMT_MAX_MS
}

void RadioModeTest::loop(uint32_t now) {
  if (_phase == IDLE || !_port) return;

  if (_phase == PENDING) {
    if ((int32_t)(now - _at) < 0) return;
    if (!_port->canSwitch()) {
      if ((uint32_t)(now - _at) >= RMT_SWITCH_WAIT_MS) finish(now, "radio busy, not started");
      return;
    }
    if (!_port->enter(_mode, _freq)) {
      _phase = IDLE; _result = "radio switch failed";    // enter() left the radio as it was
      char line[64]; snprintf(line, sizeof(line), "fltest %s: radio switch failed", _mode.name);
      _port->print(line);
      return;
    }
    _t0 = now;
    if (_role == TX) { _port->setPower(step_dbm(0)); _phase = LEAD; _at = now + RMT_TX_LEAD_MS; }
    else             { _phase = LISTEN; _at = now; }
    return;
  }

  if ((uint32_t)(now - _t0) >= RMT_MAX_MS) { finish(now, "time limit"); return; }

  if (_role == RX) {
    uint8_t buf[RMT_PKT_LEN + 8];
    float rssi = 0, snr = 0;
    int len = _port->recv(buf, sizeof(buf), &rssi, &snr);
    uint8_t mode, kind, step, nsteps; int8_t dbm; uint16_t run;
    if (len > 0 && decode(buf, len, mode, kind, step, nsteps, dbm, run) && mode == mode_id(_mode.name)) {
      if (!_heard || run != _run) {   // first packet (or a new tx run): take its staircase
        if (_heard) { memset(_cnt, 0, sizeof(_cnt)); memset(_rssi, 0, sizeof(_rssi)); memset(_snr, 0, sizeof(_snr)); }
        _heard = true; _run = run; _nsteps = nsteps; _last_printed = -1;
        _top = (int8_t)(dbm + RMT_STEP_DB * step);
        for (uint8_t s = 0; s < RMT_MAX_STEPS; s++) _dbm[s] = step_dbm(s);
      }
      _last_rx = now;
      if (kind == RMT_KIND_END) { finish(now, "done"); return; }
      while ((int8_t)step > _last_printed + 1) print_step((uint8_t)(_last_printed + 1));   // steps passed by
      if (_cnt[step] < 255) _cnt[step]++;
      _rssi[step] += rssi; _snr[step] += snr;
    }
    if (_heard && (uint32_t)(now - _last_rx) >= RMT_RX_IDLE_MS) { finish(now, "no end marker (signal lost)"); return; }
    if (!_heard && (uint32_t)(now - _t0) >= RMT_RX_WAIT_MS)    { finish(now, "nothing heard"); return; }
    return;
  }

  // TX
  switch (_phase) {
    case LEAD:
    case GAP:
      if ((int32_t)(now - _at) < 0) return;
      send_next(now);
      if (_phase != IDLE) _phase = WAIT_SENT;
      return;
    case ENDING:
      if ((int32_t)(now - _at) < 0) return;
      send_next(now);
      if (_phase != IDLE) { _ends++; _phase = SENDING; }   // SENDING = an end marker is on the air
      return;
    case SENDING:
      if (!_port->sendDone()) return;
      if (_ends >= RMT_END_COUNT) { finish(now, "done"); return; }
      _phase = ENDING; _at = now + RMT_END_GAP_MS;
      return;
    case WAIT_SENT: {
      if (!_port->sendDone()) return;
      uint32_t gap = RMT_GAP_MS;
      if (++_seq >= RMT_PER_STEP) {
        _seq = 0;
        if (++_step >= _nsteps) {
          _port->setPower(step_dbm(0));   // end markers at full power so the receiver surely hears them
          _phase = ENDING; _at = now + RMT_STEP_GAP_MS;
          return;
        }
        _port->setPower(step_dbm(_step));
        gap = RMT_STEP_GAP_MS;
      }
      _phase = GAP; _at = now + gap;
      return;
    }
    default:
      return;
  }
}
