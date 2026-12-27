#if REPORT_ENGINE
// ReportEngine.cpp
//
// Implements load/save, CLI parser and evaluation of script rules.
// Compiled as its own translation unit (do NOT #include it from MyMesh.cpp).
// Entry points used by MyMesh.cpp:
//
//   _scriptLoad()                         — from begin()
//   scriptHandleCommand(arg, reply)        — from handleCommand()
//   _scriptEvaluate()                     — from loop() on timer
//   _scriptSendMessage(rule, text)        — internal, called by _scriptEvaluate()

#include "ReportEngine.h"

#include "MyMesh.h"

#include <CayenneLPP.h>
#include <ctype.h>

// ═══════════════════════════════════════════════════════════════════════════════
//  LOAD / SAVE
// ═══════════════════════════════════════════════════════════════════════════════

void MyMesh::_scriptLoad() {
  memset(_scriptRules, 0, sizeof(_scriptRules));
  memset(&_bootConfig, 0, sizeof(_bootConfig));
  _scriptRuleCount = 0;

#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  File f = _fs->open(SCRIPT_RULES_FILE_JSON, FILE_O_READ);
#elif defined(RP2040_PLATFORM)
  File f = _fs->open(SCRIPT_RULES_FILE_JSON, "r");
#else
  File f = _fs->open(SCRIPT_RULES_FILE_JSON);
#endif
  if (!f) return;

  ScriptRulesSerializer ser(_scriptRuleCount, _scriptRules, _bootConfig, _batt_fwd_report);
  bool ok = ser.loadSerial(f);
  f.close();
  if (!ok) {
    // Unreadable rule data: never keep a rule count without the rules
    memset(_scriptRules, 0, sizeof(_scriptRules));
    _scriptRuleCount = 0;
  }
  if (_scriptRuleCount > MAX_SCRIPT_RULES) _scriptRuleCount = MAX_SCRIPT_RULES;
  MESH_DEBUG_PRINTLN("ScriptEngine: loaded %d rules", (int)_scriptRuleCount);
}

void MyMesh::_scriptSave() {
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  _fs->remove(SCRIPT_RULES_FILE_JSON);
  File f = _fs->open(SCRIPT_RULES_FILE_JSON, FILE_O_WRITE);
#elif defined(RP2040_PLATFORM)
  File f = _fs->open(SCRIPT_RULES_FILE_JSON, "w");
#else
  if (_fs->exists(SCRIPT_RULES_FILE_JSON)) _fs->remove(SCRIPT_RULES_FILE_JSON);
  File f = _fs->open(SCRIPT_RULES_FILE_JSON, "w");
#endif
  if (!f) {
    MESH_DEBUG_PRINTLN("ScriptEngine: ERROR saving rules");
    return;
  }
  ScriptRulesSerializer ser(_scriptRuleCount, _scriptRules, _bootConfig, _batt_fwd_report);
  ser.saveSerial(f);
  f.close();
}

// ═══════════════════════════════════════════════════════════════════════════════
//  SEND HELPER
// ═══════════════════════════════════════════════════════════════════════════════

// Forward declaration
static void _scriptInitChannel(mesh::GroupChannel &ch, ChanType chan_type, const char *chan_name);

// Send zero-hop, or flood with the given region scope (empty = default_scope).
// If the region no longer exists, default_scope is used, so a stale scope name
// never turns into an unscoped flood.
void MyMesh::_scriptSendPacket(mesh::Packet *pkt, bool zero_hop, const char *scope_name) {
  if (zero_hop) {
    sendZeroHop(pkt);
    return;
  }
  TransportKey scope = default_scope;
  if (scope_name[0] != 0) {
    RegionEntry *region = region_map.findByName(scope_name);
    TransportKey key;
    if (region && region_map.getTransportKeysFor(*region, &key, 1) > 0) scope = key;
  }
  sendFloodScoped(scope, pkt, 0, _prefs.path_hash_mode + 1);
}

// Send the boot message once after startup — called from loop() via _nextBootMsg timer
void MyMesh::_scriptSendBootMessage() {
  if (!_bootConfig.enabled || _bootConfig.chan_name[0] == 0) return;

  uint32_t timestamp = getRTCClock()->getCurrentTimeUnique();
  uint8_t temp[128];
  memcpy(temp, &timestamp, 4);
  temp[4] = 0; // TXT_TYPE_PLAIN
  // Build boot message — replace {reason} with reset reason string if present
  const char *reset_str = board.getResetReasonString(board.getResetReason());
  if (!reset_str) reset_str = "";
  char boot_msg[96];
  {
    const char *src = _bootConfig.message;
    char *dst = boot_msg;
    char *end = boot_msg + sizeof(boot_msg) - 1;
    while (*src && dst < end) {
      if (strncmp(src, "{reason}", 8) == 0) {
        size_t rlen = strlen(reset_str);
        if (dst + rlen < end) {
          memcpy(dst, reset_str, rlen);
          dst += rlen;
        }
        src += 8;
      } else {
        *dst++ = *src++;
      }
    }
    *dst = 0;
  }
  snprintf((char *)&temp[5], sizeof(temp) - 5, "%s: %s", _prefs.node_name, boot_msg);
  int content_len = strlen((char *)&temp[5]);

  mesh::Packet *pkt = nullptr;

  mesh::GroupChannel ch;
  _scriptInitChannel(ch, _bootConfig.chan_type, _bootConfig.chan_name);
  pkt = createGroupDatagram(PAYLOAD_TYPE_GRP_TXT, ch, temp, 5 + content_len);
  if (pkt) {
    _scriptSendPacket(pkt, _bootConfig.zero_hop, _bootConfig.scope_name);
  }
}

// Initialise a GroupChannel from chan_type and chan_name.
//
// CHAN_HASH / CHAN_PRIVATE use the same 16-byte key derivation:
//   secret[] = 16-byte key, zero-padded to PUB_KEY_SIZE
//   hash[]   = first PATH_HASH_SIZE bytes of SHA256(key[0..15])
//
// chan_name holds channel name (hash) or hex key (private).
static void _scriptInitChannel(mesh::GroupChannel &ch, ChanType chan_type, const char *chan_name) {
  memset(&ch, 0, sizeof(ch));

  uint8_t key16[16];
  memset(key16, 0, sizeof(key16));

  if (chan_type == CHAN_HASH) {
    char prefixed[40];
    snprintf(prefixed, sizeof(prefixed), "#%s", chan_name);
    uint8_t digest[32];
    mesh::Utils::sha256(digest, sizeof(digest), (const uint8_t *)prefixed, strlen(prefixed));
    memcpy(key16, digest, 16);
  } else {
    // CHAN_PRIVATE: fromHex() requires strlen(src) == dest_size*2 (16*2 = 32 hex chars)
    mesh::Utils::fromHex(key16, 16, chan_name);
  }

  memcpy(ch.secret, key16, 16);
  uint8_t hash_digest[32];
  mesh::Utils::sha256(hash_digest, sizeof(hash_digest), key16, 16);
  memcpy(ch.hash, hash_digest, sizeof(ch.hash));
}

// Sends a message — supports CHAN_HASH and CHAN_PRIVATE
void MyMesh::_scriptSendMessage(const ScriptRule &rule, const char *text) {
  uint32_t timestamp = getRTCClock()->getCurrentTimeUnique();
  uint8_t temp[128];
  memcpy(temp, &timestamp, 4);
  temp[4] = 0; // TXT_TYPE_PLAIN
  snprintf((char *)&temp[5], sizeof(temp) - 5, "%s: %s", _prefs.node_name, text);
  int content_len = strlen((char *)&temp[5]);

  mesh::Packet *pkt = nullptr;

  mesh::GroupChannel ch;
  _scriptInitChannel(ch, rule.chan_type, rule.chan_name);
  pkt = createGroupDatagram(PAYLOAD_TYPE_GRP_TXT, ch, temp, 5 + content_len);
  if (pkt) {
    _scriptSendPacket(pkt, rule.zero_hop, rule.scope_name);
  }
  MESH_DEBUG_PRINTLN("ScriptEngine: sent '%s'", text);
}

// ═══════════════════════════════════════════════════════════════════════════════
//  ATTACHED SENSORS (CayenneLPP)
// ═══════════════════════════════════════════════════════════════════════════════

// Sizes, multipliers and signs must match the CayenneLPP library that writes the buffer.
// Types without a name (multi-value types) cannot be used in rules, but their size is
// needed to step past them.
struct LppTypeInfo {
  uint8_t type;
  const char *name; // CLI name, nullptr = not usable in rules
  const char *unit;
  uint8_t size;
  uint16_t mult;
  bool is_signed;
  uint8_t decimals;
};

static const LppTypeInfo LPP_TYPES[] = {
  { LPP_DIGITAL_INPUT, "din", "", 1, 1, false, 0 },
  { LPP_DIGITAL_OUTPUT, "dout", "", 1, 1, false, 0 },
  { LPP_ANALOG_INPUT, "ain", "", 2, 100, true, 2 },
  { LPP_ANALOG_OUTPUT, "aout", "", 2, 100, true, 2 },
  { LPP_GENERIC_SENSOR, "gen", "", 4, 1, false, 0 },
  { LPP_LUMINOSITY, "lux", "lux", 2, 1, false, 0 },
  { LPP_PRESENCE, "presence", "", 1, 1, false, 0 },
  { LPP_TEMPERATURE, "temp", "C", 2, 10, true, 1 },
  { LPP_RELATIVE_HUMIDITY, "hum", "%", 1, 2, false, 1 },
  { LPP_BAROMETRIC_PRESSURE, "pres", "hPa", 2, 10, false, 1 },
  { LPP_VOLTAGE, "volt", "V", 2, 100, true, 2 },
  { LPP_CURRENT, "curr", "A", 2, 1000, true, 3 },
  { LPP_FREQUENCY, "freq", "Hz", 4, 1, false, 0 },
  { LPP_PERCENTAGE, "pct", "%", 1, 1, false, 0 },
  { LPP_ALTITUDE, "alt", "m", 2, 1, true, 0 },
  { LPP_CONCENTRATION, "conc", "ppm", 2, 1, false, 0 },
  { LPP_POWER, "power", "W", 2, 1, false, 0 },
  { LPP_DISTANCE, "dist", "m", 4, 1000, false, 3 },
  { LPP_ENERGY, "energy", "kWh", 4, 1000, false, 3 },
  { LPP_DIRECTION, "dir", "deg", 2, 1, false, 0 },
  { LPP_SWITCH, "switch", "", 1, 1, false, 0 },
  { LPP_UNIXTIME, nullptr, "", 4, 1, false, 0 },
  { LPP_ACCELEROMETER, nullptr, "", 6, 1, true, 0 },
  { LPP_GYROMETER, nullptr, "", 6, 1, true, 0 },
  { LPP_COLOUR, nullptr, "", 3, 1, false, 0 },
  { LPP_GPS, nullptr, "", 9, 1, true, 0 },
};

static const LppTypeInfo *_lppInfo(uint8_t type) {
  for (const LppTypeInfo &t : LPP_TYPES)
    if (t.type == type) return &t;
  return nullptr;
}

// Read battery and all attached sensors into lpp (same order as a telemetry request).
static void _lppReadSensors(CayenneLPP &lpp) {
  lpp.reset();
  lpp.addVoltage(TELEM_CHANNEL_SELF, (float)board.getBattMilliVolts() / 1000.0f);
  sensors.querySensors(0xFF, lpp);
  float mcu_temp = board.getMCUTemperature();
  if (!isnan(mcu_temp)) lpp.addTemperature(TELEM_CHANNEL_SELF, mcu_temp);
}

// Step to the next single-value reading. Start with pos = 0. Returns false at the end.
static bool _lppNext(CayenneLPP &lpp, uint8_t &pos, uint8_t &channel, const LppTypeInfo *&info, float &value) {
  const uint8_t *buf = lpp.getBuffer();
  int size = lpp.getSize();
  while (pos + 2 < size) {
    channel = buf[pos];
    info = _lppInfo(buf[pos + 1]);
    if (!info || pos + 2 + info->size > size) return false; // unknown size: cannot continue
    const uint8_t *data = &buf[pos + 2];
    pos += 2 + info->size;
    if (!info->name) continue;

    uint32_t raw = 0;
    for (uint8_t i = 0; i < info->size; i++)
      raw = (raw << 8) | data[i];
    if (info->is_signed) {
      value = (float)(int16_t)raw / info->mult; // all signed single-value types are 2 bytes
    } else {
      value = (float)raw / info->mult;
    }
    return true;
  }
  return false;
}

// Find a reading. channel 0 matches the first reading of the given type.
static bool _lppFind(CayenneLPP &lpp, uint8_t channel, uint8_t type, float &value) {
  uint8_t pos = 0, ch;
  const LppTypeInfo *info;
  while (_lppNext(lpp, pos, ch, info, value)) {
    if (info->type == type && (channel == 0 || channel == ch)) return true;
  }
  return false;
}

// Print a float without %f, which is not available in printf on all targets.
static void _formatFloat(char *buf, size_t size, float value, uint8_t decimals) {
  uint32_t scale = 1;
  for (uint8_t i = 0; i < decimals; i++)
    scale *= 10;
  float mag = fabsf(value);
  uint32_t whole = (uint32_t)mag;
  uint32_t frac = (uint32_t)((mag - whole) * scale + 0.5f);
  if (frac >= scale) {
    whole++;
    frac -= scale;
  }
  const char *sign = (value < 0 && (whole || frac)) ? "-" : "";
  if (decimals == 0) {
    snprintf(buf, size, "%s%lu", sign, (unsigned long)whole);
  } else {
    snprintf(buf, size, "%s%lu.%0*lu", sign, (unsigned long)whole, (int)decimals, (unsigned long)frac);
  }
}

static bool _isLppRule(const ScriptRule &r) {
  return r.trigger == TRIGGER_LPP_BELOW || r.trigger == TRIGGER_LPP_ABOVE ||
         (r.trigger == TRIGGER_PERIODIC && r.report_var == REPORT_LPP);
}

// Which reading a rule depends on
static ScriptReportVar _ruleSource(const ScriptRule &r) {
  switch (r.trigger) {
  case TRIGGER_BAT_BELOW:
  case TRIGGER_BAT_ABOVE:
    return REPORT_BAT;
  case TRIGGER_TEMP_BELOW:
  case TRIGGER_TEMP_ABOVE:
    return REPORT_TEMP;
  case TRIGGER_NOISE_BELOW:
  case TRIGGER_NOISE_ABOVE:
    return REPORT_NOISE;
  case TRIGGER_LPP_BELOW:
  case TRIGGER_LPP_ABOVE:
    return REPORT_LPP;
  case TRIGGER_PERIODIC:
    break;
  }
  return r.report_var;
}

// Parse "lpp.type" or "lppN.type" and advance p past it.
// Returns nullptr on success, otherwise an error text.
static const char *_parseLpp(const char *&p, ScriptRule &r) {
  p += 3; // skip "lpp"
  int channel = 0;
  if (isdigit((unsigned char)*p)) {
    while (isdigit((unsigned char)*p) && channel <= 255)
      channel = channel * 10 + (*p++ - '0');
    if (channel < 1 || channel > 255) return "Err - sensor channel must be 1-255";
  }
  if (*p != '.') return "Err - expected lpp.type or lppN.type, see: report sensors";
  p++;
  size_t len = 0;
  while (isalpha((unsigned char)p[len]))
    len++;
  for (const LppTypeInfo &t : LPP_TYPES) {
    if (t.name && strlen(t.name) == len && strncmp(p, t.name, len) == 0) {
      r.lpp_channel = (uint8_t)channel;
      r.lpp_type = t.type;
      p += len;
      return nullptr;
    }
  }
  return "Err - unknown sensor type, see: report sensors";
}

// ═══════════════════════════════════════════════════════════════════════════════
//  EVALUATE RULES  (called from loop() every minute)
// ═══════════════════════════════════════════════════════════════════════════════

#define SCRIPT_MAX_INTERVAL_SECS 31536000L // one year

// An at: rule may fire within this many seconds after HH:MM. Must be longer than the
// 60 s evaluation period, otherwise loop() latency could make a rule miss its minute.
#define SCRIPT_AT_WINDOW_SECS 120

// forceIdx >= 0: test mode — send only that rule now (0-based), ignoring its enabled flag,
// interval, at: time and trigger condition. The battery-forwarding check is skipped.
// Returns true if at least one rule was sent.
bool MyMesh::_scriptEvaluate(int forceIdx) {
  bool any_sent = false;
  uint32_t now = getRTCClock()->getCurrentTime();
  uint16_t bat_mv = board.getBattMilliVolts();
  float temp_f = board.getMCUTemperature(); // NaN if not supported by target
  int16_t noise_dbm = (int16_t)_radio->getNoiseFloor();

  bool lpp_read = false; // attached sensors are only read if a due rule needs them

  for (uint8_t i = 0; i < _scriptRuleCount; i++) {
    if (forceIdx >= 0 && i != (uint8_t)forceIdx) continue;
    const bool force = (forceIdx >= 0);
    ScriptRule &r = _scriptRules[i];
    if (!force && !r.enabled) continue;

    if (!force) {
      uint32_t effective_interval = max((uint32_t)SCRIPT_MIN_INTERVAL_SECS, r.interval_secs);
      uint32_t slack = 0;

      if (r.at_hour != -1) {
        // Most recent occurrence of HH:MM (today, or yesterday if not reached yet)
        uint32_t since = (now % 86400 + 86400 - (r.at_hour * 3600UL + r.at_minute * 60UL)) % 86400;
        if (since >= SCRIPT_AT_WINDOW_SECS) continue;
        // Already sent for this occurrence?
        if (r.last_fired != 0 && r.last_fired <= now && (now - r.last_fired) <= since) continue;
        // The send time varies within the window, so a daily rule may be slightly
        // less than 86400 s after the previous send. Without slack it would skip a day.
        slack = SCRIPT_AT_WINDOW_SECS;
      }

      // Enforce minimum interval
      if (r.last_fired != 0 && (now - r.last_fired) + slack < effective_interval) continue;
    }

    // Skip rules without a valid reading: 0 mV means the board cannot measure its battery,
    // and a noise floor of 0 means the radio has not been calibrated yet.
    switch (_ruleSource(r)) {
    case REPORT_BAT:
      if (bat_mv == 0) continue;
      break;
    case REPORT_TEMP:
      if (isnan(temp_f)) continue;
      break;
    case REPORT_NOISE:
      if (noise_dbm == 0) continue;
      break;
    case REPORT_LPP:
      break; // checked below, when the sensors are read
    }

    // Evaluate trigger
    bool fire = false;
    int16_t actual_value = 0;
    const char *unit = "";
    float lpp_value = 0;
    const LppTypeInfo *lpp_info = nullptr;

    if (_isLppRule(r)) {
      if (!lpp_read) {
        _lppReadSensors(telemetry); // shared buffer, every user refills it before use
        lpp_read = true;
      }
      lpp_info = _lppInfo(r.lpp_type);
      if (!lpp_info || !_lppFind(telemetry, r.lpp_channel, r.lpp_type, lpp_value)) continue; // sensor missing
      unit = lpp_info->unit;
    }

    switch (r.trigger) {
    case TRIGGER_LPP_BELOW:
      fire = (lpp_value < r.lpp_value);
      break;

    case TRIGGER_LPP_ABOVE:
      fire = (lpp_value > r.lpp_value);
      break;

    case TRIGGER_BAT_BELOW:
      actual_value = (int16_t)bat_mv;
      unit = "mV";
      fire = (bat_mv < (uint16_t)r.trigger_value);
      break;

    case TRIGGER_BAT_ABOVE:
      actual_value = (int16_t)bat_mv;
      unit = "mV";
      fire = (bat_mv > (uint16_t)r.trigger_value);
      break;

    case TRIGGER_TEMP_BELOW:
      actual_value = (int16_t)lroundf(temp_f);
      unit = "C";
      fire = (temp_f < (float)r.trigger_value); // compare before rounding
      break;

    case TRIGGER_TEMP_ABOVE:
      actual_value = (int16_t)lroundf(temp_f);
      unit = "C";
      fire = (temp_f > (float)r.trigger_value); // compare before rounding
      break;

    case TRIGGER_NOISE_ABOVE:
      actual_value = noise_dbm;
      unit = "dBm";
      fire = (noise_dbm > r.trigger_value);
      break;

    case TRIGGER_NOISE_BELOW:
      actual_value = noise_dbm;
      unit = "dBm";
      fire = (noise_dbm < r.trigger_value);
      break;

    case TRIGGER_PERIODIC:
      switch (r.report_var) {
      case REPORT_BAT:
        actual_value = (int16_t)bat_mv;
        unit = "mV";
        fire = true;
        break;
      case REPORT_TEMP:
        actual_value = (int16_t)lroundf(temp_f);
        unit = "C";
        fire = true;
        break;
      case REPORT_NOISE:
        actual_value = noise_dbm;
        unit = "dBm";
        fire = true;
        break;
      case REPORT_LPP:
        fire = true;
        break;
      }
      break;
    }

    if (force) fire = true;
    if (!fire) continue;

    // Build message — replace {value} and {unit} in the template
    const char *tmpl = r.message[0] ? r.message : "{value}{unit}";
    char val_str[16];
    if (lpp_info) {
      _formatFloat(val_str, sizeof(val_str), lpp_value, lpp_info->decimals);
    } else {
      snprintf(val_str, sizeof(val_str), "%d", (int)actual_value);
    }

    // Manual template substitution without dynamic allocation
    char buf[128];
    const char *src = tmpl;
    char *dst = buf;
    char *end = buf + sizeof(buf) - 1;
    while (*src && dst < end) {
      if (strncmp(src, "{value}", 7) == 0) {
        size_t vlen = strlen(val_str);
        if (dst + vlen < end) {
          memcpy(dst, val_str, vlen);
          dst += vlen;
        }
        src += 7;
      } else if (strncmp(src, "{unit}", 6) == 0) {
        size_t ulen = strlen(unit);
        if (dst + ulen < end) {
          memcpy(dst, unit, ulen);
          dst += ulen;
        }
        src += 6;
      } else {
        *dst++ = *src++;
      }
    }
    *dst = 0;

    _scriptSendMessage(r, buf);
    any_sent = true;
    if (!force) r.last_fired = now; // a test must not shift the normal schedule
    // last_fired is not persisted to SPIFFS on every fire — it resets on reboot.
    // Worst case: one extra message sent after an unexpected reboot, which is acceptable.
  }

  // Check if battery forwarding state has changed since last eval
  if (!(forceIdx >= 0) && _batt_fwd_report && _bootConfig.enabled && _bootConfig.chan_name[0] != 0) {
    bool cur = batt_fwd_suspended;
    if (cur != _batt_fwd_last) {
      _batt_fwd_last = cur;
      char msg[64]; // node name is prepended by _scriptSendMessage()
      uint16_t mv = board.getBattMilliVolts();
      if (cur) {
        snprintf(msg, sizeof(msg), "Bat fwd SUSPENDED (%umV)", (unsigned)mv);
      } else {
        snprintf(msg, sizeof(msg), "Bat fwd RESUMED (%umV)", (unsigned)mv);
      }
      ScriptRule tmp = {};
      tmp.chan_type = _bootConfig.chan_type;
      memcpy(tmp.chan_name,   _bootConfig.chan_name,   sizeof(tmp.chan_name));
      memcpy(tmp.scope_name, _bootConfig.scope_name,  sizeof(tmp.scope_name));
      tmp.zero_hop = _bootConfig.zero_hop;
      _scriptSendMessage(tmp, msg);
    }
  }
  return any_sent;
}

// ═══════════════════════════════════════════════════════════════════════════════
//  CLI PARSER
// ═══════════════════════════════════════════════════════════════════════════════
//
// Command format:
//   report add bat<3400  /3600 @private:MyKey  "Battery low: {value}{unit}"
//   report add bat>4300  /3600 @hash:AlertChan "Battery high: {value}{unit}"
//   report add temp<-10  /3600 @private:MyKey  "Temp low: {value}{unit}"
//   report add temp>60   /3600 @hash:Chan      "Temp high: {value}{unit}"
//   report add noise>-90 /3600 @hash:Chan      "Noise: {value}{unit}"
//   report add noise<-80 /3600 @hash:Chan      "Noise: {value}{unit}"
//   report add report:bat   /3600 @hash:Chan   "Battery: {value}{unit}"
//   report add report:temp  /1800 @hash:Chan   "Temp: {value}{unit}"
//   report add report:noise /7200 @hash:Chan   "Noise floor: {value}{unit}"
//   report add report:lpp2.hum /3600 @hash:Chan "Humidity: {value}{unit}"
//   report add lpp3.volt<11.5  /1800 @hash:Chan "Solar low: {value}{unit}"
//   report sensors            (readings available to lpp rules)
//   report list
//   report del <idx>          (1-based index)
//   report clear
//   report test <idx>         (force immediate fire)
//   report enable <idx>
//   report disable <idx>

static const char *_triggerName(ScriptTriggerType t, ScriptReportVar rv) {
  switch (t) {
  case TRIGGER_BAT_BELOW:
    return "bat<";
  case TRIGGER_BAT_ABOVE:
    return "bat>";
  case TRIGGER_TEMP_BELOW:
    return "temp<";
  case TRIGGER_TEMP_ABOVE:
    return "temp>";
  case TRIGGER_NOISE_ABOVE:
    return "noise>";
  case TRIGGER_NOISE_BELOW:
    return "noise<";
  case TRIGGER_LPP_BELOW:
  case TRIGGER_LPP_ABOVE:
    return "lpp"; // formatted by _triggerText()
  case TRIGGER_PERIODIC:
    switch (rv) {
    case REPORT_LPP:
      return "report:lpp"; // formatted by _triggerText()
    case REPORT_BAT:
      return "report:bat";
    case REPORT_TEMP:
      return "report:temp";
    case REPORT_NOISE:
      return "report:noise";
    }
  }
  return "?";
}

// Trigger as entered on the CLI: "bat<3400", "lpp2.hum>80.5" or "report:bat"
static const char *_triggerText(const ScriptRule &r, char *buf, size_t size) {
  const char *name = _triggerName(r.trigger, r.report_var);
  if (_isLppRule(r)) {
    const LppTypeInfo *info = _lppInfo(r.lpp_type);
    char ch[4] = "";
    if (r.lpp_channel) snprintf(ch, sizeof(ch), "%u", (unsigned)r.lpp_channel);
    char limit[16] = "";
    if (r.trigger != TRIGGER_PERIODIC) {
      limit[0] = r.trigger == TRIGGER_LPP_BELOW ? '<' : '>';
      _formatFloat(limit + 1, sizeof(limit) - 1, r.lpp_value, 3);
      // Trim trailing zeros: "11.500" -> "11.5", "40.000" -> "40"
      char *e = limit + strlen(limit) - 1;
      while (*e == '0')
        *e-- = 0;
      if (*e == '.') *e = 0;
    }
    snprintf(buf, size, "%s%s.%s%s", name, ch, info && info->name ? info->name : "?", limit);
  } else if (r.trigger == TRIGGER_PERIODIC) {
    snprintf(buf, size, "%s", name);
  } else {
    snprintf(buf, size, "%s%d", name, (int)r.trigger_value);
  }
  return buf;
}

// Parse "@hash:NAME" or "@private:KEY" and advance p past it.
// Returns nullptr on success, otherwise an error text.
static const char *_parseChannel(const char *&p, ChanType &type, char *name, size_t name_size) {
  if (strncmp(p, "@hash:", 6) == 0) {
    type = CHAN_HASH;
    p += 6;
  } else if (strncmp(p, "@private:", 9) == 0) {
    type = CHAN_PRIVATE;
    p += 9;
  } else {
    return "Err - expected @hash:NAME or @private:KEY";
  }
  size_t len = 0;
  bool hex = true;
  while (*p && *p != ' ') {
    if (len + 1 >= name_size) return "Err - channel name/key too long";
    if (!isxdigit((unsigned char)*p)) hex = false;
    name[len++] = *p++;
  }
  name[len] = 0;
  if (len == 0) return "Err - empty channel name/key";
  if (type == CHAN_PRIVATE && (len != 32 || !hex)) return "Err - private key must be 32 hex chars";
  return nullptr;
}

// Parse exactly "H:MM" / "HH:MM", terminated by space, quote or end of string.
static bool _parseTime(const char *s, int8_t &hour, int8_t &minute) {
  int v[2] = { 0, 0 };
  for (int k = 0; k < 2; k++) {
    int digits = 0;
    while (isdigit((unsigned char)*s) && digits < 2) {
      v[k] = v[k] * 10 + (*s++ - '0');
      digits++;
    }
    if (digits == 0 || (k == 1 && digits != 2)) return false;
    if (k == 0 && *s++ != ':') return false;
  }
  if ((*s && *s != ' ' && *s != '"') || v[0] > 23 || v[1] > 59) return false;
  hour = (int8_t)v[0];
  minute = (int8_t)v[1];
  return true;
}

// Parse a whole number within min..max that ends at a space, '/' or end of string.
static bool _parseInt(const char *&p, long min, long max, long &value) {
  char *end;
  value = strtol(p, &end, 10);
  if (end == p || isspace((unsigned char)*p) || (*end && *end != ' ' && *end != '/')) return false;
  if (value < min || value > max) return false;
  p = end;
  return true;
}

// Parse a 1-based rule number. Returns the 0-based index, or -1 if it is not a valid rule.
static int _parseIndex(const char *p, uint8_t count) {
  long n;
  while (*p == ' ')
    p++;
  return _parseInt(p, 1, count, n) ? (int)n - 1 : -1;
}

// Everything that may follow the channel in "report add" and "report boot set"
struct ReportOptions {
  bool zero_hop = false;
  char scope_name[32] = "";
  int8_t at_hour = -1;
  int8_t at_minute = 0;
  char message[64] = "";
};

// Parse options and message. Anything not recognised is an error, so that a typo in an
// option cannot silently change how a message is sent.
// is_boot: at: is not allowed, and the message may be written without quotes.
// Returns false with an error text in reply.
static bool _parseOptions(const char *p, ReportOptions &opt, bool is_boot, char *reply) {
  bool have_msg = false;
  for (;;) {
    while (*p == ' ')
      p++;
    if (*p == 0) return true;

    size_t len = strcspn(p, " \"");
    if (*p == '"') {
      const char *end = strchr(++p, '"');
      if (!end || have_msg) {
        strcpy(reply, have_msg ? "Err - only one quoted message allowed" : "Err - missing closing quote");
        return false;
      }
      len = end - p;
      if (len >= sizeof(opt.message)) {
        snprintf(reply, 160, "Err - message too long (max %d bytes)", (int)sizeof(opt.message) - 1);
        return false;
      }
      memcpy(opt.message, p, len);
      opt.message[len] = 0;
      have_msg = true;
      p = end + 1;
    } else if (len == 8 && strncmp(p, "@zerohop", 8) == 0) {
      opt.zero_hop = true;
      p += len;
    } else if (strncmp(p, "@scope:", 7) == 0) {
      if (len == 7 || len - 7 >= sizeof(opt.scope_name)) {
        strcpy(reply, "Err - invalid scope name");
        return false;
      }
      memcpy(opt.scope_name, p + 7, len - 7);
      opt.scope_name[len - 7] = 0;
      p += len;
    } else if (!is_boot && strncmp(p, "at:", 3) == 0) {
      if (!_parseTime(p + 3, opt.at_hour, opt.at_minute)) {
        strcpy(reply, "Err - invalid time, use at:HH:MM (00:00-23:59 UTC)");
        return false;
      }
      p += len;
    } else if (is_boot && !have_msg && *p != '@' && strncmp(p, "at:", 3) != 0) {
      // Unquoted boot message: the rest of the line
      if (strstr(p, " @zerohop") || strstr(p, " @scope:") || strchr(p, '"')) {
        strcpy(reply, "Err - put the message in quotes");
        return false;
      }
      if (strlen(p) >= sizeof(opt.message)) {
        snprintf(reply, 160, "Err - message too long (max %d bytes)", (int)sizeof(opt.message) - 1);
        return false;
      }
      strcpy(opt.message, p);
      return true;
    } else {
      snprintf(reply, 160, "Err - unknown option '%.*s' (message must be in quotes)", (int)(len < 40 ? len : 40), p);
      return false;
    }
  }
}

void MyMesh::scriptHandleCommand(const char *arg, char *reply, ClientInfo *sender) {
  char trig_buf[40]; // scratch buffer for _triggerText()
#ifdef ETHERNET_ENABLED
  // Serial and Ethernet both have sender == NULL, so the full list printed directly to
  // Serial would never reach an Ethernet client. Always use the paged reply instead.
  bool is_remote = true;
#else
  bool is_remote = (sender != NULL); // Check if commands are from Serial (ClientInfo = NULL).
#endif
  while (*arg == ' ')
    arg++; // skip leading spaces

  // ── report list [page] / report list d<n> ────────────────────────────────────
  // "report list"      — compact paged view, page 1
  // "report list 2"    — compact paged view, page 2
  // "report list d1"   — full detail for report n
  if (strncmp(arg, "list", 4) == 0 && (arg[4] == 0 || arg[4] == ' ')) {
    if (_scriptRuleCount == 0) {
      strcpy(reply, "No reports");
      return;
    }
    if (!is_remote) {
      // Serial CLI full output — no size limit
      for (uint8_t i = 0; i < _scriptRuleCount; i++) {
        const ScriptRule &r = _scriptRules[i];
        char at_buf[12] = "";
        if (r.at_hour != -1) snprintf(at_buf, sizeof(at_buf), " at:%02d:%02d", r.at_hour, r.at_minute);
        const char *ct = r.chan_type == CHAN_HASH ? "hash" : "private";
        Serial.printf("%d:%s %s/%us%s @%s:%s%s%s%s \"%s\"\n", i + 1, r.enabled ? "on" : "off",
                      _triggerText(r, trig_buf, sizeof(trig_buf)), r.interval_secs, at_buf, ct, r.chan_name,
                      r.zero_hop ? " @zerohop" : "", r.scope_name[0] ? " @scope:" : "",
                      r.scope_name[0] ? r.scope_name : "", r.message);
      }
      reply[0] = '\0';
      return;
    } else {
      const char *list_arg = arg + 4;
      while (*list_arg == ' ')
        list_arg++;

      // ── Detail view: report list d<n> ──────────────────────────────────────
      if (list_arg[0] == 'd') {
        int idx = _parseIndex(list_arg + 1, _scriptRuleCount);
        if (idx < 0) {
          snprintf(reply, 160, "Err - invalid index (1..%d)", (int)_scriptRuleCount);
          return;
        }
        const ScriptRule &r = _scriptRules[idx];
        char at_buf[12] = "";
        if (r.at_hour != -1) snprintf(at_buf, sizeof(at_buf), " at:%02d:%02d", r.at_hour, r.at_minute);
        const char *dct = r.chan_type == CHAN_HASH ? "hash" : "private";
        snprintf(reply, 160, "%d:%s %s/%us%s @%s:%s%s%s%s \"%s\"", idx + 1, r.enabled ? "on" : "off",
                 _triggerText(r, trig_buf, sizeof(trig_buf)), r.interval_secs, at_buf, dct, r.chan_name,
                 r.zero_hop ? " @zerohop" : "", r.scope_name[0] ? " @scope:" : "",
                 r.scope_name[0] ? r.scope_name : "", r.message);
        return;
      }

      // ── Compact paged view ────────────────────────────────────────────────
      // Compact format per report (~45 bytes):
      //   "1:on report:bat/3600 @h:alertchan at:08:00"
      //   "2:off bat<3400/1800 @p:b8da.."
      // @h: = hash channel, @p: = first 4 chars of private key + ".."
      // Longest compact line is about 70 bytes:
      //   "8:off report:lpp12.presence/86400 @p:b8da.. 23:59 @s:denmar"
      // so 2 rules always fit in the 160 byte reply
      const int RULES_PER_PAGE = 2;
      int total_pages = ((int)_scriptRuleCount + RULES_PER_PAGE - 1) / RULES_PER_PAGE;
      long page = 1;
      if (list_arg[0] && !_parseInt(list_arg, 1, total_pages, page)) {
        snprintf(reply, 160, "Err - invalid page (1..%d)", total_pages);
        return;
      }
      int start = ((int)page - 1) * RULES_PER_PAGE;

      int len = 0;
      // Page header: "p1/2: " to show navigation
      len += snprintf(reply + len, 160 - len, "p%d/%d:\n", (int)page, total_pages);

      int end = start + RULES_PER_PAGE;
      if (end > (int)_scriptRuleCount) end = (int)_scriptRuleCount;

      for (int i = start; i < end; i++) {
        const ScriptRule &r = _scriptRules[i];

        // Channel: @h:name, @p:first4.. or @dm:first4..
        char chan_buf[14];
        if (r.chan_type == CHAN_HASH) {
          snprintf(chan_buf, sizeof(chan_buf), "@h:%.7s", r.chan_name);
        } else {
          snprintf(chan_buf, sizeof(chan_buf), "@p:%.4s..", r.chan_name);
        }

        // at: suffix
        char at_buf[10] = "";
        if (r.at_hour != -1) snprintf(at_buf, sizeof(at_buf), " %02d:%02d", r.at_hour, r.at_minute);

        // scope/zerohop suffix
        char sc_buf[18] = "";
        if (r.zero_hop) {
          snprintf(sc_buf, sizeof(sc_buf), " @zh");
        } else if (r.scope_name[0]) {
          snprintf(sc_buf, sizeof(sc_buf), " @s:%.6s", r.scope_name);
        }

        len += snprintf(reply + len, 160 - len, "%d:%s %s/%u %s%s%s\n", i + 1, r.enabled ? "on" : "off",
                        _triggerText(r, trig_buf, sizeof(trig_buf)), r.interval_secs, chan_buf, at_buf, sc_buf);

        if (len >= 155) break;
      }
      return;
    }
  }

  // ── report sensors [page] ───────────────────────────────────────────────────
  // Lists every reading that can be used in a rule, as <channel>:<type>=<value><unit>
  if (strncmp(arg, "sensors", 7) == 0 && (arg[7] == 0 || arg[7] == ' ')) {
    const int PAGE_CHARS = 130; // leaves room for the "more" line
    int want = atoi(arg + 7);
    if (want < 1) want = 1;
    _lppReadSensors(telemetry);

    uint8_t pos = 0, ch;
    const LppTypeInfo *info;
    float value;
    int page = 1, len = 0;
    bool more = false;
    reply[0] = 0;
    while (_lppNext(telemetry, pos, ch, info, value)) {
      char val[16], item[40];
      _formatFloat(val, sizeof(val), value, info->decimals);
      int n = snprintf(item, sizeof(item), "%u:%s=%s%s ", (unsigned)ch, info->name, val, info->unit);
      if (len + n > PAGE_CHARS) {
        if (page == want) {
          more = true;
          break;
        }
        page++;
        len = 0;
      }
      if (page == want) strcpy(reply + len, item);
      len += n;
    }
    if (reply[0] == 0) {
      strcpy(reply, "Err - no more sensors");
    } else if (more) {
      snprintf(reply + len, 160 - len, "\nmore: report sensors %d", page + 1);
    }
    return;
  }

  // ── report clear ────────────────────────────────────────────────────────────
  if (strcmp(arg, "clear") == 0) {
    _scriptRuleCount = 0;
    memset(_scriptRules, 0, sizeof(_scriptRules));
    _scriptRulesDirty = true; // deferred save — avoids blocking CLI on nRF52
    strcpy(reply, "OK - all rules cleared");
    return;
  }

  // ── report del <n> ──────────────────────────────────────────────────────────
  if (strncmp(arg, "del ", 4) == 0) {
    int idx = _parseIndex(arg + 4, _scriptRuleCount);
    if (idx < 0) {
      snprintf(reply, 160, "Err - invalid index (1..%d)", (int)_scriptRuleCount);
      return;
    }
    // Shift subsequent rules down one slot
    for (int j = idx; j < (int)_scriptRuleCount - 1; j++) {
      _scriptRules[j] = _scriptRules[j + 1];
    }
    _scriptRuleCount--;
    // All slots are written to the file, so wipe the freed one (it may hold a private key)
    memset(&_scriptRules[_scriptRuleCount], 0, sizeof(_scriptRules[0]));
    _scriptRulesDirty = true; // deferred save — avoids blocking CLI on nRF52
    snprintf(reply, 160, "OK - rule %d deleted", idx + 1);
    return;
  }

  // ── report enable / disable <n> ─────────────────────────────────────────────
  if (strncmp(arg, "enable ", 7) == 0 || strncmp(arg, "disable ", 8) == 0) {
    bool en = (arg[0] == 'e');
    int idx = _parseIndex(arg + (en ? 7 : 8), _scriptRuleCount);
    if (idx < 0) {
      snprintf(reply, 160, "Err - invalid index (1..%d)", (int)_scriptRuleCount);
      return;
    }
    _scriptRules[idx].enabled = en;
    _scriptRulesDirty = true; // deferred save — avoids blocking CLI on nRF52
    snprintf(reply, 160, "OK - rule %d %s", idx + 1, en ? "enabled" : "disabled");
    return;
  }

  // ── report test <n> ─────────────────────────────────────────────────────────
  if (strncmp(arg, "test ", 5) == 0) {
    int idx = _parseIndex(arg + 5, _scriptRuleCount);
    if (idx < 0) {
      snprintf(reply, 160, "Err - invalid index (1..%d)", (int)_scriptRuleCount);
      return;
    }
    if (!_scriptEvaluate(idx)) {
      strcpy(reply, "Err - no valid reading for this rule, nothing sent");
      return;
    }
    snprintf(reply, 160, "OK - rule %d tested", idx + 1);
    return;
  }

  // ── report add ──────────────────────────────────────────────────────────────
  if (strncmp(arg, "add ", 4) == 0) {
    if (_scriptRuleCount >= MAX_SCRIPT_RULES) {
      snprintf(reply, 160, "Err - max %d rules reached", MAX_SCRIPT_RULES);
      return;
    }

    const char *p = arg + 4;
    ScriptRule r;
    memset(&r, 0, sizeof(r));
    r.enabled = true;
    r.at_hour = -1;
    r.at_minute = 0;

    // Parse trigger: bat<, bat>, temp<, temp>, noise>, noise< or report:bat/temp/noise
    if (strncmp(p, "report:", 7) == 0) {
      r.trigger = TRIGGER_PERIODIC;
      p += 7;
      if (strncmp(p, "bat", 3) == 0) {
        r.report_var = REPORT_BAT;
        p += 3;
      } else if (strncmp(p, "temp", 4) == 0) {
        r.report_var = REPORT_TEMP;
        p += 4;
      } else if (strncmp(p, "noise", 5) == 0) {
        r.report_var = REPORT_NOISE;
        p += 5;
      } else if (strncmp(p, "lpp", 3) == 0) {
        r.report_var = REPORT_LPP;
        const char *err = _parseLpp(p, r);
        if (err) {
          strcpy(reply, err);
          return;
        }
      } else {
        strcpy(reply, "Err - unknown report var (bat/temp/noise/lppN.type)");
        return;
      }
    } else if (strncmp(p, "lpp", 3) == 0) {
      const char *err = _parseLpp(p, r);
      if (err) {
        strcpy(reply, err);
        return;
      }
      if (*p != '<' && *p != '>') {
        strcpy(reply, "Err - expected < or > after sensor type");
        return;
      }
      r.trigger = (*p++ == '<') ? TRIGGER_LPP_BELOW : TRIGGER_LPP_ABOVE;
      char *num_end;
      r.lpp_value = (float)strtod(p, &num_end);
      if (num_end == p || !(*num_end == ' ' || *num_end == '/') || !(fabsf(r.lpp_value) < 1e9f)) {
        strcpy(reply, "Err - invalid threshold, e.g. lpp2.hum>80.5");
        return;
      }
      p = num_end;
    } else {
      // Detect variable and operator
      const char *ops[] = { "bat<", "bat>", "temp<", "temp>", "noise>", "noise<" };
      ScriptTriggerType types[] = { TRIGGER_BAT_BELOW,  TRIGGER_BAT_ABOVE,   TRIGGER_TEMP_BELOW,
                                    TRIGGER_TEMP_ABOVE, TRIGGER_NOISE_ABOVE, TRIGGER_NOISE_BELOW };
      bool found = false;
      for (int k = 0; k < 6; k++) {
        size_t olen = strlen(ops[k]);
        if (strncmp(p, ops[k], olen) == 0) {
          r.trigger = types[k];
          p += olen;
          // Whole numbers only: mV, degrees C or dBm
          const long min_val[] = { 1, 1, -200, -200, -200, -200 };
          const long max_val[] = { 32767, 32767, 200, 200, 0, 0 };
          long value;
          if (!_parseInt(p, min_val[k], max_val[k], value)) {
            snprintf(reply, 160, "Err - invalid threshold, use a whole number %ld..%ld", min_val[k], max_val[k]);
            return;
          }
          r.trigger_value = (int16_t)value;
          found = true;
          break;
        }
      }
      if (!found) {
        strcpy(reply, "Err - unknown trigger (bat<, bat>, temp<, temp>, noise>, noise<, lppN.type, report:X)");
        return;
      }
    }

    // Parse interval: /NNNN (seconds)
    while (*p == ' ')
      p++;
    if (*p != '/') {
      strcpy(reply, "Err - expected /interval_secs");
      return;
    }
    p++;
    long interval;
    if (!_parseInt(p, SCRIPT_MIN_INTERVAL_SECS, SCRIPT_MAX_INTERVAL_SECS, interval) || *p == '/') {
      snprintf(reply, 160, "Err - interval must be %ld..%ld secs", (long)SCRIPT_MIN_INTERVAL_SECS,
               (long)SCRIPT_MAX_INTERVAL_SECS);
      return;
    }
    r.interval_secs = (uint32_t)interval;

    // Options may appear in any order; at: is also accepted before the channel
    ReportOptions opt;
    while (*p == ' ')
      p++;
    if (strncmp(p, "at:", 3) == 0) {
      if (!_parseTime(p + 3, opt.at_hour, opt.at_minute)) {
        strcpy(reply, "Err - invalid time, use at:HH:MM (00:00-23:59 UTC)");
        return;
      }
      while (*p && *p != ' ')
        p++;
      while (*p == ' ')
        p++;
    }

    // Parse channel: @hash:NAME or @private:KEY
    const char *err = _parseChannel(p, r.chan_type, r.chan_name, sizeof(r.chan_name));
    if (err) {
      strcpy(reply, err);
      return;
    }
    if (!_parseOptions(p, opt, false, reply)) return;
    if (opt.scope_name[0] && !region_map.findByName(opt.scope_name)) {
      snprintf(reply, 160, "Err - unknown region '%s'", opt.scope_name);
      return;
    }
    r.zero_hop = opt.zero_hop;
    r.at_hour = opt.at_hour;
    r.at_minute = opt.at_minute;
    strcpy(r.scope_name, opt.scope_name);
    strcpy(r.message, opt.message[0] ? opt.message : "{value}{unit}");

    _scriptRules[_scriptRuleCount++] = r;
    _scriptRulesDirty = true; // deferred save — avoids blocking CLI on nRF52
    char at_reply[12] = "";
    if (r.at_hour != -1) snprintf(at_reply, sizeof(at_reply), " at:%02d:%02d", r.at_hour, r.at_minute);
    const char *ctype_str = r.chan_type == CHAN_HASH ? "hash" : "private";
    snprintf(reply, 160, "OK - rule %d added: %s/%us%s @%s:%s%s%s", (int)_scriptRuleCount,
             _triggerText(r, trig_buf, sizeof(trig_buf)), r.interval_secs, at_reply, ctype_str, r.chan_name,
             r.scope_name[0] ? " @scope:" : "", r.scope_name[0] ? r.scope_name : "");
    return;
  }

  // ── report boot set/clear/show ───────────────────────────────────────────
  if (strncmp(arg, "boot", 4) == 0 && (arg[4] == 0 || arg[4] == ' ')) {
    const char *sub = arg + 4;
    while (*sub == ' ')
      sub++;

    if (strncmp(sub, "clear", 5) == 0) {
      memset(&_bootConfig, 0, sizeof(_bootConfig));
      _scriptRulesDirty = true;
      strcpy(reply, "OK - boot message cleared");
      return;
    }

    if (strncmp(sub, "show", 4) == 0) {
      if (!_bootConfig.enabled || _bootConfig.chan_name[0] == 0) {
        strcpy(reply, "Boot message: not set");
      } else {
        const char *ct = _bootConfig.chan_type == CHAN_HASH ? "hash" : "private";
        snprintf(reply, 160, "Boot: @%s:%s%s%s%s \"%s\"", ct, _bootConfig.chan_name,
                 _bootConfig.zero_hop ? " @zerohop" : "", _bootConfig.scope_name[0] ? " @scope:" : "",
                 _bootConfig.scope_name[0] ? _bootConfig.scope_name : "", _bootConfig.message);
      }
      return;
    }

    if (strncmp(sub, "set ", 4) == 0) {
      const char *p = sub + 4;
      BootConfig cfg; // parsed separately, so a typo does not wipe the existing config
      memset(&cfg, 0, sizeof(cfg));

      while (*p == ' ')
        p++;
      const char *err = _parseChannel(p, cfg.chan_type, cfg.chan_name, sizeof(cfg.chan_name));
      if (err) {
        strcpy(reply, err);
        return;
      }

      ReportOptions opt;
      if (!_parseOptions(p, opt, true, reply)) return;
      if (opt.scope_name[0] && !region_map.findByName(opt.scope_name)) {
        snprintf(reply, 160, "Err - unknown region '%s'", opt.scope_name);
        return;
      }
      cfg.zero_hop = opt.zero_hop;
      strcpy(cfg.scope_name, opt.scope_name);
      strcpy(cfg.message, opt.message[0] ? opt.message : "Rebooted");

      cfg.enabled = true;
      _bootConfig = cfg;
      _scriptRulesDirty = true;
      const char *ct = _bootConfig.chan_type == CHAN_HASH ? "hash" : "private";
      snprintf(reply, 160, "OK - boot set: @%s:%s%s \"%s\"", ct, _bootConfig.chan_name,
               _bootConfig.zero_hop ? " @zerohop" : "", _bootConfig.message);
      return;
    }

    strcpy(reply, "Err - usage: report boot <set @chan msg|clear|show>");
    return;
  }

  // ── Unknown sub-command ───────────────────────────────────────────────────
  if (strncmp(arg, "batt_fwd", 8) == 0 && (arg[8] == 0 || arg[8] == ' ')) {
    const char* sub = arg + 8;
    while (*sub == ' ') sub++;
    if (strcmp(sub, "on") == 0) {
      _batt_fwd_report = true;
      _batt_fwd_last = batt_fwd_suspended;
      _scriptRulesDirty = true;
      strcpy(reply, "OK - battery fwd reporting on");
    } else if (strcmp(sub, "off") == 0) {
      _batt_fwd_report = false;
      _scriptRulesDirty = true;
      strcpy(reply, "OK - battery fwd reporting off");
    } else if (*sub == 0) {
      snprintf(reply, 160, "batt_fwd report: %s", _batt_fwd_report ? "on" : "off");
    } else {
      strcpy(reply, "Err - usage: report batt_fwd <on|off>");
    }
    return;
  }
    strcpy(reply, "Err - usage: report <add|list|del|clear|test|enable|disable|sensors|boot|batt_fwd>");
}
#endif