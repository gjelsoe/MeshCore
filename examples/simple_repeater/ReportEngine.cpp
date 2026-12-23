#if defined(REPORT_ENGINE)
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

#include <ctype.h>

// ═══════════════════════════════════════════════════════════════════════════════
//  LOAD / SAVE
// ═══════════════════════════════════════════════════════════════════════════════

void MyMesh::_scriptLoad() {
  memset(_scriptRules, 0, sizeof(_scriptRules));
  memset(&_bootConfig, 0, sizeof(_bootConfig));
  _scriptRuleCount = 0;

  // Try JSON format first (current format)
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  File f = _fs->open(SCRIPT_RULES_FILE_JSON, FILE_O_READ);
#elif defined(RP2040_PLATFORM)
  File f = _fs->open(SCRIPT_RULES_FILE_JSON, "r");
#else
  File f = _fs->open(SCRIPT_RULES_FILE_JSON);
#endif
  if (f) {
    ScriptRulesSerializer ser(_scriptRuleCount, _scriptRules, _bootConfig, _batt_fwd_report);
    bool ok = ser.loadSerial(f);
    f.close();
    if (!ok) {
      // Unreadable or old-format rule data: never keep a rule count without the rules
      memset(_scriptRules, 0, sizeof(_scriptRules));
      _scriptRuleCount = 0;
    }
    if (_scriptRuleCount > MAX_SCRIPT_RULES) _scriptRuleCount = MAX_SCRIPT_RULES;
    MESH_DEBUG_PRINTLN("ScriptEngine: loaded %d rules (JSON)", (int)_scriptRuleCount);
    return;
  }

  // Fall back to binary format (migration from old format)
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  File fb = _fs->open(SCRIPT_RULES_FILE, FILE_O_READ);
#elif defined(RP2040_PLATFORM)
  File fb = _fs->open(SCRIPT_RULES_FILE, "r");
#else
  File fb = _fs->open(SCRIPT_RULES_FILE);
#endif
  if (!fb) return;

  static ScriptRulesFile hdr;
  if (fb.read((uint8_t *)&hdr, sizeof(hdr)) == sizeof(hdr) &&
      hdr.version == 1) { // only migrate binary files written before JSON format
    if (hdr.count > MAX_SCRIPT_RULES) hdr.count = MAX_SCRIPT_RULES;
    memcpy(_scriptRules, hdr.rules, hdr.count * sizeof(ScriptRule));
    _scriptRuleCount = hdr.count;
    MESH_DEBUG_PRINTLN("ScriptEngine: loaded %d rules (binary, migrating)", (int)_scriptRuleCount);
    _scriptRulesDirty = true; // trigger resave in JSON format
  }
  fb.close();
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
  // Remove old binary file if present (one-time migration cleanup)
  if (_fs->exists(SCRIPT_RULES_FILE)) _fs->remove(SCRIPT_RULES_FILE);
}

// ═══════════════════════════════════════════════════════════════════════════════
//  SEND HELPER
// ═══════════════════════════════════════════════════════════════════════════════

// Forward declaration
static void _scriptInitChannel(mesh::GroupChannel &ch, ChanType chan_type, const char *chan_name);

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
    if (_bootConfig.zero_hop) {
      sendZeroHop(pkt);
    } else if (_bootConfig.scope_name[0] != 0) {
      TransportKey scope;
      memset(scope.key, 0, sizeof(scope.key));
      RegionEntry *region = region_map.findByName(_bootConfig.scope_name);
      if (region) region_map.getTransportKeysFor(*region, &scope, 1);
      sendFloodScoped(scope, pkt, 0, _prefs.path_hash_mode + 1);
    } else {
      sendFloodScoped(default_scope, pkt, 0, _prefs.path_hash_mode + 1);
    }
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
    if (rule.zero_hop) {
      sendZeroHop(pkt);
    } else if (rule.scope_name[0] != 0) {
      TransportKey scope;
      memset(scope.key, 0, sizeof(scope.key));
      RegionEntry *region = region_map.findByName(rule.scope_name);
      if (region) region_map.getTransportKeysFor(*region, &scope, 1);
      sendFloodScoped(scope, pkt, 0, _prefs.path_hash_mode + 1);
    } else {
      sendFloodScoped(default_scope, pkt, 0, _prefs.path_hash_mode + 1);
    }
  }
  MESH_DEBUG_PRINTLN("ScriptEngine: sent '%s'", text);
}

// ═══════════════════════════════════════════════════════════════════════════════
//  EVALUATE RULES  (called from loop() every minute)
// ═══════════════════════════════════════════════════════════════════════════════

// An at: rule may fire within this many seconds after HH:MM. Must be longer than the
// 60 s evaluation period, otherwise loop() latency could make a rule miss its minute.
#define SCRIPT_AT_WINDOW_SECS 120

// forceIdx >= 0: test mode — send only that rule now (0-based), ignoring its enabled flag,
// interval, at: time and trigger condition. The battery-forwarding check is skipped.
void MyMesh::_scriptEvaluate(int forceIdx) {
  uint32_t now = getRTCClock()->getCurrentTime();
  uint16_t bat_mv = board.getBattMilliVolts();
  float temp_f = board.getMCUTemperature(); // NaN if not supported by target
  int16_t noise_dbm = (int16_t)_radio->getNoiseFloor();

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

    // Evaluate trigger
    bool fire = false;
    int16_t actual_value = 0;
    const char *unit = "";

    switch (r.trigger) {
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
      if (isnan(temp_f)) break;
      actual_value = (int16_t)temp_f;
      unit = "C";
      fire = (actual_value < r.trigger_value);
      break;

    case TRIGGER_TEMP_ABOVE:
      if (isnan(temp_f)) break;
      actual_value = (int16_t)temp_f;
      unit = "C";
      fire = (actual_value > r.trigger_value);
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
        if (!isnan(temp_f)) { // only fire if sensor is available
          actual_value = (int16_t)temp_f;
          unit = "C";
          fire = true;
        }
        break;
      case REPORT_NOISE:
        actual_value = noise_dbm;
        unit = "dBm";
        fire = true;
        break;
      }
      break;
    }

    if (force && isnan(temp_f) &&
        (r.trigger == TRIGGER_TEMP_BELOW || r.trigger == TRIGGER_TEMP_ABOVE ||
         (r.trigger == TRIGGER_PERIODIC && r.report_var == REPORT_TEMP)))
      continue; // no temperature sensor on this target: nothing to report
    if (force) fire = true;
    if (!fire) continue;

    // Build message — replace {value} and {unit} in the template
    const char *tmpl = r.message[0] ? r.message : "{value}{unit}";
    char val_str[16];
    snprintf(val_str, sizeof(val_str), "%d", (int)actual_value);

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
  case TRIGGER_PERIODIC:
    switch (rv) {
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

// Trigger as entered on the CLI: "bat<3400", "noise>-90" or "report:bat"
static const char *_triggerText(const ScriptRule &r, char *buf, size_t size) {
  const char *name = _triggerName(r.trigger, r.report_var);
  if (r.trigger == TRIGGER_PERIODIC) {
    snprintf(buf, size, "%s", name);
  } else {
    snprintf(buf, size, "%s%d", name, (int)r.trigger_value);
  }
  return buf;
}

// Find an option token (e.g. "@scope:") that starts a word and is outside the quoted
// message. Returns a pointer to the token, or nullptr.
static const char *_findOption(const char *s, const char *tok) {
  bool quoted = false;
  char prev = ' ';
  for (; *s; prev = *s++) {
    if (*s == '"') quoted = !quoted;
    if (!quoted && (prev == ' ' || prev == '"') && strncmp(s, tok, strlen(tok)) == 0) return s;
  }
  return nullptr;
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

// Parse the optional @scope:NAME option into dest (left untouched if not present).
static void _parseScope(const char *s, char *dest, size_t dest_size) {
  const char *t = _findOption(s, "@scope:");
  if (!t) return;
  t += 7;
  size_t i = 0;
  while (*t && *t != ' ' && *t != '"' && i < dest_size - 1)
    dest[i++] = *t++;
  dest[i] = 0;
}

// Copy the quoted message into dest. Returns false if there is no quoted message.
static bool _parseQuoted(const char *s, char *dest, size_t dest_size) {
  s = strchr(s, '"');
  if (!s) return false;
  s++;
  size_t i = 0;
  while (*s && *s != '"' && i < dest_size - 1)
    dest[i++] = *s++;
  dest[i] = 0;
  return true;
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

void MyMesh::scriptHandleCommand(const char *arg, char *reply, ClientInfo *sender) {
  char trig_buf[16]; // scratch buffer for _triggerText()
  bool is_remote = (sender != NULL); // Check if commands are from Serial (ClientInfo = NULL).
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
        int idx = atoi(list_arg + 1) - 1;
        if (idx < 0 || idx >= (int)_scriptRuleCount) {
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
      int page = list_arg[0] ? atoi(list_arg) : 1;
      if (page < 1) page = 1;

      // Determine reports per page by fitting into 150 bytes
      // Worst compact line: "8:off report:noise/86400 at:23:59 @p:b8da.. @s:world" = ~55 bytes
      // 150 / 57 = 2 reports per page safe minimum, use 3 as target
      const int RULES_PER_PAGE = 3;
      int start = (page - 1) * RULES_PER_PAGE;
      int total_pages = ((int)_scriptRuleCount + RULES_PER_PAGE - 1) / RULES_PER_PAGE;

      if (start >= (int)_scriptRuleCount) {
        snprintf(reply, 160, "Err - page %d of %d", page, total_pages);
        return;
      }

      int len = 0;
      // Page header: "p1/2: " to show navigation
      len += snprintf(reply + len, 160 - len, "p%d/%d:\n", page, total_pages);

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
    int idx = atoi(arg + 4) - 1; // convert 1-based to 0-based
    if (idx < 0 || idx >= (int)_scriptRuleCount) {
      snprintf(reply, 160, "Err - invalid index (1..%d)", (int)_scriptRuleCount);
      return;
    }
    // Shift subsequent rules down one slot
    for (int j = idx; j < (int)_scriptRuleCount - 1; j++) {
      _scriptRules[j] = _scriptRules[j + 1];
    }
    _scriptRuleCount--;
    _scriptRulesDirty = true; // deferred save — avoids blocking CLI on nRF52
    snprintf(reply, 160, "OK - rule %d deleted", idx + 1);
    return;
  }

  // ── report enable / disable <n> ─────────────────────────────────────────────
  if (strncmp(arg, "enable ", 7) == 0 || strncmp(arg, "disable ", 8) == 0) {
    bool en = (arg[0] == 'e');
    int idx = atoi(arg + (en ? 7 : 8)) - 1;
    if (idx < 0 || idx >= (int)_scriptRuleCount) {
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
    int idx = atoi(arg + 5) - 1;
    if (idx < 0 || idx >= (int)_scriptRuleCount) {
      snprintf(reply, 160, "Err - invalid index (1..%d)", (int)_scriptRuleCount);
      return;
    }
    const ScriptRule &r = _scriptRules[idx];
    bool is_temp = r.trigger == TRIGGER_TEMP_BELOW || r.trigger == TRIGGER_TEMP_ABOVE ||
                   (r.trigger == TRIGGER_PERIODIC && r.report_var == REPORT_TEMP);
    if (is_temp && isnan(board.getMCUTemperature())) {
      strcpy(reply, "Err - no temperature sensor, nothing sent");
      return;
    }
    _scriptEvaluate(idx);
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
      } else {
        strcpy(reply, "Err - unknown report var (bat/temp/noise)");
        return;
      }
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
          r.trigger_value = (int16_t)atoi(p + olen);
          p += olen;
          while (*p && *p != ' ')
            p++; // skip past the number
          found = true;
          break;
        }
      }
      if (!found) {
        strcpy(reply, "Err - unknown trigger (bat<, bat>, temp<, temp>, noise>, noise<, report:X)");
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
    r.interval_secs = (uint32_t)atoi(p);
    if (r.interval_secs < SCRIPT_MIN_INTERVAL_SECS) {
      snprintf(reply, 160, "Err - interval min %d secs (%d min)", SCRIPT_MIN_INTERVAL_SECS,
               SCRIPT_MIN_INTERVAL_SECS / 60);
      return;
    }
    while (*p && *p != ' ')
      p++; // skip past the number

    // Options may appear in any order; at: is also accepted before the channel
    while (*p == ' ')
      p++;
    const char *opts = p;
    if (strncmp(p, "at:", 3) == 0) {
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

    if (_findOption(p, "@zerohop")) r.zero_hop = true;
    _parseScope(p, r.scope_name, sizeof(r.scope_name));

    const char *at_tok = _findOption(opts, "at:");
    if (at_tok && !_parseTime(at_tok + 3, r.at_hour, r.at_minute)) {
      strcpy(reply, "Err - invalid time, use at:HH:MM (00:00-23:59 UTC)");
      return;
    }

    // Optional quoted message template
    if (!_parseQuoted(p, r.message, sizeof(r.message))) strcpy(r.message, "{value}{unit}");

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

      if (_findOption(p, "@zerohop")) cfg.zero_hop = true;
      _parseScope(p, cfg.scope_name, sizeof(cfg.scope_name));

      if (!_parseQuoted(p, cfg.message, sizeof(cfg.message))) {
        // Unquoted message: skip leading options, the rest is the message
        while (*p == ' ')
          p++;
        while (strncmp(p, "@zerohop", 8) == 0 || strncmp(p, "@scope:", 7) == 0) {
          while (*p && *p != ' ')
            p++;
          while (*p == ' ')
            p++;
        }
        strncpy(cfg.message, *p ? p : "Rebooted", sizeof(cfg.message) - 1);
      }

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
    strcpy(reply, "Err - usage: report <add|list|del|clear|test|enable|disable|boot|batt_fwd>");
}
#endif