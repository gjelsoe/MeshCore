#pragma once

#include <stdint.h>
#include <string.h>
#include <SHA256.h>

namespace mesh {
namespace ota {

// `ota config region <name>`: the region (flood scope) that OTA floods sent by this node carry, so they pass
// repeaters that only relay scoped floods (`region default` / denied wildcard, flood.max.unscoped). Empty =
// unscoped, as before. Relays keep the code they received, so only the originating nodes need this set.
//
// The key is derived exactly like a public hashtag region in RegionMap::getTransportKeysFor():
// "dk" and "#dk" both give SHA-256("#dk")[0..16). Private '$' regions are refused (their keys live in a key
// store this node may not have). The transport code itself is computed by TransportKey::calcTransportCode.
struct OtaRegion {
  char    name[31] = {0};   // without the leading '#'; "" = unscoped
  uint8_t key[16]  = {0};

  bool active() const { return name[0] != 0; }

  static bool is_name_char(uint8_t c) {   // RegionMap::is_name_char without '$' and '#' (handled separately)
    return c == '-' || (c >= '0' && c <= '9') || c >= 'A';
  }

  // Sets the region from user input; "", "*", "off" or "none" clears it. Returns false (unchanged) on an
  // invalid name.
  bool set(const char* in) {
    if (!in) in = "";
    while (*in == ' ') in++;
    size_t n = strlen(in);
    while (n > 0 && (in[n - 1] == ' ' || in[n - 1] == '\r' || in[n - 1] == '\n')) n--;
    if (n == 0 || (n == 1 && in[0] == '*') || (n == 3 && strncmp(in, "off", 3) == 0)
        || (n == 4 && strncmp(in, "none", 4) == 0)) {
      clear(); return true;
    }
    if (in[0] == '#') { in++; n--; }
    if (n == 0 || n >= sizeof(name)) return false;
    for (size_t i = 0; i < n; i++) if (!is_name_char((uint8_t)in[i])) return false;
    memcpy(name, in, n); name[n] = 0;
    derive();
    return true;
  }

  void clear() { memset(name, 0, sizeof(name)); memset(key, 0, sizeof(key)); }

  // Re-derives the key from 'name' (after loading a persisted name).
  void derive() {
    if (!active()) { memset(key, 0, sizeof(key)); return; }
    char tmp[sizeof(name) + 1];
    tmp[0] = '#'; strcpy(tmp + 1, name);
    SHA256 sha;
    sha.update(tmp, strlen(tmp));
    sha.finalize(key, sizeof(key));
  }
};

} // namespace ota
} // namespace mesh
